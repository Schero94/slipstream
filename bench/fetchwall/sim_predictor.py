#!/usr/bin/env python3
"""Predictor headroom study for the PGRN expert cache (offline, on PGRN_TRACE traces).

How much of Belady's headroom can a predictor of *future expert use* capture? Every policy
here is decayed-count LFU (half-life 16 ubatches) + lookahead-protect (= PGRN_EVICT=decay,
the app's 4-8 GiB policy) whose victim choice is overridden by a predictor:

  victim = unpinned resident with the lowest (predicted?, decayed count, last use)

i.e. predicted experts are evicted last, the rest falls back to decay. Same replay engine as
sim_eviction.py (pins, lookahead kick, get_many order), so all numbers are comparable.

Realistic predictors (decode-time information only):
  persist<N>          experts this layer used in the last N tokens (token-to-token persistence)
  lptok               the latest lookahead kick's list stays protected through the token's demand
                      phase (the engine's lp pins are released by the batch begin that follows the
                      kick, so with one resolve per access a miss can evict a predicted expert
                      before its own access) - the engine-implementable fix, not a predictor
  la<T>[r<R>]         experts the lookahead (next layer's router on the current layer's input)
                      ranked <= R within the last T tokens (R > 8 needs a PGRN_LOOKAHEAD=m trace;
                      only the top-8 are prefetched, as in the app)
Oracles:
  hor<H>              exact knowledge of the experts used in the next H tokens, decay beyond
  noisy<P>            Belady (farthest next use, no prefetch bypass) where P % of the
                      (expert, token) next-use estimates are replaced by a random draw from the
                      layer's empirical reuse-distance distribution
  noisyh<H>p<P>       hor<H> with P % of the in-horizon bits flipped

--stats prints predictor precision/recall per layer group (decode phase):
  persistence (last N tokens -> next token), lookahead top-8 (same token), lookahead top-R of
  the last T tokens -> next token, and co-occurrence lookahead L -> L+1 / L -> L+2 (online
  counts, causal) to estimate a "two-step lookahead" against the measured one-step recall.

usage: sim_predictor.py TRACE [TRACE ...] [--policies ...] [--stats] [--pf-k 8]
"""
import argparse
import collections
import math
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sim_eviction as se  # noqa: E402

BIG = 1 << 40


def split_lookahead(events, pf_k):
    """L runs longer than pf_k (PGRN_LOOKAHEAD=m traces): ranks > pf_k become info-only 'X'
    lines, so the replayed prefetch is exactly the app's top-pf_k. Returns new events and the
    per-run rank of every L/X line."""
    out = []
    run = 0
    for ev in events:
        if ev[0] == "L":
            run += 1
            out.append(ev if run <= pf_k else ("X", ev[1], run))
        else:
            run = 0
            out.append(ev)
    return out


def token_index(events):
    """Token (ubatch) counter at every event, as replay() counts it."""
    tok = [0] * len(events)
    t, new = 0, False
    for i, (tag, _, _) in enumerate(events):
        if tag == "B":
            new = True
        elif tag == "D" and new:
            t += 1
            new = False
        tok[i] = t
    return tok


def mix(*xs):   # deterministic hash -> [0,1)
    h = 0x9E3779B97F4A7C15
    for x in xs:
        h ^= (x + 0x9E3779B97F4A7C15 + ((h << 6) & 0xFFFFFFFFFFFFFFFF) + (h >> 2)) & 0xFFFFFFFFFFFFFFFF
        h = (h * 0xBF58476D1CE4E5B9) & 0xFFFFFFFFFFFFFFFF
        h ^= h >> 31
    return (h & 0xFFFFFFFF) / 4294967296.0


class PredDecay(se.LfuDecay):
    """Decay + lp with a predictor override. Subclasses implement predicted(e, t)."""

    def __init__(self, cap, half_life=16):
        super().__init__(cap, half_life)
        self.last_use = {}

    def access(self, e, t):
        self.last_use[e] = t
        return super().access(e, t)

    pf_credit = 0.0   # decayed-count credit for a prefetch insert (decay counts demand only)

    def predicted(self, e, t):
        return 0

    def insert(self, e, t, prefetch=False):
        if prefetch and self.pf_credit:
            self.score[e] = (self._val(e, t) + self.pf_credit, t)
        if len(self.res) >= self.cap:
            best, bk = None, None
            for v, lt in self.res.items():
                if v in self.pinned:
                    continue
                k = (self.predicted(v, t), self._val(v, t), lt)
                if bk is None or k < bk:
                    best, bk = v, k
            if best is None:
                return False
            del self.res[best]
        self.res[e] = t
        return True


class Persist(PredDecay):
    def __init__(self, cap, n):
        super().__init__(cap)
        self.n = n

    def predicted(self, e, t):
        lu = self.last_use.get(e)
        return 1 if lu is not None and t - lu < self.n else 0


class LookaheadT(PredDecay):
    """Protect experts the lookahead ranked <= R within the last T tokens. An L/X run observed
    while the replay's counter is t belongs to token t+1 (it is emitted before that token's
    demand group)."""

    def __init__(self, cap, T, R):
        super().__init__(cap)
        self.T, self.R = T, R
        self.pred_tok = {}
        self.rank = 0
        self.prev_tag = None

    def observe(self, tag, e, t):
        if tag in ("L", "X"):
            self.rank = self.rank + 1 if self.prev_tag in ("L", "X") else 1
            if self.rank == 1 and self.T == 0:
                self.pred_tok.clear()   # lptok: only the latest kick's list is protected
            if self.rank <= self.R:
                self.pred_tok[e] = t + 1
        self.prev_tag = tag

    def access(self, e, t):
        self.prev_tag = "D"
        return super().access(e, t)

    def predicted(self, e, t):
        pt = self.pred_tok.get(e)
        return 1 if pt is not None and t - pt < max(self.T, 1) else 0


class CloxLptok(se.Clox):
    """CLOCK-LRU-K + lp + lptok (engine PGRN_EVICT unset/lp + PGRN_LPTOK=1): the sweep skips the
    latest kick's experts like pinned slots while an unprotected unpinned slot exists."""

    def __init__(self, cap, k=4):
        super().__init__(cap, k)
        self.la = LookaheadT(cap, 0, 8)

    def observe(self, tag, e, t):
        self.la.observe(tag, e, t)

    def access(self, e, t):
        self.la.prev_tag = "D"
        return super().access(e, t)

    def insert(self, e, t, prefetch=False):
        if self.count < self.cap:
            return super().insert(e, t, prefetch)
        prot = [self.la.predicted(self.keys[i], t) for i in range(self.cap)]
        pinned = sum(1 for i in range(self.cap) if self.pin[i])
        avoid = sum(1 for i in range(self.cap) if not self.pin[i] and prot[i])
        if pinned == self.cap:
            return False
        use = avoid > 0 and pinned + avoid < self.cap
        while True:
            h = self.hand
            if self.pin[h] or (use and prot[h]):
                self.hand = (h + 1) % self.cap
                continue
            if self.ctr[h] > 0:
                self.ctr[h] -= 1
                self.hand = (h + 1) % self.cap
            else:
                del self.where[self.keys[h]]
                self.keys[h], self.ctr[h] = e, 1
                self.where[e] = h
                self.hand = (h + 1) % self.cap
                return True


class Oracle(se.Belady):
    """Base for oracles: Belady's next-use bookkeeping + decayed counts for the fallback."""

    def __init__(self, cap, events, half_life=16):
        super().__init__(cap, se.make_next_use(events))
        self.tok = token_index(events)
        self.lam = math.log(2) / half_life
        self.score = {}
        self.layer_seed = 0

    def _val(self, e, t):
        v = self.score.get(e)
        return 0.0 if v is None else v[0] * math.exp(-self.lam * (t - v[1]))

    def access(self, e, t):
        self.score[e] = (self._val(e, t) + 1.0, t)
        return e in self.res

    def dist(self, e):
        n = self.next_use(e, self.idx)
        return BIG if n == se.INF else self.tok[n] - self.tok[self.idx]

    def key(self, v, t):   # larger = evict first
        raise NotImplementedError

    def insert(self, e, t, prefetch=False):
        if len(self.res) >= self.cap:
            best, bk = None, None
            for v in self.res:
                if v in self.pinned:
                    continue
                k = self.key(v, t)
                if bk is None or k > bk:
                    best, bk = v, k
            if best is None:
                return False
            self.res.discard(best)
        self.res.add(e)
        return True


class Horizon(Oracle):
    def __init__(self, cap, events, H, flip=0.0):
        super().__init__(cap, events)
        self.H, self.flip = H, flip

    def key(self, v, t):
        inh = self.dist(v) <= self.H
        if self.flip and mix(v, t, self.layer_seed, 7) < self.flip:
            inh = not inh
        # in-horizon: keep (evict the one used farthest within the horizon last); else decay
        return (0, self.dist(v), 0.0) if inh else (1, 0, -self._val(v, t))


class Noisy(Oracle):
    def __init__(self, cap, events, p, gaps):
        super().__init__(cap, events)
        self.p, self.gaps = p, gaps

    def key(self, v, t):
        if self.p and mix(v, t, self.layer_seed, 11) < self.p:
            g = self.gaps[int(mix(v, t, self.layer_seed, 13) * len(self.gaps))]
            return (g, -self._val(v, t))
        return (self.dist(v), -self._val(v, t))


def reuse_gaps(events):
    tok = token_index(events)
    last = {}
    gaps = []
    for i, (tag, e, _) in enumerate(events):
        if tag == "D":
            if e in last:
                gaps.append(tok[i] - last[e])
            last[e] = tok[i]
    gaps += [BIG] * len(last)   # last use of each expert: never again
    return gaps or [BIG]


def build(name, cap, events, layer):
    """Returns (policy, use_prefetch, protect)."""
    if "+pfc" in name:   # combine a PredDecay policy with a prefetch credit, e.g. la2+pfc1
        base, w = name.split("+pfc")
        pol, pf, prot = build(base, cap, events, layer)
        pol.pf_credit = float(w)
        return pol, pf, prot
    if name in ("clox-k4", "clox-k4+lp", "lfu-h16+lp", "belady"):
        pol, pf = se.build(name.replace("+lp", ""), cap, events)
        return pol, pf, "+lp" in name
    if name == "decay":
        return se.LfuDecay(cap, 16), True, True
    if name.startswith("pfc"):   # decay + prefetch credit, e.g. pfc0.5
        pol = PredDecay(cap)
        pol.pf_credit = float(name[3:])
        return pol, True, True
    if name.startswith("persist"):
        return Persist(cap, int(name[7:])), True, True
    if name == "clox-k4+lptok":   # engine default CLOCK-LRU-K + PGRN_LPTOK=1 (implies lp)
        return CloxLptok(cap, 4), True, True
    if name == "lptok":   # = la0: lookahead-protect scoped to the token (kept through its demand)
        return LookaheadT(cap, 0, 8), True, True
    if name.startswith("la"):
        body = name[2:]
        T, R = (body.split("r") + ["8"])[:2]
        return LookaheadT(cap, int(T), int(R)), True, True
    if name.startswith("hor"):
        pol = Horizon(cap, events, int(name[3:]))
    elif name.startswith("noisyh"):
        h, p = name[6:].split("p")
        pol = Horizon(cap, events, int(h), float(p) / 100)
    elif name.startswith("noisy"):
        pol = Noisy(cap, events, float(name[5:]) / 100, reuse_gaps(events))
    else:
        raise ValueError(name)
    pol.layer_seed = layer
    return pol, True, True


# ----------------------------------------------------------------------------- stats
def decode_groups(events, dstart):
    """Per decode token: (lookahead ranked list observed before it, demand set)."""
    out = []
    la, dem, seen_b = [], set(), False
    for tag, e, _ in events[dstart:]:
        if tag in ("L", "X"):
            if dem:
                out.append((la, dem))
                la, dem = [], set()
            la.append(e)
        elif tag == "B":
            if dem:
                out.append((la, dem))
                la, dem = [], set()
        elif tag == "D":
            dem.add(e)
    if dem:
        out.append((la, dem))
    return out


def stats(path, caps, ev, pf_k):
    layers = sorted(l for l in ev if l in caps)
    G = {}
    for l in layers:
        G[l] = decode_groups(ev[l], se.decode_start_index(ev[l]))
    n = min(len(G[l]) for l in layers)
    nmax = max(len(G[l]) for l in layers)
    acc = collections.defaultdict(lambda: [0, 0, 0])   # name -> [hits, |pred|, |actual|]

    def add(name, pred, actual):
        a = acc[name]
        a[0] += len(pred & actual)
        a[1] += len(pred)
        a[2] += len(actual)

    trunk = [l for l in layers if l + 2 in G]
    for l in layers:
        g = G[l]
        for k in range(1, len(g)):
            la, dem = g[k]
            if la:
                add("lookahead top-8, same token", set(la[:pf_k]), dem)
                wrong = set(la[:pf_k]) - dem
                for N in (1, 2, 4):
                    fut = set().union(*[g[j][1] for j in range(k + 1, min(len(g), k + 1 + N))])
                    if fut:
                        add(f"lookahead top-8 misses at t -> used in t+1..t+{N}", wrong, fut)
                        add(f"experts used at t -> used in t+1..t+{N}", dem, fut)
            for N in (1, 2, 4, 8, 16):
                pred = set().union(*[g[j][1] for j in range(max(0, k - N), k)])
                add(f"persistence: used in last {N} tok -> next tok", pred, dem)
            if len(g[k - 1][0]) > pf_k:
                for R in (12, 16, 22):
                    add(f"prev token's lookahead top-{R} -> next tok", set(g[k - 1][0][:R]), dem)
                    add(f"prev token's lookahead ranks 9-{R} -> next tok", set(g[k - 1][0][pf_k:R]), dem)
    # co-occurrence lookahead: online, causal counts from layer L's set to layer L+d's set (same token)
    E = 256
    for d in (1, 2):
        for l in layers:
            if l + d not in G or l + d >= 40:   # trunk layers only (40 = MTP layer)
                continue
            cnt = collections.defaultdict(lambda: [0] * E)
            ga, gb = G[l], G[l + d]
            m = min(len(ga), len(gb))
            for k in range(m):
                src, dst = ga[k][1], gb[k][1]
                if k >= 16:
                    sc = [0] * E
                    for s in src:
                        row = cnt[s]
                        for e in range(E):
                            sc[e] += row[e]
                    top = set(sorted(range(E), key=lambda e: -sc[e])[:8])
                    add(f"co-occurrence L -> L+{d} top-8, same token (online)", top, dst)
                for s in src:
                    row = cnt[s]
                    for e in dst:
                        row[e] += 1
    print(f"\n## predictor stats: {os.path.basename(path)}  (layers {len(layers)}, decode tokens {n}..{nmax})")
    print("| predictor | precision | recall | mean predicted set |")
    print("|---|---:|---:|---:|")
    for name, (h, p, a) in acc.items():
        print(f"| {name} | {100.0 * h / p:.1f} % | {100.0 * h / a:.1f} % | {p / max(1, a / 8):.1f} |")


def last_tokens_start(n_tok):
    """Decode split for no-MTP traces: sim_eviction.decode_start_index() treats runs of >= 4
    groups of 8 experts as prefill io windows, which is also what every no-MTP decode token
    looks like, so it puts the split at ~60 % of the run. Here decode = the last n_tok demand
    groups (tokens) of the layer (the measured request generates NTOK tokens)."""
    def f(events):
        starts = []
        cur, cnt = None, 0
        for i, (t, _, _) in enumerate(events):
            if t == "B":
                if cur is not None and cnt:
                    starts.append(cur)
                cur, cnt = i, 0
            elif t == "D" and cur is not None:
                cnt += 1
        if cur is not None and cnt:
            starts.append(cur)
        return starts[-n_tok] if len(starts) >= n_tok else 0
    return f


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("traces", nargs="+")
    ap.add_argument("--policies", default="clox-k4,clox-k4+lp,decay,persist1,persist2,persist4,la1,la2,la4,"
                    "hor1,hor2,hor4,hor8,hor16,hor32,noisy0,noisy10,noisy20,noisy30,noisy50,belady")
    ap.add_argument("--stats", action="store_true")
    ap.add_argument("--pf-k", type=int, default=8, help="app prefetch width (top-k)")
    ap.add_argument("--decode-tokens", type=int, default=990,
                    help="decode = last N tokens per layer (0 = sim_eviction's MTP-era heuristic)")
    a = ap.parse_args()
    if a.decode_tokens:
        se.decode_start_index = last_tokens_start(a.decode_tokens)
    pols = [p for p in a.policies.split(",") if p]
    for path in a.traces:
        caps, ev = se.parse(path)
        for l in list(ev):
            ev[l] = split_lookahead(ev[l], a.pf_k)
        if a.stats:
            stats(path, caps, ev, a.pf_k)
            continue
        layers = sorted(l for l in ev if l in caps)
        tot = {p: collections.Counter() for p in pols}
        for l in layers:
            events = ev[l]
            ds = se.decode_start_index(events)
            for p in pols:
                pol, pf, prot = build(p, caps[l], events, l)
                tot[p].update(se.replay(events, pol, ds, use_prefetch=pf, protect=prot))
        capstr = f"{min(caps.values())}-{max(caps.values())}"
        print(f"\n## {os.path.basename(path)}  (layers {len(layers)}, slots/layer {capstr})")
        print(f"decode demand accesses: {next(iter(tot.values()))['acc_dec']}")
        ref = {k: tot[k] for k in ("clox-k4", "decay") if k in tot}

        def total(r):
            return r["dm_dec"] + r["pf_dec"] + r["pw_dec"]
        print("| policy | decode demand misses | decode prefetch reads (wasted) | decode total reads | Δ total vs clox-k4 | Δ total vs decay |")
        print("|---|---:|---:|---:|---:|---:|")
        for p in pols:
            r = tot[p]
            d = [f"{100.0 * (total(r) - total(ref[k])) / total(ref[k]):+.1f} %" if k in ref else "-"
                 for k in ("clox-k4", "decay")]
            print(f"| {p} | {r['dm_dec']} | {r['pf_dec'] + r['pw_dec']} ({r['pw_dec']}) | {total(r)} | {d[0]} | {d[1]} |")
        sys.stdout.flush()


if __name__ == "__main__":
    main()

// Slipstream: recompute-cost-aware prompt-cache eviction (tools/server/server-slot-sched.cpp,
// server_prompt_cache::alloc / update). No model needed: alloc() only sizes the state buffers,
// the sizes below are in bytes and stand for MiB (limit 1024 = --cache-ram 1024).

#include "../tools/server/server-slot-sched.h"

#include <cstdio>
#include <utility>
#include <string>
#include <vector>

static int n_fail = 0;

static void check(bool ok, const std::string & what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
    if (!ok) {
        n_fail++;
    }
}

// a prompt of n tokens; `id` makes the first token unique, so prompts share no prefix
static server_prompt make_prompt(int id, size_t n) {
    llama_tokens toks(n);
    for (size_t i = 0; i < n; i++) {
        toks[i] = (llama_token) (i == 0 ? 1000000 + id : 10 + (i % 5000));
    }
    server_prompt p;
    p.tokens = server_tokens(toks, false);
    return p;
}

static server_prompt extend(const server_prompt & base, size_t n_more) {
    llama_tokens toks = base.tokens.get_tokens();
    for (size_t i = 0; i < n_more; i++) {
        toks.push_back((llama_token) (7000 + i));
    }
    server_prompt p;
    p.tokens = server_tokens(toks, false);
    return p;
}

static server_prompt_cache make_cache(size_t limit, bool cost) {
    server_prompt_cache c(0, 0);
    c.limit_size = limit;
    c.cost_evict = cost;
    return c;
}

static bool has(const server_prompt_cache & c, size_t n_tokens) {
    for (const auto & s : c.states) {
        if (s.prompt.tokens.size() == n_tokens) {
            return true;
        }
    }
    return false;
}

static bool has_id(const server_prompt_cache & c, int id) {
    for (const auto & s : c.states) {
        if (s.prompt.tokens[0] == (llama_token) (1000000 + id)) {
            return true;
        }
    }
    return false;
}

// one request that updates the cache: one age tick, then the save
static bool save(server_prompt_cache & c, const server_prompt & p, size_t size, const server_prompt_cache_state * keep = nullptr) {
    c.tick();
    const bool ok = c.alloc(p, size, 0, keep) != nullptr;
    c.update();
    return ok;
}

static const server_prompt_cache_state * find_state(const server_prompt_cache & c, size_t n_tokens) {
    for (const auto & s : c.states) {
        if (s.prompt.tokens.size() == n_tokens) {
            return &s;
        }
    }
    return nullptr;
}


// A coding agent that alternates two projects (two large contexts) and sends a title request
// before some turns, on one slot (--parallel 1), the way server_context::update_prompt_cache does it:
// the outgoing slot is saved when the next request does not continue it, then the best cached entry
// is restored (a full-prefix hit moves it out). Sizes follow E7 (Groot, recurrent state): ~150 MiB +
// 0.0253 MiB per token. Returns the agent turns that had to read their whole context again (the first
// turn of each project excluded).
enum sim_mode {
    SIM_LRU,     // SLIPSTREAM_CACHE_COST=0 (upstream oldest-first)
    SIM_COST_V1, // E8 as of 47eb2e6: no protection of the incoming entry, one tick per save
    SIM_COST,    // now: the incoming entry is protected, one tick per request
};

static int simulate_two_projects(size_t limit, sim_mode mode, int & n_turns) {
    auto c = make_cache(limit, mode != SIM_LRU);
    server_prompt slot;
    std::vector<server_prompt> proj;
    proj.push_back(make_prompt(1, 28000));
    proj.push_back(make_prompt(2, 26000));
    std::vector<bool> started = { false, false };
    // 'a'/'b' = agent turn on project A/B (adds 400 tokens), 't' = title request (unique, 70 tokens)
    const std::string seq = "atabaatbbtbatabbtaatababtaba";
    auto size_of = [](size_t n) { return (size_t) (150 + 0.0253 * n); };
    int n_miss = 0, id_title = 100;
    n_turns = 0;
    for (char ev : seq) {
        server_prompt req;
        int ip = -1;
        if (ev == 't') {
            req = make_prompt(id_title++, 70);
        } else {
            ip = ev == 'a' ? 0 : 1;
            req = extend(proj[ip], 400);
        }
        const size_t lcp = slot.tokens.empty() ? 0 : slot.tokens.get_common_prefix(req.tokens);
        bool hit = !slot.tokens.empty() && lcp * 2 >= slot.tokens.size();
        if (!hit) {
            if (mode == SIM_COST) {
                c.tick();
            }
            const server_prompt_cache_state * keep = nullptr;
            if (mode == SIM_COST) {
                int lcp_keep = 0;
                const auto it = c.find_better(slot, req.tokens, {}, lcp_keep, nullptr);
                keep = it != c.states.cend() ? &*it : nullptr;
            }
            if (!slot.tokens.empty()) {
                if (mode == SIM_COST_V1) {
                    c.tick();
                }
                c.alloc(slot, size_of(slot.tokens.size()), 0, keep);
            }
            int lcp_best = 0;
            const auto it = c.find_better(slot, req.tokens, {}, lcp_best, nullptr);
            hit = it != c.states.cend() && lcp_best == (int) it->prompt.tokens.size();
            if (it != c.states.cend()) {
                c.states.erase(it);
            }
            c.update();
        }
        if (ip >= 0) {
            if (started[ip]) {
                n_turns++;
                n_miss += hit ? 0 : 1;
            }
            started[ip] = true;
            proj[ip] = req.clone();
        }
        slot = std::move(req);
    }
    return n_miss;
}

int main() {
    // E7 at --cache-ram 1024: the agent context (28,355 tokens, 869 MiB) is cached, then the slot's
    // title state (77 tokens, ~160 MiB incl. recurrent state) is saved before the next agent turn
    {
        auto c = make_cache(1024, true);
        check(save(c, make_prompt(1, 28355), 869), "E7: agent context cached");
        check(!save(c, make_prompt(2, 77), 160), "E7: title state is not cached (it would evict the context)");
        check(has(c, 28355) && c.states.size() == 1, "E7: agent context kept");

        auto u = make_cache(1024, false);
        save(u, make_prompt(1, 28355), 869);
        check(save(u, make_prompt(2, 77), 160) && !has(u, 28355), "E7 with SLIPSTREAM_CACHE_COST=0: title evicts the context (upstream)");
    }

    // a small entry still evicts other small entries before giving up
    {
        auto c = make_cache(1024, true);
        save(c, make_prompt(1, 28355), 869);
        // nothing else fits next to it at 1024, use a larger limit for this case
        c.limit_size = 1100;
        check(save(c, make_prompt(2, 70), 160), "small: title 1 cached next to the context");
        check(save(c, make_prompt(3, 77), 160), "small: title 2 cached, evicting title 1");
        check(has(c, 28355) && has(c, 77) && !has(c, 70), "small: context + newest title kept");
    }

    // lowest-value victim instead of the oldest entry
    {
        auto c = make_cache(900, true);
        save(c, make_prompt(1, 20000), 400); // oldest, most valuable
        save(c, make_prompt(2, 200), 150);
        save(c, make_prompt(3, 100), 150);
        check(save(c, make_prompt(4, 5000), 250), "victim: medium entry cached");
        check(has(c, 20000) && has(c, 200) && !has(c, 100) && has(c, 5000),
              "victim: the 100-token entry is evicted, not the oldest (20k) one");
    }

    // an unneeded cheap victim is kept when the larger victim alone frees enough
    {
        auto c = make_cache(1000, true);
        save(c, make_prompt(1, 100), 100);
        save(c, make_prompt(2, 8000), 600);
        check(save(c, make_prompt(3, 8000), 600), "prune: new 8k entry cached");
        check(has(c, 100) && c.states.size() == 2, "prune: small entry kept, only the old 8k entry evicted");
    }

    // a new context of similar size evicts the old one at once (two projects, one fits)
    {
        auto c = make_cache(1024, true);
        save(c, make_prompt(1, 28355), 869);
        check(save(c, make_prompt(2, 25000), 800), "projects: second project's context cached");
        check(!has(c, 28355) && has(c, 25000), "projects: the other project's context is evicted (one fits)");
    }

    // equal value: the older entry goes first
    {
        auto c = make_cache(1000, true);
        save(c, make_prompt(1, 500), 400);
        save(c, make_prompt(2, 500), 400);
        check(save(c, make_prompt(3, 500), 400) && !has_id(c, 1) && has_id(c, 2) && has_id(c, 3), "tie: oldest of equal entries evicted");
    }

    // age ceiling: a stale context loses its protection (value halves every 4 saves)
    {
        auto c = make_cache(1024, true);
        save(c, make_prompt(1, 28355), 869);
        int n_skipped = 0;
        for (int i = 0; i < 100 && has(c, 28355); i++) {
            if (!save(c, make_prompt(100 + i, 77), 160)) {
                n_skipped++;
            }
        }
        // 28,355 * 2^(-age/4) < 4 * 77  <=>  age > 26.1
        check(!has(c, 28355), "stale: the context is evicted by titles eventually");
        check(n_skipped == 26, "stale: after exactly 26 skipped title saves (got " + std::to_string(n_skipped) + ")");

        auto m = make_cache(1024, true);
        save(m, make_prompt(1, 28355), 869);
        n_skipped = 0;
        for (int i = 0; i < 100 && has(m, 28355); i++) {
            if (!save(m, make_prompt(200 + i, 3000), 250)) {
                n_skipped++;
            }
        }
        // 28,355 * 2^(-age/4) < 4 * 3000  <=>  age > 4.96
        check(n_skipped == 4, "stale: a 3k-token chat evicts the stale context after 4 skipped saves (got " + std::to_string(n_skipped) + ")");
    }

    // a skipped save leaves the cache untouched (its obsolete prefix entry is not removed)
    {
        auto c = make_cache(1100, true);
        save(c, make_prompt(1, 28355), 869);
        const auto t1 = make_prompt(2, 70);
        save(c, t1, 160);
        check(c.states.size() == 2, "skip: context + short prompt cached");
        check(!save(c, extend(t1, 20), 400), "skip: its continuation would evict the context, not cached");
        check(has(c, 28355) && has(c, 70), "skip: the short prompt it contains is still cached");
    }

    // update(): a lowered limit (after a failed allocation) drops the least valuable entries first
    {
        auto c = make_cache(2000, true);
        save(c, make_prompt(1, 28355), 869);
        save(c, make_prompt(2, 77), 160);
        save(c, make_prompt(3, 90), 160);
        c.limit_size = 1000;
        c.update();
        check(has(c, 28355) && c.states.size() == 1, "update: small entries dropped, context kept");
    }

    // the outgoing save never evicts the entry the incoming request loads; it is skipped instead
    {
        auto c = make_cache(1024, true);
        const auto ctx_b = make_prompt(2, 26000);
        save(c, ctx_b, 808);
        const auto slot_a = make_prompt(1, 28000);
        const auto req_b  = extend(ctx_b, 400);
        int lcp = 0;
        const auto it = c.find_better(slot_a, req_b.tokens, {}, lcp, nullptr);
        check(it != c.states.cend() && it->prompt.tokens.size() == 26000, "incoming: find_better picks project B's entry for B's next turn");
        const server_prompt_cache_state * keep = it != c.states.cend() ? &*it : nullptr;
        c.tick();
        check(c.alloc(slot_a, 858, 0, keep) == nullptr, "incoming: saving project A would need B's entry, the save is skipped");
        check(has(c, 26000) && c.states.size() == 1, "incoming: B's entry is still cached for the restore");

        auto o = make_cache(1024, true);
        save(o, ctx_b, 808);
        check(save(o, slot_a, 858) && !has(o, 26000), "incoming without keep (47eb2e6): saving A evicted B's entry");
    }

    // room is made from other entries when possible: an aged copy-restore source stays
    {
        auto c = make_cache(1000, true);
        save(c, make_prompt(1, 4400), 300); // shared system prompt + tools, copy-restore source
        for (int i = 0; i < 20; i++) {
            c.tick(); // 20 requests later, value 4400 * 2^-5 = 137.5
        }
        save(c, make_prompt(2, 500), 300);   // value 500 * 2^-0.25
        const auto * src = find_state(c, 4400);
        check(src && c.entry_value(*src) < 200.0, "aged source: its value has dropped below the small entry's");
        check(save(c, make_prompt(3, 10000), 500, src), "aged source: new entry cached");
        check(has(c, 4400) && !has(c, 500) && has(c, 10000), "aged source: kept (keep), the other entry evicted instead");

        auto o = make_cache(1000, true);
        save(o, make_prompt(1, 4400), 300);
        for (int i = 0; i < 20; i++) {
            o.tick();
        }
        save(o, make_prompt(2, 500), 300);
        save(o, make_prompt(3, 10000), 500);
        check(!has(o, 4400) && has(o, 500), "aged source without keep: it would have been the victim");
    }

    // token limit decided up front: no state buffer is allocated for an entry update() would evict
    {
        auto c = make_cache(0, true); // no byte limit (--cache-ram -1), token limit = n_ctx
        c.limit_tokens = 32768;
        check(save(c, make_prompt(1, 32700), 900), "tokens: agent context cached");
        c.tick();
        check(c.alloc(make_prompt(2, 77), 160, 0) == nullptr, "tokens: title is not allocated (it would evict the context)");
        check(has(c, 32700) && c.states.size() == 1, "tokens: context kept");

        c.tick();
        check(c.alloc(make_prompt(3, 40000), 1000, 0) == nullptr, "tokens: an entry over the whole token limit is skipped");

        auto d = make_cache(0, true);
        d.limit_tokens = 32768;
        save(d, make_prompt(1, 20000), 600);
        save(d, make_prompt(2, 5000), 200);
        save(d, make_prompt(3, 5000), 200);
        d.tick();
        const bool ok = d.alloc(make_prompt(4, 5000), 200, 0) != nullptr;
        const size_t n_after_alloc = d.states.size();
        check(ok && d.n_tokens() <= d.limit_tokens, "tokens: room made in alloc (" + std::to_string(d.n_tokens()) + " tokens cached)");
        check(has(d, 20000) && !has_id(d, 2) && has_id(d, 3) && has_id(d, 4), "tokens: the cheapest (oldest 5k) entry evicted, not the 20k context");
        d.update();
        check(d.states.size() == n_after_alloc && has_id(d, 4), "tokens: update() evicts nothing after the alloc (no copy-then-evict)");
    }

    // one tick per request: idle-slot / child-slot saves of the same request do not age entries
    {
        auto c = make_cache(4096, true);
        save(c, make_prompt(1, 28355), 869);
        const uint64_t t0 = c.clock;
        for (int i = 0; i < 3; i++) {
            c.alloc(make_prompt(10 + i, 500), 200, 0); // three more slots saved in the same request
        }
        check(c.clock == t0 && c.entry_value(*find_state(c, 28355)) == 28355.0, "tick: saves without a tick keep the context's value");
    }

    // critic scenario: two projects + titles at the three --cache-ram values the app uses
    for (size_t limit : { (size_t) 1024, (size_t) 1536, (size_t) 2048 }) {
        int n_turns = 0;
        const int miss_cost = simulate_two_projects(limit, SIM_COST, n_turns);
        const int miss_v1   = simulate_two_projects(limit, SIM_COST_V1, n_turns);
        const int miss_lru  = simulate_two_projects(limit, SIM_LRU, n_turns);
        std::printf("info two projects + titles at %zu MiB: %d / %d agent turns re-read their context (47eb2e6: %d, upstream oldest-first: %d)\n",
                    limit, miss_cost, n_turns, miss_v1, miss_lru);
        check(miss_cost <= miss_v1 && miss_cost <= miss_lru, "two projects at " + std::to_string(limit) + ": no more re-reads than 47eb2e6 or oldest-first");
    }

    std::printf("%s (%d failed)\n", n_fail == 0 ? "PASS" : "FAIL", n_fail);
    return n_fail == 0 ? 0 : 1;
}

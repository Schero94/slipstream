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

static bool save(server_prompt_cache & c, const server_prompt & p, size_t size) {
    const bool ok = c.alloc(p, size, 0) != nullptr;
    c.update();
    return ok;
}


// A coding agent that alternates two projects (two large contexts) and sends a title request
// before some turns, on one slot (--parallel 1): the outgoing slot is saved when the next request
// does not continue it, then the best cached entry is restored (a full-prefix hit moves it out).
// Sizes follow E7 (Groot, recurrent state): ~150 MiB + 0.0253 MiB per token. Returns the agent
// turns that had to read their whole context again (the first turn of each project excluded).
static int simulate_two_projects(size_t limit, bool cost, int & n_turns) {
    auto c = make_cache(limit, cost);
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
            if (!slot.tokens.empty()) {
                c.alloc(slot, size_of(slot.tokens.size()), 0);
                c.update();
            }
            int lcp_best = 0;
            const auto it = c.find_better(server_prompt(), req.tokens, {}, lcp_best, nullptr);
            hit = it != c.states.cend() && lcp_best == (int) it->prompt.tokens.size();
            if (it != c.states.cend()) {
                c.states.erase(it);
            }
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

    // critic scenario: two projects + titles at the three --cache-ram values the app uses
    for (size_t limit : { (size_t) 1024, (size_t) 1536, (size_t) 2048 }) {
        int n_turns = 0;
        const int miss_cost = simulate_two_projects(limit, true, n_turns);
        const int miss_lru  = simulate_two_projects(limit, false, n_turns);
        std::printf("info two projects + titles at %zu MiB: %d / %d agent turns re-read their context (upstream oldest-first: %d)\n",
                    limit, miss_cost, n_turns, miss_lru);
        check(miss_cost <= miss_lru, "two projects at " + std::to_string(limit) + ": no more re-reads than oldest-first");
    }

    std::printf("%s (%d failed)\n", n_fail == 0 ? "PASS" : "FAIL", n_fail);
    return n_fail == 0 ? 0 : 1;
}

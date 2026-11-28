#include "../src/peregrine_runtime.h"
#include "../src/peregrine_compact.h"
#include "../src/peregrine_pagecache.h"
#include "../src/peregrine_pgrn.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstdlib>
#include <unistd.h>
#include <vector>

#define CHECK(c) do { if (!(c)) { std::printf("FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)
static constexpr uint64_t GiB = 1024ULL * 1024ULL * 1024ULL;
static constexpr size_t ALIGN = 16384, REC = 4096, DIR_REC = 26, COUNT = 6;
static constexpr uint64_t DIR_OFF = 8 * ALIGN;
static const char * SHA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

static uint32_t crc32_bytes(const unsigned char * data, size_t size) {
    uint32_t crc = 0xffffffffU;
    for (size_t i = 0; i < size; ++i) { crc ^= data[i]; for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U))); }
    return crc ^ 0xffffffffU;
}
static void put16(unsigned char * p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static void put32(unsigned char * p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (8 * i)); }
static void put64(unsigned char * p, uint64_t v) { for (int i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> (8 * i)); }
static void put_float(unsigned char * p, float value) { uint32_t bits = 0; std::memcpy(&bits, &value, sizeof(bits)); put32(p, bits); }

static std::string fixture(bool pattern = false) {
    const std::string json = std::string("{\"metadata\":{\"model_sha256\":\"") + SHA +
        "\",\"geometry\":{\"layers_with_experts\":2,\"experts_per_layer\":3},"
        "\"tensor_directory\":[[0,12,1024,12,1024,12,2048],[1,12,1024,12,1024,12,2048]]},"
        "\"expert_count\":6,\"expert_dir_offset\":131072}";
    std::vector<unsigned char> bytes(DIR_OFF + COUNT * DIR_REC, 0);
    std::memcpy(bytes.data(), "PGRN1\0\0\0", 8); put32(bytes.data() + 8, 1);
    put32(bytes.data() + 12, (uint32_t)json.size()); std::memcpy(bytes.data() + 16, json.data(), json.size());
    for (size_t expert = 0; expert < COUNT; ++expert) {
        unsigned char * blob = bytes.data() + (expert + 1) * ALIGN;
        if (pattern) for (size_t i = 0; i < REC; ++i) blob[i] = (unsigned char)((i * 131u + expert * 977u + (i >> 7)) & 0xff);
        else std::memset(blob, (int)(expert + 1), REC);
        unsigned char * ref = bytes.data() + DIR_OFF + expert * DIR_REC;
        put16(ref, (uint16_t)(expert / 3)); put16(ref + 2, (uint16_t)(expert % 3)); ref[4] = 1; ref[5] = 0;
        put_float(ref + 6, expert == 0 ? 1.0f : 0.0f);
        put64(ref + 10, (expert + 1) * ALIGN); put32(ref + 18, REC);
        put32(ref + 22, crc32_bytes(blob, REC));
    }
    char path[] = "/tmp/pgr_runtime_XXXXXX"; int fd = mkstemp(path); if (fd < 0) return {};
    size_t done = 0; while (done < bytes.size()) { ssize_t n = write(fd, bytes.data() + done, bytes.size() - done); if (n <= 0) break; done += (size_t)n; }
    close(fd); return done == bytes.size() ? path : std::string();
}

static pgr_runtime_params params(const std::string & path) {
    pgr_runtime_params result{}; result.pgrn_path = path.c_str(); result.model_sha256 = SHA; result.clox_k = 4;
    result.admission = {36 * GiB, 30 * GiB, 1, 10 * GiB, 6 * GiB, 2 * GiB, 2 * GiB, 0, 9 * GiB, 4 * REC, 0};
    return result;
}

// PGCC1: source layer 0, source expert 0 -> layer 1 successors {0 (w2), 1 (w1)}.
static std::string coupling_fixture() {
    std::vector<unsigned char> b;
    auto u16 = [&](uint16_t v){ b.push_back(v & 0xff); b.push_back(v >> 8); };
    auto u32 = [&](uint32_t v){ for (int i = 0; i < 4; ++i) b.push_back((unsigned char)(v >> (8 * i))); };
    const char magic[8] = {'P','G','C','C','1',0,0,0};
    b.insert(b.end(), magic, magic + 8);
    u32(1); u32(1);          // version, layer_count
    u16(0); u16(1);          // layer 0, expert_count 1
    u16(0); u16(2);          // source expert 0, succ_count 2
    u16(0); u16(2); u16(1); u16(1);   // (succ 0, w2), (succ 1, w1)
    char path[] = "/tmp/pgr_cpl_XXXXXX"; int fd = mkstemp(path); if (fd < 0) return {};
    size_t done = 0; while (done < b.size()) { ssize_t n = write(fd, b.data() + done, b.size() - done); if (n <= 0) break; done += (size_t)n; }
    close(fd); return done == b.size() ? path : std::string();
}

// Resident pages of a file in the page cache (mincore on a fresh mapping; touches nothing).
static double resident_fraction(const std::string & path) {
    int fd = open(path.c_str(), O_RDONLY); if (fd < 0) return -1.0;
    struct stat st; if (fstat(fd, &st) != 0) { close(fd); return -1.0; }
    void * p = mmap(nullptr, (size_t) st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd); if (p == MAP_FAILED) return -1.0;
    const size_t page = (size_t) getpagesize(), n = ((size_t) st.st_size + page - 1) / page;
    std::vector<char> vec(n); size_t res = 0;
    if (mincore(p, (size_t) st.st_size, vec.data()) == 0) for (char c : vec) res += (c & 1) ? 1 : 0;
    munmap(p, (size_t) st.st_size);
    return (double) res / (double) n;
}

// A decode-like access sequence over both layers with a cache too small to hold them, so
// most steps are SSD reads. Returns every byte handed out, in order. flip_at >= 0 switches
// the PGRN fds to F_NOCACHE (and drops the cached pages) at that step, back at flip_back.
static int run_sequence(const std::string & path, int flip_at, int flip_back, std::vector<unsigned char> & out,
                        const std::string & check_path) {
    pgr_runtime_params p{}; p.pgrn_path = path.c_str(); p.model_sha256 = SHA; p.clox_k = 4;
    p.admission = {36 * GiB, 30 * GiB, 1, 10 * GiB, 6 * GiB, 2 * GiB, 2 * GiB, 0, 9 * GiB, 4 * REC, 0};
    pgr_admission_plan plan{}; char error[192] = {};
    pgr_runtime * rt = pgr_runtime_new(&p, &plan, error, sizeof(error));
    if (!rt) { std::printf("runtime: %s\n", error); return 1; }
    for (int step = 0; step < 48; ++step) {
        if (step == flip_at) {
            if (pgr_pc_set_active(0, 1, "test flip") < 1) { std::printf("no tracked fd\n"); return 1; }
            if (pgr_pc_active() != 0) return 1;
            // the drop must really empty the cache for this file (unprivileged msync)
            if (resident_fraction(check_path) > 0.01) { std::printf("not dropped: %.2f\n", resident_fraction(check_path)); return 1; }
        }
        if (step == flip_back) { pgr_pc_set_active(1, 0, "test flip back"); if (pgr_pc_active() != 1) return 1; }
        const void * data = nullptr; size_t size = 0; int hit = -1;
        const int layer = (step / 3) % 2, expert = (step * 7 + step / 5) % 3;
        if (pgr_runtime_get(rt, layer, expert, &data, &size, &hit) != PGR_STREAM_OK || size != REC) return 1;
        const unsigned char * b = (const unsigned char *) data;
        out.insert(out.end(), b, b + size);
    }
    pgr_runtime_free(rt);
    return 0;
}

static int test_pagecache() {
    // ---- policy (pure) ----
    pgr_pc_policy pol; const char * why = nullptr; const uint64_t pg = 16384, GIBP = (1ull << 30) / pg;
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 100ull << 30, pg);   // creep bound out of the way
    pol.load_t = 0.0;                                        // load finished at t=0: grace until 30 s
    pgr_pc_sample s{0.0, 1, 100 * GIBP / 10, 5};
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 3; s.compressor += GIBP * 2;                       // load burst inside the 30 s grace
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    s.t = 31; s.compressor += GIBP / 10;                     // 0.1 GiB: background
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    s.t = 32; s.level = 2;                                   // warn -> yield
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && pol.active == 0 && std::strstr(why, "warn"));
    s.t = 33; s.level = 1;                                   // calm starts
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 50; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 63; CHECK(pgr_pc_policy_step(&pol, &s, &why) == +1 && pol.active == 1);   // 30 s calm
    // compressor +1 GiB within 10 s yields before any warn (external squeeze)
    s.t = 64; s.compressor += GIBP / 2; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 67; s.compressor += GIBP / 2; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && std::strstr(why, "compress"));
    CHECK(pol.backoff == 1);                                 // yielded 4 s after a restore
    // still growing -> not calm; backoff doubles the wait to 60 s
    s.t = 70; s.compressor += GIBP / 3; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.calm_since < 0);
    s.t = 81; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);      // window forgot the growth: calm from here
    s.t = 120; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);     // 39 s < 60 s
    s.t = 141; CHECK(pgr_pc_policy_step(&pol, &s, &why) == +1);
    // slow growth (0.6 GiB per 10 s) does not yield; a shrinking compressor never does
    for (int i = 1; i <= 20; ++i) { s.t = 141 + i; s.compressor += GIBP * 6 / 100; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0); }
    s.t = 170; s.compressor -= GIBP * 3; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    // finding 3: a single swap-out (or a few) does not yield; > 256 pages within 10 s does
    s.t = 171; s.swapouts += 1; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    s.t = 172; s.swapouts += 200; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    s.t = 173; s.swapouts += 60; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && std::strstr(why, "swap"));
    // backoff 2 (yield within 10 min of a restore) -> 120 s calm needed; the swap burst must
    // leave the 10 s window before calm starts
    CHECK(pol.backoff == 2);
    s.t = 180; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.calm_since < 0);
    s.t = 184; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.calm_since == 184);
    s.t = 303; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 304; CHECK(pgr_pc_policy_step(&pol, &s, &why) == +1);
    // backoff resets after 10 min active; critical yields
    s.t = 905; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.backoff == 0);
    s.t = 906; s.level = 4; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && std::strstr(why, "critical"));
    // a few swap-outs together with compressor growth (>= 1/4 GiB in 10 s) do yield
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 100ull << 30, pg); pol.load_t = 0.0; pol.grace_s = 0.0;   // loaded, no grace
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 1000};
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 1; s.compressor += GIBP / 5; s.swapouts += 10; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 2; s.compressor += GIBP / 10; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && std::strstr(why, "swap"));

    // finding 2a: slow creep (+0.09 GiB/s) never trips the 10 s window but trips the 3 GiB
    // bound over the sliding baseline (lowest 30 s average)
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg); pol.load_t = 0.0; pol.grace_s = 0.0;   // loaded, no grace
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 0};
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    int yielded_at = -1;
    for (int i = 1; i <= 80 && yielded_at < 0; ++i) {
        s.t = i; s.compressor += GIBP * 9 / 100;
        const int d = pgr_pc_policy_step(&pol, &s, &why);
        if (d == -1) { yielded_at = i; CHECK(std::strstr(why, "grew")); } else CHECK(d == 0);
    }
    CHECK(yielded_at == 48);                                 // 0.09 x 48 - (bucket avg 0.09 x 14.5) >= 3 GiB
    // ... and recovers although the compressor stays up (old code: latched off for good)
    s.t = 100; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.calm_since == 100);
    s.t = 130; CHECK(pgr_pc_policy_step(&pol, &s, &why) == +1 && pol.active == 1);

    // finding 2b: recover after a squeeze that kept growing after the yield, then held
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg); pol.load_t = 0.0; pol.grace_s = 0.0;   // loaded, no grace
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 0};
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    int squeeze_yield = -1, restored_at = -1;
    for (int i = 1; i <= 700 && restored_at < 0; ++i) {
        s.t = i; if (i <= 20) s.compressor += GIBP * 4 / 10;  // 8 GiB squeeze in 20 s, then held
        const int d = pgr_pc_policy_step(&pol, &s, &why);
        if (d == -1) { CHECK(squeeze_yield < 0); squeeze_yield = i; }
        if (d == +1) restored_at = i;
    }
    CHECK(squeeze_yield == 3);                               // 1.2 GiB in 2 s
    CHECK(restored_at >= 50 && restored_at <= 20 + 300 + 30 + 1);   // bounded by the 5 min window

    // finding 2c: slow unrelated drift (+3 GiB over 30 min) never latches buffered off
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg); pol.load_t = 0.0; pol.grace_s = 0.0;   // loaded, no grace
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 0};
    for (int i = 0; i <= 3600; ++i) {
        s.t = i; s.compressor = 5 * GIBP + (uint64_t)((double)(3 * GIBP) * i / 1800.0 + 0.5);
        CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    }

    // finding 2d: an app quits (compressor -4 GiB), then memory slowly fills again back to
    // the old level (+1 GiB per 5 min): no yield (old code: base latched at the low)
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg); pol.load_t = 0.0; pol.grace_s = 0.0;   // loaded, no grace
    for (int i = 0; i <= 1500; ++i) {
        double gib = 10.0;
        if (i >= 100) gib = 6.0 + (i - 100) / 300.0; if (gib > 10.0) gib = 10.0;
        s = pgr_pc_sample{(double)i, 1, (uint64_t)(gib * (double)GIBP), 0};
        CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0 && pol.active == 1);
    }
    // finding 4: without a load-done the growth criteria wait 120 s; with one, 30 s after it
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg);
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 0};
    CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    for (int i = 1; i <= 50; ++i) { s.t = i; s.compressor += GIBP / 5; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0); }  // load: +10 GiB
    pol.load_t = 50.0;                                       // load done
    s.t = 70; s.compressor += GIBP; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);   // warmup, still graced
    s.t = 81; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0); // grace over: baseline re-set here
    s.t = 82; s.compressor += GIBP * 12 / 10; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1 && std::strstr(why, "compress"));
    pgr_pc_policy_init(&pol, 1, 30.0, 1ull << 30, 3ull << 30, pg);   // never a load-done
    s = pgr_pc_sample{0.0, 1, 5 * GIBP, 0};
    for (int i = 0; i < 120; i += 5) { s.t = i; s.compressor += GIBP; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0); }
    s.t = 121; CHECK(pgr_pc_policy_step(&pol, &s, &why) == 0);
    s.t = 125; s.compressor += GIBP * 12 / 10; CHECK(pgr_pc_policy_step(&pol, &s, &why) == -1);

    // finding 6: the poll interval is clamped (a value < 1 ms busy-spun the monitor)
    CHECK(pgr_pc_clamp_poll_ms(0.5) == 50.0 && pgr_pc_clamp_poll_ms(0.0) == 50.0);
    CHECK(pgr_pc_clamp_poll_ms(1000.0) == 1000.0 && pgr_pc_clamp_poll_ms(1e9) == 60000.0);

    // ---- runtime switch: outputs bitwise identical with a flip mid-decode ----
    const std::string path = fixture(true); CHECK(!path.empty());
    unsetenv("PGRN_BUFFERED"); pgr_pc_reload_env();
    CHECK(pgr_pc_mode() == PGR_PC_OFF);
    std::vector<unsigned char> ref, flipped, steady;
    CHECK(run_sequence(path, -1, -1, ref, path) == 0);
    CHECK(pgr_pc_active() == 0 && pgr_pc_tracked() == 0);    // off mode tracks nothing
    setenv("PGRN_BUFFERED", "1", 1); setenv("PGRN_BUFFERED_FALLBACK", "0", 1); pgr_pc_reload_env();
    CHECK(pgr_pc_mode() == PGR_PC_ON);
    const uint64_t y0 = pgr_pc_yields();
    CHECK(run_sequence(path, 16, 32, flipped, path) == 0);
    CHECK(pgr_pc_yields() == y0 + 1);
    CHECK(pgr_pc_tracked() == 0);                            // every fd untracked on close
    CHECK(run_sequence(path, -1, -1, steady, path) == 0);    // buffered throughout
    CHECK(ref.size() == 48 * REC && ref == flipped && ref == steady);
    setenv("PGRN_BUFFERED", "auto", 1); pgr_pc_reload_env(); CHECK(pgr_pc_mode() == PGR_PC_AUTO);
    // finding 5: auto with failing memory readings starts on F_NOCACHE (fail closed)
    pgr_pc_test_fail_readings(1);
    {
        int fd = open(path.c_str(), O_RDONLY); CHECK(fd >= 0);
        pgr_pc_track(fd); CHECK(pgr_pc_active() == 0 && pgr_pc_tracked() == 1);
        pgr_pc_untrack(fd); close(fd);
    }
    pgr_pc_test_fail_readings(0);
    // finding 12: the dual-SSD mirror probe reads through its own F_NOCACHE fds, so even in
    // buffered mode the mirror file is not pulled into the page cache by the probe
    {
        const std::string mirror = fixture(true); CHECK(!mirror.empty());
        setenv("PGRN_BUFFERED", "1", 1); setenv("PGRN_BUFFERED_FALLBACK", "0", 1); pgr_pc_reload_env();
        pgr_pc_set_active(0, 1, "test drop");                // nothing tracked: no-op
        // drop both files' pages (written moments ago) with the same unprivileged msync
        for (const std::string * f : {&path, &mirror}) {
            int fd = open(f->c_str(), O_RDONLY); CHECK(fd >= 0);
            struct stat st; CHECK(fstat(fd, &st) == 0);
            void * m = mmap(nullptr, (size_t) st.st_size, PROT_READ, MAP_SHARED, fd, 0); CHECK(m != MAP_FAILED);
            msync(m, (size_t) st.st_size, MS_INVALIDATE); munmap(m, (size_t) st.st_size); close(fd);
        }
        if (resident_fraction(mirror) <= 0.01) {
            setenv("PGRN_MIRROR", mirror.c_str(), 1);
            pgrn_file * f = pgrn_open(path.c_str(), SHA);
            unsetenv("PGRN_MIRROR");
            CHECK(f != nullptr && pgr_pc_active() == 1 && pgr_pc_tracked() == 2);
            const double res = resident_fraction(mirror);
            pgrn_close(f);
            if (res > 0.01) { std::printf("mirror probe cached %.2f of the mirror\n", res); return 1; }
        } else {
            std::printf("SKIP mirror probe residency: could not drop the fixture (%.2f)\n", resident_fraction(mirror));
        }
        unlink(mirror.c_str());
        pgr_pc_reload_env();
    }
    setenv("PGRN_BUFFERED", "off", 1); pgr_pc_reload_env(); CHECK(pgr_pc_mode() == PGR_PC_OFF);
    unsetenv("PGRN_BUFFERED"); unsetenv("PGRN_BUFFERED_FALLBACK"); pgr_pc_reload_env();
    unlink(path.c_str());
    return 0;
}

int main() {
    std::string path = fixture(); CHECK(!path.empty());
    auto p = params(path); pgr_admission_plan plan{}; char error[192] = {};
    pgr_runtime * runtime = pgr_runtime_new(&p, &plan, error, sizeof(error));
    CHECK(runtime != nullptr); CHECK(plan.status == PGR_ADMISSION_OK && plan.mode == PGR_LOAD_STREAMING);
    CHECK(pgr_runtime_cache_capacity(runtime) == 4); CHECK(pgr_runtime_cache_bytes(runtime) == 4 * REC);
    CHECK(pgr_runtime_high_water_bytes(runtime) == 6 * REC);
    const void * data = nullptr; size_t size = 0; int hit = -1;
    CHECK(pgr_runtime_get(runtime, 0, 0, &data, &size, &hit) == PGR_STREAM_OK);
    CHECK(hit == 0 && size == REC && ((const unsigned char *)data)[0] == 1);
    CHECK(pgr_runtime_get(runtime, 0, 0, &data, &size, &hit) == PGR_STREAM_OK && hit == 1);
    CHECK(pgr_runtime_hits(runtime) == 1 && pgr_runtime_misses(runtime) == 1);
    CHECK(pgr_runtime_get(runtime, 1, 0, &data, &size, &hit) == PGR_STREAM_OK && hit == 0);
    CHECK(pgr_runtime_get(runtime, 1, 1, &data, &size, &hit) == PGR_STREAM_OK && hit == 0);
    CHECK(pgr_runtime_get(runtime, 0, 1, &data, &size, &hit) == PGR_STREAM_OK && hit == 0);
    CHECK(pgr_runtime_get(runtime, 0, 2, &data, &size, &hit) == PGR_STREAM_OK && hit == 0);
    // Layer 0 overflow must not evict the two resident layer-1 records.
    CHECK(pgr_runtime_get(runtime, 1, 0, &data, &size, &hit) == PGR_STREAM_OK && hit == 1);
    CHECK(pgr_runtime_get(runtime, 0, 99, &data, &size, &hit) == PGR_STREAM_INVALID);
    CHECK(std::strstr(pgr_runtime_error(runtime), "absent") != nullptr);
    pgr_runtime_free(runtime);

    // --- batch fetch with parallel cold reads (io_width > 1) ---
    {
        auto pb = params(path);
        pb.io_width = 2;                    // two parallel staging slices per layer stream
        pgr_admission_plan bplan{};
        char berr[192] = {};
        pgr_runtime * rb = pgr_runtime_new(&pb, &bplan, berr, sizeof(berr));
        CHECK(rb != nullptr);
        // staging grows from 1 to io_width records per layer: 4 cache + 2 layers*2 staging
        CHECK(pgr_runtime_high_water_bytes(rb) == 8 * REC);
        CHECK(pgr_runtime_layer_capacity(rb, 1) == 2 && pgr_runtime_layer_capacity(rb, 7) == 0);

        const uint16_t experts[2] = {0, 1};
        const void * bd[2] = {nullptr, nullptr};
        size_t bsz[2] = {0, 0};
        int bh[2] = {-1, -1};
        // Layer 1's two experts, read in parallel — both cold, correct bytes in order.
        CHECK(pgr_runtime_get_many(rb, 1, experts, 2, bd, bsz, bh) == PGR_STREAM_OK);
        CHECK(bh[0] == 0 && bh[1] == 0 && bsz[0] == REC && bsz[1] == REC);
        CHECK(((const unsigned char *) bd[0])[0] == 4);  // layer1/expert0 -> global 3 -> byte 4
        CHECK(((const unsigned char *) bd[1])[0] == 5);  // layer1/expert1 -> global 4 -> byte 5
        CHECK(pgr_runtime_misses(rb) == 2 && pgr_runtime_hits(rb) == 0);
        // Second identical batch is a new epoch: both resident, no new cold reads.
        CHECK(pgr_runtime_get_many(rb, 1, experts, 2, bd, bsz, bh) == PGR_STREAM_OK);
        CHECK(bh[0] == 1 && bh[1] == 1 && pgr_runtime_misses(rb) == 2 && pgr_runtime_hits(rb) == 2);
        // An absent expert anywhere in the batch fails closed before any fetch.
        const uint16_t bad[2] = {0, 99};
        CHECK(pgr_runtime_get_many(rb, 1, bad, 2, bd, bsz, bh) == PGR_STREAM_INVALID);
        CHECK(std::strstr(pgr_runtime_error(rb), "absent") != nullptr);
        pgr_runtime_free(rb);
    }

    // Refusals have to name what was measured and which knob to turn. Each of these
    // used to arrive as the same sentence, which told a user nothing they could act on.
    p = params(path); p.admission.available_known = 0;
    CHECK(pgr_runtime_new(&p, &plan, error, sizeof(error)) == nullptr);
    CHECK(std::strstr(error, "could not be read") != nullptr);

    p = params(path); p.admission.min_headroom_bytes = 40 * GiB;   // more than the host
    CHECK(pgr_runtime_new(&p, &plan, error, sizeof(error)) == nullptr);
    CHECK(std::strstr(error, "leaves nothing") != nullptr);
    CHECK(std::strstr(error, "--pgrn-headroom-gb") != nullptr);

    p = params(path); p.admission.requested_cache_bytes = 5 * GiB; // fits nowhere near
    p.admission.min_headroom_bytes = 30 * GiB;                     // ceiling 6 GiB, model needs 8
    CHECK(pgr_runtime_new(&p, &plan, error, sizeof(error)) == nullptr);
    CHECK(std::strstr(error, "too large for this host") != nullptr);

    p = params(path); p.admission.requested_cache_bytes = REC;     // one slot, two layers
    CHECK(pgr_runtime_new(&p, &plan, error, sizeof(error)) == nullptr);
    CHECK(std::strstr(error, "too small") != nullptr);
    CHECK(std::strstr(error, "--pgrn-cache-gb") != nullptr);

    // Zero means "derive it": the case a caller without a control app relies on.
    p = params(path);
    p.admission.requested_cache_bytes = 0;
    p.admission.expert_total_bytes = 8 * REC;   // keep the auto-sized cache test-sized
    runtime = pgr_runtime_new(&p, &plan, error, sizeof(error));
    CHECK(runtime != nullptr);
    CHECK(plan.expert_cache_bytes == 8 * REC);  // all of them fit, so all of them are cached
    CHECK(plan.status == PGR_ADMISSION_OK);
    pgr_runtime_free(runtime);

    // An upper bound above the total expert size is met by caching every expert,
    // rather than refused for being generous.
    p = params(path);
    p.admission.requested_cache_bytes = 20 * GiB;
    p.admission.expert_total_bytes = 8 * REC;
    runtime = pgr_runtime_new(&p, &plan, error, sizeof(error));
    CHECK(runtime != nullptr);
    CHECK(plan.expert_cache_bytes == 8 * REC);
    pgr_runtime_free(runtime);

    p = params(path); p.hot_percent = 50; p.promote_hits = 3; p.demote_idle_epochs = 8; p.cooldown_epochs = 4;
    p.cache_buft = ggml_backend_cpu_buffer_type();
    runtime = pgr_runtime_new(&p, &plan, error, sizeof(error)); CHECK(runtime != nullptr);
    CHECK(pgr_runtime_uses_backend_arena(runtime) == 1);
    CHECK(pgr_runtime_get(runtime, 0, 0, &data, &size, &hit) == PGR_STREAM_OK && hit == 0);
    CHECK(pgr_runtime_get(runtime, 0, 0, &data, &size, &hit) == PGR_STREAM_OK && hit == 1);
    CHECK(pgr_runtime_hot_hits(runtime) == 1 && pgr_runtime_warm_hits(runtime) == 0);
    CHECK(pgr_runtime_hot_count(runtime) == 1 && pgr_runtime_warm_count(runtime) == 0);
    CHECK(pgr_runtime_promotions(runtime) == 1 && pgr_runtime_demotions(runtime) == 0);
    CHECK(pgr_runtime_cache_bytes(runtime) == 4 * REC && pgr_runtime_high_water_bytes(runtime) == 6 * REC);
    pgr_runtime_layer_arena arena{};
    CHECK(pgr_runtime_layer_arena_get(runtime, 0, &arena) == 0);
    CHECK(arena.buffer != nullptr && arena.base != nullptr && arena.capacity == 2);
    CHECK(arena.record_bytes == REC && arena.role_offset[0] == 0);
    CHECK(arena.role_offset[1] == 1024 && arena.role_offset[2] == 2048);
    CHECK(arena.role_bytes[0] == 1024 && arena.role_bytes[1] == 1024 && arena.role_bytes[2] == 2048);
    int slot = -1; uint64_t generation = 0;
    pgr_runtime_batch_begin(runtime, 0);
    CHECK(pgr_runtime_get_slot(runtime, 0, 0, &data, &size, &hit, &slot, &generation) == PGR_STREAM_OK);
    CHECK(slot >= 0 && slot < 2 && generation != 0);
    CHECK(pgr_runtime_get_slot(runtime, 0, 1, &data, &size, &hit, &slot, &generation) == PGR_STREAM_OK);
    CHECK(pgr_runtime_get_slot(runtime, 0, 2, &data, &size, &hit, &slot, &generation) == PGR_STREAM_INVALID);
    pgr_runtime_batch_begin(runtime, 0);
    CHECK(pgr_runtime_get_slot(runtime, 0, 2, &data, &size, &hit, &slot, &generation) == PGR_STREAM_OK);

    std::vector<unsigned char> tensor_meta(8 * ggml_tensor_overhead() + 1024);
    ggml_init_params ctx_params{tensor_meta.size(), tensor_meta.data(), true};
    ggml_context * external = ggml_init(ctx_params);
    CHECK(external != nullptr);
    for (int layer = 0; layer < 2; ++layer) {
        ggml_tensor * gate = ggml_new_tensor_3d(external, GGML_TYPE_F32, 256, 1, 3);
        ggml_tensor * up = ggml_new_tensor_3d(external, GGML_TYPE_F32, 256, 1, 3);
        ggml_tensor * down = ggml_new_tensor_3d(external, GGML_TYPE_F32, 512, 1, 3);
        ggml_format_name(gate, "blk.%d.ffn_gate_exps.weight", layer);
        ggml_format_name(up, "blk.%d.ffn_up_exps.weight", layer);
        ggml_format_name(down, "blk.%d.ffn_down_exps.weight", layer);
    }
    pgr_compact * compact = pgr_compact_new(external, runtime, error, sizeof(error));
    CHECK(compact != nullptr && pgr_compact_layers(compact) == 2);
    ggml_tensor * compact_gate = pgr_compact_tensor(compact, 0, 0);
    ggml_tensor * compact_up = pgr_compact_tensor(compact, 0, 1);
    ggml_tensor * compact_down = pgr_compact_tensor(compact, 0, 2);
    CHECK(compact_gate && compact_up && compact_down);
    CHECK(compact_gate->ne[2] == 2 && compact_gate->nb[2] == REC);
    CHECK(compact_up->data == static_cast<unsigned char *>(arena.base) + 1024);
    CHECK(compact_down->data == static_cast<unsigned char *>(arena.base) + 2048);
    CHECK(compact_gate->buffer == arena.buffer && compact_up->buffer == arena.buffer);
    pgr_compact_free(compact);
    ggml_free(external);
    pgr_runtime_free(runtime);

    // --- coupled speculative prefetch (PGCC1): kick(L, fired) warms L+1's predicted set ---
    {
        std::string cpath = coupling_fixture(); CHECK(!cpath.empty());
        auto pc = params(path); pc.coupling_path = cpath.c_str();
        pgr_admission_plan cplan{}; char cerr[192] = {};
        pgr_runtime * rc = pgr_runtime_new(&pc, &cplan, cerr, sizeof(cerr));
        CHECK(rc != nullptr && pgr_runtime_has_coupling(rc) == 1);
        const int32_t fired[1] = {0};                          // expert 0 fired at layer 0
        pgr_runtime_prefetch_kick_coupled(rc, 0, fired, 1);    // predicts layer 1 -> {0,1}
        pgr_runtime_prefetch_settle(rc, 1);                    // join the background warm
        const void * d = nullptr; size_t s = 0; int h = -1;
        // layer 1's partition holds 2 slots, so the warm budget is cap/2 = 1: only the
        // heaviest successor (expert 0, weight 2) is warmed; expert 1 stays cold. This is the
        // anti-thrash cap - staging keeps room and prefetch never evicts the working set.
        CHECK(pgr_runtime_get(rc, 1, 0, &d, &s, &h) == PGR_STREAM_OK && h == 1);  // warmed
        CHECK(s == REC && ((const unsigned char *) d)[0] == 4);                   // layer1/e0 -> byte 4
        CHECK(pgr_runtime_get(rc, 1, 1, &d, &s, &h) == PGR_STREAM_OK && h == 0);  // capped out, cold
        // out-of-u16-range fired ids are skipped; absent source layer predicts nothing (no crash)
        const int32_t bad_fired[2] = {-1, 70000};
        pgr_runtime_prefetch_kick_coupled(rc, 0, bad_fired, 2); pgr_runtime_prefetch_settle(rc, 1);
        pgr_runtime_prefetch_kick_coupled(rc, 5, fired, 1);     pgr_runtime_prefetch_settle(rc, 6);
        pgr_runtime_free(rc);
        unlink(cpath.c_str());
    }
    // without a coupling table, has_coupling is 0 and the coupled kick is a safe no-op
    {
        auto pn = params(path); pgr_admission_plan nplan{}; char nerr[192] = {};
        pgr_runtime * rn = pgr_runtime_new(&pn, &nplan, nerr, sizeof(nerr));
        CHECK(rn != nullptr && pgr_runtime_has_coupling(rn) == 0);
        const int32_t fired[1] = {0};
        pgr_runtime_prefetch_kick_coupled(rn, 0, fired, 1); pgr_runtime_prefetch_settle(rn, 1);
        pgr_runtime_free(rn);
    }

    p = params(path); p.hot_percent = 101;
    CHECK(pgr_runtime_new(&p, &plan, error, sizeof(error)) == nullptr);
    CHECK(std::strstr(error, "HOT/WARM") != nullptr);
    unlink(path.c_str());
    CHECK(test_pagecache() == 0);
    std::printf("PGR_RUNTIME_OK\n");
    return 0;
}

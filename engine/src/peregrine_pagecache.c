/* peregrine_pagecache.c — see peregrine_pagecache.h. */
#include "peregrine_pagecache.h"
#include "peregrine_io.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <mach/mach.h>
#include <sys/sysctl.h>
#endif

/* ------------------------------------------------------------------ policy -- */

void pgr_pc_policy_init(pgr_pc_policy * p, int active, double restore_s, uint64_t compress_bytes,
                        uint64_t creep_bytes, uint64_t page_bytes) {
    memset(p, 0, sizeof(*p));
    p->window_s = 10.0;
    p->compress_bytes = compress_bytes ? compress_bytes : (1024ull << 20);
    p->creep_bytes = creep_bytes ? creep_bytes : (3072ull << 20);
    p->creep_window_s = 300.0;
    p->swap_pages = 256;
    p->page_bytes = page_bytes ? page_bytes : 16384;
    p->restore_s = restore_s > 0.0 ? restore_s : 30.0;
    p->active = active ? 1 : 0;
    p->calm_since = -1.0;
    p->last_restore = -1.0;
    p->grace_s = 30.0;
    p->max_grace_s = 120.0;
    p->start_t = -1.0;
    p->load_t = -1.0;
}

/* Compressor growth within the window: current size minus the smallest size seen in it
 * (ring is in time order, newest last). */
static uint64_t pgr_pc_window_bytes(const pgr_pc_policy * p, const pgr_pc_sample * s) {
    uint64_t lo = s->compressor;
    for (int i = p->n - 1; i >= 0; --i) {
        if (s->t - p->ring[i].t > p->window_s + 1e-9) break;
        if (p->ring[i].compressor < lo) lo = p->ring[i].compressor;
    }
    return (s->compressor - lo) * p->page_bytes;
}

/* Pages swapped out within the window (current counter minus the oldest one in it). */
static uint64_t pgr_pc_window_swap(const pgr_pc_policy * p, const pgr_pc_sample * s) {
    uint64_t lo = s->swapouts;
    for (int i = p->n - 1; i >= 0; --i) {
        if (s->t - p->ring[i].t > p->window_s + 1e-9) break;
        if (p->ring[i].swapouts < lo) lo = p->ring[i].swapouts;
    }
    return s->swapouts - lo;
}

/* Sliding creep baseline: 30 s buckets over creep_window_s, baseline = lowest bucket
 * average. Averages (not the raw minimum) so a one-sample dip cannot become the base. */
static void pgr_pc_base_reset(pgr_pc_policy * p) { p->nb = 0; }

static void pgr_pc_base_add(pgr_pc_policy * p, const pgr_pc_sample * s) {
    const double width = p->creep_window_s / (double)PGR_PC_BUCKETS;
    while (p->nb > 0 && s->t - p->b_start[0] > p->creep_window_s + 1e-9) {
        memmove(p->b_start, p->b_start + 1, sizeof(p->b_start[0]) * (size_t)(p->nb - 1));
        memmove(p->b_sum, p->b_sum + 1, sizeof(p->b_sum[0]) * (size_t)(p->nb - 1));
        memmove(p->b_cnt, p->b_cnt + 1, sizeof(p->b_cnt[0]) * (size_t)(p->nb - 1));
        p->nb--;
    }
    if (p->nb == 0 || s->t - p->b_start[p->nb - 1] >= width - 1e-9) {
        if (p->nb == PGR_PC_BUCKETS) {
            memmove(p->b_start, p->b_start + 1, sizeof(p->b_start[0]) * (PGR_PC_BUCKETS - 1));
            memmove(p->b_sum, p->b_sum + 1, sizeof(p->b_sum[0]) * (PGR_PC_BUCKETS - 1));
            memmove(p->b_cnt, p->b_cnt + 1, sizeof(p->b_cnt[0]) * (PGR_PC_BUCKETS - 1));
            p->nb--;
        }
        p->b_start[p->nb] = s->t; p->b_sum[p->nb] = 0.0; p->b_cnt[p->nb] = 0; p->nb++;
    }
    p->b_sum[p->nb - 1] += (double)s->compressor;
    p->b_cnt[p->nb - 1] += 1;
}

uint64_t pgr_pc_policy_base(const pgr_pc_policy * p) {
    double lo = -1.0;
    for (int i = 0; i < p->nb; ++i) {
        if (p->b_cnt[i] <= 0) continue;
        const double avg = p->b_sum[i] / (double)p->b_cnt[i];
        if (lo < 0.0 || avg < lo) lo = avg;
    }
    return lo < 0.0 ? 0 : (uint64_t)(lo + 0.5);
}

int pgr_pc_policy_step(pgr_pc_policy * p, const pgr_pc_sample * s, const char ** reason) {
    static const char * none = "";
    if (reason) *reason = none;
    const uint64_t window = pgr_pc_window_bytes(p, s);
    const uint64_t swap = pgr_pc_window_swap(p, s);
    if (p->start_t < 0.0) { p->start_t = s->t; pgr_pc_base_reset(p); }
    /* model load (GGUF hash, weight upload) compresses too: the growth criteria start after
     * the grace; warn and swap-outs count from the first sample */
    const int in_grace = p->load_t >= 0.0 ? (s->t - p->load_t < p->grace_s)
                                          : (s->t - p->start_t < p->max_grace_s);
    if (in_grace) p->graced = 0;
    else if (!p->graced) { p->graced = 1; pgr_pc_base_reset(p); }
    pgr_pc_base_add(p, s);
    const uint64_t base = pgr_pc_policy_base(p);
    const uint64_t creep = s->compressor > base ? (s->compressor - base) * p->page_bytes : 0;
    if (p->n == PGR_PC_RING) {
        memmove(p->ring, p->ring + 1, sizeof(p->ring) - sizeof(p->ring[0]));
        p->n--;
    }
    p->ring[p->n++] = *s;
    const int swapping = swap > p->swap_pages || (swap > 0 && window >= p->compress_bytes / 4);

    if (p->active) {
        if (p->last_restore >= 0.0 && s->t - p->last_restore > 600.0) p->backoff = 0;
        const char * why = NULL;
        if (s->level >= 2) why = s->level >= 4 ? "memory pressure critical" : "memory pressure warn";
        else if (swapping) why = "macOS is swapping";
        else if (!in_grace && window >= p->compress_bytes) why = "macOS is compressing other apps' memory";
        else if (!in_grace && creep >= p->creep_bytes) why = "compressed memory grew over the last minutes";
        if (!why) return 0;
        if (p->last_restore >= 0.0 && s->t - p->last_restore < 600.0 && p->backoff < 3) p->backoff++;
        p->active = 0;
        p->calm_since = -1.0;
        pgr_pc_base_reset(p);             /* creep after a yield counts from here */
        pgr_pc_base_add(p, s);
        if (reason) *reason = why;
        return -1;
    }
    const int calm = s->level == 1 && swap * 4 < p->swap_pages && window < p->compress_bytes / 4 &&
                     creep < p->creep_bytes / 4 * 3;
    if (!calm) { p->calm_since = -1.0; return 0; }
    if (p->calm_since < 0.0) p->calm_since = s->t;
    if (s->t - p->calm_since + 1e-9 >= p->restore_s * (double)(1 << p->backoff)) {
        p->active = 1;
        p->last_restore = s->t;
        p->calm_since = -1.0;
        pgr_pc_base_reset(p);             /* and after a restore */
        pgr_pc_base_add(p, s);
        if (reason) *reason = "memory calm again";
        return +1;
    }
    return 0;
}

/* ------------------------------------------------------------------ state ---- */

#define PGR_PC_MAX_FDS 64

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_fds[PGR_PC_MAX_FDS];
static int g_nfds = 0;
static int g_mode = -1;                  /* -1 = not parsed */
static volatile int g_active = 0;        /* read without the lock for telemetry */
static volatile uint64_t g_yields = 0;
static int g_started = 0;                /* monitor thread started */
static int g_init = 0;                   /* initial state decided */
static double g_load_t = -1.0;           /* pgr_pc_load_done time (monotonic), < 0: not yet */
static volatile int g_fail_readings = 0; /* tests only */

void pgr_pc_test_fail_readings(int on) { g_fail_readings = on ? 1 : 0; }

static int pgr_pc_env_off(const char * v) {
    return !v || !v[0] || !strcmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "false") ||
           !strcasecmp(v, "no");
}

static int pgr_pc_parse_mode(void) {
    const char * v = getenv("PGRN_BUFFERED");
    if (pgr_pc_env_off(v)) return PGR_PC_OFF;
    if (!strcasecmp(v, "auto")) return PGR_PC_AUTO;
    return PGR_PC_ON;                    /* "1", "on", legacy any-value */
}

int pgr_pc_mode(void) {
    pthread_mutex_lock(&g_mu);
    if (g_mode < 0) g_mode = pgr_pc_parse_mode();
    int m = g_mode;
    pthread_mutex_unlock(&g_mu);
    return m;
}

void pgr_pc_reload_env(void) {
    pthread_mutex_lock(&g_mu);
    g_mode = pgr_pc_parse_mode();
    g_init = 0;
    g_active = 0;
    g_load_t = -1.0;
    pthread_mutex_unlock(&g_mu);
}

int pgr_pc_active(void) { return g_active; }
uint64_t pgr_pc_yields(void) { return g_yields; }
int pgr_pc_tracked(void) {
    pthread_mutex_lock(&g_mu);
    int n = g_nfds;
    pthread_mutex_unlock(&g_mu);
    return n;
}

static double pgr_pc_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

void pgr_pc_load_done(void) {
    pthread_mutex_lock(&g_mu);
    g_load_t = pgr_pc_now();
    pthread_mutex_unlock(&g_mu);
}

double pgr_pc_clamp_poll_ms(double ms) {
    if (!(ms >= 50.0)) return 50.0;      /* also NaN: < 1 ms busy-spun the monitor */
    if (ms > 60000.0) return 60000.0;
    return ms;
}

static double pgr_pc_env_num(const char * name, double def) {
    const char * v = getenv(name);
    if (!v || !v[0]) return def;
    char * end = NULL;
    double d = strtod(v, &end);
    return (end && end != v && d > 0.0) ? d : def;
}

/* Fills level, compressor size and swap-outs. Returns 0 on success, -1 if any reading
 * failed (the caller fails closed in auto mode). */
static int pgr_pc_sample_system(pgr_pc_sample * s, uint64_t * page_bytes) {
    s->t = pgr_pc_now();
    s->level = 1;
    s->compressor = 0;
    s->swapouts = 0;
    if (g_fail_readings) { if (page_bytes) *page_bytes = 16384; return -1; }
#if defined(__APPLE__)
    int level = 0; size_t len = sizeof(level);
    const int lv_ok = sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &len, NULL, 0) == 0 && level > 0;
    if (lv_ok) s->level = level;
    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    mach_port_t host = mach_host_self();
    kern_return_t kr = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (page_bytes) {
        vm_size_t ps = 0;
        *page_bytes = host_page_size(host, &ps) == KERN_SUCCESS && ps ? (uint64_t)ps : 16384;
    }
    mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS || !lv_ok) return -1;
    s->compressor = (uint64_t)vm.compressor_page_count;
    s->swapouts = (uint64_t)vm.swapouts;
    return 0;
#else
    if (page_bytes) *page_bytes = 4096;
    return -1;                           /* no monitor off macOS */
#endif
}

static void pgr_pc_apply_fd(int fd, int active) {
#if defined(__APPLE__)
    (void) fcntl(fd, F_NOCACHE, active ? 0 : 1);
#elif defined(__linux__)
    (void) posix_fadvise(fd, 0, 0, active ? POSIX_FADV_NORMAL : POSIX_FADV_RANDOM);
#else
    (void) fd; (void) active;
#endif
}

/* Evict the file's clean pages. Unprivileged: msync(MS_INVALIDATE) on a read-only
 * shared mapping drops them on macOS (mincore 100 % -> 0 %); Linux has fadvise.
 * Returns 0, or the errno of the first failure. */
static int pgr_pc_drop_fd(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0) return errno ? errno : EIO;
    if (st.st_size <= 0) return 0;
#if defined(__linux__)
    return posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#else
    const off_t chunk = (off_t)1 << 30;
    for (off_t off = 0; off < st.st_size; off += chunk) {
        size_t len = (size_t)((st.st_size - off) < chunk ? (st.st_size - off) : chunk);
        void * p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
        if (p == MAP_FAILED) return errno ? errno : EIO;
        const int rc = msync(p, len, MS_INVALIDATE);
        const int err = errno;
        munmap(p, len);
        if (rc != 0) return err ? err : EIO;
    }
    return 0;
#endif
}

int pgr_pc_set_active(int active, int drop, const char * reason) {
    active = active ? 1 : 0;
    int dups[PGR_PC_MAX_FDS];
    int ndups = 0, nfds = 0, dup_failed = 0;
    pthread_mutex_lock(&g_mu);
    const int changed = g_active != active;
    for (int i = 0; i < g_nfds; ++i) pgr_pc_apply_fd(g_fds[i], active);
    if (!active && drop) {
        /* one drop per file, not per fd: several fds may share an inode. dup() so the
         * fds stay valid for the drop after the lock is released (a stream may close). */
        for (int i = 0; i < g_nfds; ++i) {
            struct stat a;
            if (fstat(g_fds[i], &a) != 0) continue;
            int seen = 0;
            for (int j = 0; j < i && !seen; ++j) {
                struct stat b;
                seen = fstat(g_fds[j], &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
            }
            if (seen) continue;
            const int d = dup(g_fds[i]);
            if (d >= 0) dups[ndups++] = d; else dup_failed++;
        }
    }
    g_active = active;
    if (changed && !active) g_yields++;
    nfds = g_nfds;
    pthread_mutex_unlock(&g_mu);

    /* the drop (113-339 ms measured for 10-19 GB) runs without the lock: reads and
     * track/untrack are not held up */
    double dt = 0.0;
    int dropped = 0, failed = dup_failed, first_err = dup_failed ? EMFILE : 0;
    if (ndups > 0) {
        const double t0 = pgr_pc_now();
        for (int i = 0; i < ndups; ++i) {
            const int err = pgr_pc_drop_fd(dups[i]);
            if (err == 0) dropped++;
            else { failed++; if (!first_err) first_err = err; }
            close(dups[i]);
        }
        dt = pgr_pc_now() - t0;
    }
    if (changed) {
        if (active) {
            fprintf(stderr, "[PGRN] page cache: buffered reads ON (%s), %d fds\n", reason ? reason : "", nfds);
        } else if (drop && failed == 0) {
            fprintf(stderr, "[PGRN] page cache: buffered reads OFF (%s), %d fds, cached PGRN pages dropped "
                    "(%d file%s), %.0f ms\n", reason ? reason : "", nfds, dropped, dropped == 1 ? "" : "s", dt * 1000.0);
        } else if (drop) {
            fprintf(stderr, "[PGRN] page cache: buffered reads OFF (%s), %d fds, cached pages dropped for %d of "
                    "%d files (first error: %s), %.0f ms\n", reason ? reason : "", nfds, dropped, dropped + failed,
                    strerror(first_err), dt * 1000.0);
        } else {
            fprintf(stderr, "[PGRN] page cache: buffered reads OFF (%s), %d fds\n", reason ? reason : "", nfds);
        }
    }
    return nfds;
}

static void * pgr_pc_monitor(void * arg) {
    const int mode = (int)(intptr_t)arg;
    const double poll_ms = pgr_pc_clamp_poll_ms(pgr_pc_env_num("PGRN_BUFFERED_POLL_MS", 1000.0));
    const double restore_s = pgr_pc_env_num("PGRN_BUFFERED_RESTORE_S", 30.0);
    const double compress_mb = pgr_pc_env_num("PGRN_BUFFERED_COMPRESS_MB", 1024.0);
    const double creep_mb = pgr_pc_env_num("PGRN_BUFFERED_CREEP_MB", 3072.0);
    const double grace_s = pgr_pc_env_num("PGRN_BUFFERED_GRACE_S", 30.0);
    const double swap_pages = pgr_pc_env_num("PGRN_BUFFERED_SWAP_PAGES", 256.0);
    const long long ns = (long long)(poll_ms * 1e6);
    const struct timespec ts = { (time_t)(ns / 1000000000LL), (long)(ns % 1000000000LL) };
    pgr_pc_policy pol;
    int have_policy = 0, failing = 0;
    double seen_load_t = -1.0;
    for (int first = 1;; first = 0) {
        if (!first) nanosleep(&ts, NULL);
        pgr_pc_sample s;
        uint64_t page = 0;
        if (pgr_pc_sample_system(&s, &page) != 0) {
            if (!failing) {
                fprintf(stderr, "[PGRN] page cache: memory readings unavailable — %s; retrying every %.0f ms\n",
                        mode == PGR_PC_AUTO ? "auto mode stays on F_NOCACHE (fail closed)"
                                            : "buffered reads stay on without the pressure fallback", poll_ms);
                failing = 1;
            }
            if (mode == PGR_PC_AUTO && g_active) pgr_pc_set_active(0, 1, "memory readings unavailable");
            have_policy = 0;             /* a gap: start the policy fresh once readings return */
            continue;
        }
        if (failing) {
            fprintf(stderr, "[PGRN] page cache: memory readings available again\n");
            failing = 0;
        }
        pthread_mutex_lock(&g_mu);
        const double load_t = g_load_t;
        pthread_mutex_unlock(&g_mu);
        if (!have_policy) {
            pgr_pc_policy_init(&pol, g_active, restore_s, (uint64_t)(compress_mb * 1048576.0),
                               (uint64_t)(creep_mb * 1048576.0), page);
            pol.grace_s = grace_s;
            pol.swap_pages = (uint64_t)swap_pages;
            have_policy = 1;
            seen_load_t = -1.0;
        }
        if (load_t >= 0.0 && load_t != seen_load_t) {   /* a (new) model load finished: grace from now */
            pol.load_t = load_t;
            pol.graced = 0;
            seen_load_t = load_t;
        }
        pol.active = g_active;           /* a manual switch (tests) wins */
        const char * why = NULL;
        const int d = pgr_pc_policy_step(&pol, &s, &why);
        if (d < 0) pgr_pc_set_active(0, 1, why);
        else if (d > 0) pgr_pc_set_active(1, 0, why);
    }
    return NULL;
}

void pgr_pc_track(int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_mu);
    if (g_mode < 0) g_mode = pgr_pc_parse_mode();
    if (g_mode == PGR_PC_OFF) {
        pthread_mutex_unlock(&g_mu);
        pgr_io_hint_random(fd);          /* unchanged default path */
        return;
    }
    if (!g_init) {
        g_init = 1;
        int start = 1;
        const char * why_off = "";
        if (g_mode == PGR_PC_AUTO) {
            pgr_pc_sample s;
            if (pgr_pc_sample_system(&s, NULL) != 0) { start = 0; why_off = " (memory readings unavailable: fail closed)"; }
            else if (s.level != 1) { start = 0; why_off = " (pressure not normal)"; }
        }
        g_active = start;
        const char * fb = getenv("PGRN_BUFFERED_FALLBACK");
        const int fallback = !(fb && pgr_pc_env_off(fb));
        const char * raw = getenv("PGRN_BUFFERED");
        fprintf(stderr, "[PGRN] page cache: PGRN_BUFFERED=%s -> mode %s, buffered reads %s%s at start, pressure fallback %s\n",
                raw ? raw : "", g_mode == PGR_PC_AUTO ? "auto" : "on", start ? "ON" : "OFF", why_off,
                fallback ? "on" : "off (PGRN_BUFFERED_FALLBACK=0)");
        if (fallback && !g_started) {
            pthread_t th;
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &at, pgr_pc_monitor, (void *)(intptr_t)g_mode) == 0) g_started = 1;
            else if (g_mode == PGR_PC_AUTO) { g_active = 0; fprintf(stderr, "[PGRN] page cache: monitor thread failed, F_NOCACHE\n"); }
            pthread_attr_destroy(&at);
        }
    }
    if (g_nfds < PGR_PC_MAX_FDS) {
        g_fds[g_nfds++] = fd;
        pgr_pc_apply_fd(fd, g_active);
    } else {
        pgr_pc_apply_fd(fd, 0);          /* untracked: a runtime switch cannot reach it */
    }
    pthread_mutex_unlock(&g_mu);
}

void pgr_pc_untrack(int fd) {
    if (fd < 0) return;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < g_nfds; ++i) {
        if (g_fds[i] == fd) { g_fds[i] = g_fds[--g_nfds]; break; }
    }
    pthread_mutex_unlock(&g_mu);
}

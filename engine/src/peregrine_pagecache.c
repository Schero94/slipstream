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
    p->page_bytes = page_bytes ? page_bytes : 16384;
    p->restore_s = restore_s > 0.0 ? restore_s : 30.0;
    p->active = active ? 1 : 0;
    p->calm_since = -1.0;
    p->last_restore = -1.0;
    p->grace_s = 30.0;
    p->start_t = -1.0;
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

int pgr_pc_policy_step(pgr_pc_policy * p, const pgr_pc_sample * s, const char ** reason) {
    static const char * none = "";
    if (reason) *reason = none;
    const uint64_t window = pgr_pc_window_bytes(p, s);
    const int swapped = p->n > 0 && s->swapouts > p->ring[p->n - 1].swapouts;
    if (p->start_t < 0.0) { p->start_t = s->t; p->base = s->compressor; }
    if (s->compressor < p->base) p->base = s->compressor;
    const uint64_t creep = (s->compressor - p->base) * p->page_bytes;
    /* model load (GGUF hash, weight upload) compresses too: the growth criterion starts
     * after the grace period; warn and swap-outs count from the first sample */
    const int in_grace = s->t - p->start_t < p->grace_s;
    if (p->n == (int)(sizeof(p->ring) / sizeof(p->ring[0]))) {
        memmove(p->ring, p->ring + 1, sizeof(p->ring) - sizeof(p->ring[0]));
        p->n--;
    }
    p->ring[p->n++] = *s;

    if (p->active) {
        if (p->last_restore >= 0.0 && s->t - p->last_restore > 600.0) p->backoff = 0;
        const char * why = NULL;
        if (s->level >= 2) why = s->level >= 4 ? "memory pressure critical" : "memory pressure warn";
        else if (swapped) why = "macOS is swapping";
        else if (!in_grace && window >= p->compress_bytes) why = "macOS is compressing other apps' memory";
        else if (creep >= p->creep_bytes) why = "compressed memory grew since start";
        if (!why) return 0;
        if (p->last_restore >= 0.0 && s->t - p->last_restore < 600.0 && p->backoff < 3) p->backoff++;
        p->active = 0;
        p->calm_since = -1.0;
        if (reason) *reason = why;
        return -1;
    }
    const int calm = s->level == 1 && !swapped && window < p->compress_bytes / 4 &&
                     creep < p->creep_bytes / 4 * 3;
    if (!calm) { p->calm_since = -1.0; return 0; }
    if (p->calm_since < 0.0) p->calm_since = s->t;
    if (s->t - p->calm_since + 1e-9 >= p->restore_s * (double)(1 << p->backoff)) {
        p->active = 1;
        p->last_restore = s->t;
        p->calm_since = -1.0;
        if (reason) *reason = "memory calm again";
        return +1;
    }
    return 0;
}

/* ------------------------------------------------------------------ state ---- */

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_fds[64];
static int g_nfds = 0;
static int g_mode = -1;                  /* -1 = not parsed */
static volatile int g_active = 0;        /* read without the lock for telemetry */
static volatile uint64_t g_yields = 0;
static int g_started = 0;                /* monitor thread started */
static int g_init = 0;                   /* initial state decided */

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

static double pgr_pc_env_num(const char * name, double def) {
    const char * v = getenv(name);
    if (!v || !v[0]) return def;
    char * end = NULL;
    double d = strtod(v, &end);
    return (end && end != v && d > 0.0) ? d : def;
}

/* Fills level, compressor size and swap-outs. Returns 0 on success. */
static int pgr_pc_sample_system(pgr_pc_sample * s, uint64_t * page_bytes) {
    s->t = pgr_pc_now();
    s->level = 1;
    s->compressor = 0;
    s->swapouts = 0;
#if defined(__APPLE__)
    int level = 0; size_t len = sizeof(level);
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &level, &len, NULL, 0) == 0 && level > 0) s->level = level;
    vm_statistics64_data_t vm;
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    mach_port_t host = mach_host_self();
    kern_return_t kr = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (page_bytes) {
        vm_size_t ps = 0;
        *page_bytes = host_page_size(host, &ps) == KERN_SUCCESS && ps ? (uint64_t)ps : 16384;
    }
    mach_port_deallocate(mach_task_self(), host);
    if (kr != KERN_SUCCESS) return -1;
    s->compressor = (uint64_t)vm.compressor_page_count;
    s->swapouts = (uint64_t)vm.swapouts;
    return 0;
#else
    if (page_bytes) *page_bytes = 4096;
    return -1;                           /* no monitor off macOS: buffered stays as requested */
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
 * shared mapping drops them on macOS (mincore 100 % -> 0 %); Linux has fadvise. */
static void pgr_pc_drop_fd(int fd) {
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) return;
#if defined(__linux__)
    (void) posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#else
    const off_t chunk = (off_t)1 << 30;
    for (off_t off = 0; off < st.st_size; off += chunk) {
        size_t len = (size_t)((st.st_size - off) < chunk ? (st.st_size - off) : chunk);
        void * p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
        if (p == MAP_FAILED) return;
        (void) msync(p, len, MS_INVALIDATE);
        munmap(p, len);
    }
#endif
}

static int pgr_pc_set_active_locked(int active, int drop, const char * reason) {
    active = active ? 1 : 0;
    const int changed = g_active != active;
    for (int i = 0; i < g_nfds; ++i) pgr_pc_apply_fd(g_fds[i], active);
    double dt = 0.0;
    if (!active && drop) {
        const double t0 = pgr_pc_now();
        /* one drop per file, not per fd: several fds may share an inode */
        for (int i = 0; i < g_nfds; ++i) {
            struct stat a;
            if (fstat(g_fds[i], &a) != 0) continue;
            int seen = 0;
            for (int j = 0; j < i && !seen; ++j) {
                struct stat b;
                seen = fstat(g_fds[j], &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
            }
            if (!seen) pgr_pc_drop_fd(g_fds[i]);
        }
        dt = pgr_pc_now() - t0;
    }
    g_active = active;
    if (changed) {
        if (!active) g_yields++;
        if (active) {
            fprintf(stderr, "[PGRN] page cache: buffered reads ON (%s), %d fds\n", reason ? reason : "", g_nfds);
        } else {
            fprintf(stderr, "[PGRN] page cache: buffered reads OFF (%s), %d fds%s, %.0f ms\n",
                    reason ? reason : "", g_nfds, drop ? ", cached PGRN pages dropped" : "", dt * 1000.0);
        }
    }
    return g_nfds;
}

int pgr_pc_set_active(int active, int drop, const char * reason) {
    pthread_mutex_lock(&g_mu);
    int n = pgr_pc_set_active_locked(active, drop, reason);
    pthread_mutex_unlock(&g_mu);
    return n;
}

static void * pgr_pc_monitor(void * arg) {
    (void) arg;
    const double poll_ms = pgr_pc_env_num("PGRN_BUFFERED_POLL_MS", 1000.0);
    const double restore_s = pgr_pc_env_num("PGRN_BUFFERED_RESTORE_S", 30.0);
    const double compress_mb = pgr_pc_env_num("PGRN_BUFFERED_COMPRESS_MB", 1024.0);
    const double creep_mb = pgr_pc_env_num("PGRN_BUFFERED_CREEP_MB", 3072.0);
    pgr_pc_sample s;
    uint64_t page = 0;
    if (pgr_pc_sample_system(&s, &page) != 0) return NULL;
    pgr_pc_policy pol;
    pgr_pc_policy_init(&pol, g_active, restore_s, (uint64_t)(compress_mb * 1048576.0),
                       (uint64_t)(creep_mb * 1048576.0), page);
    const char * why = NULL;
    (void) pgr_pc_policy_step(&pol, &s, &why);
    struct timespec ts = { (time_t)(poll_ms / 1000.0), (long)(((long long)poll_ms % 1000) * 1000000LL) };
    for (;;) {
        nanosleep(&ts, NULL);
        if (pgr_pc_sample_system(&s, NULL) != 0) continue;
        pol.active = g_active;           /* a manual switch (tests) wins */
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
        pgr_pc_sample s;
        if (g_mode == PGR_PC_AUTO && pgr_pc_sample_system(&s, NULL) == 0 && s.level != 1) start = 0;
        g_active = start;
        const char * fb = getenv("PGRN_BUFFERED_FALLBACK");
        const int fallback = !(fb && pgr_pc_env_off(fb));
        fprintf(stderr, "[PGRN] page cache: mode %s, buffered reads %s at start, pressure fallback %s\n",
                g_mode == PGR_PC_AUTO ? "auto" : "on", start ? "ON" : "OFF (pressure not normal)",
                fallback ? "on" : "off");
        if (fallback && !g_started) {
            pthread_t th;
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&th, &at, pgr_pc_monitor, NULL) == 0) g_started = 1;
            pthread_attr_destroy(&at);
        }
    }
    if (g_nfds < (int)(sizeof(g_fds) / sizeof(g_fds[0]))) {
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

/* peregrine_pagecache.h — runtime page-cache policy for the PGRN expert file.
 *
 * By default every PGRN fd is opened with F_NOCACHE (peregrine_io.h): Slipstream keeps
 * its own bounded expert cache and the kernel's copy competes with it. On a Mac with
 * free memory the kernel's copy is a large win instead (bench/RESULTS.md 2026-11-28:
 * +75 % Groot / +48 % Qwen3.6 decode at 4 GiB, lossless). The catch measured there:
 * hot PGRN pages are kept while macOS compresses other apps, so "warn" comes earlier.
 *
 * This module lets the engine read buffered while memory is plentiful and hand the
 * memory back when it is not:
 *
 *   PGRN_BUFFERED unset / "" / 0 / off / false / no
 *                                   F_NOCACHE as before (no monitor, no change). NOTE:
 *                                   before 2026-11-28 any set value, "0" and "" included,
 *                                   meant buffered.
 *   PGRN_BUFFERED=1 (any other)     buffered from the start + pressure fallback (before
 *                                   2026-11-28: buffered for the whole run, no fallback —
 *                                   that is PGRN_BUFFERED_FALLBACK=0 now).
 *   PGRN_BUFFERED=auto              same, but starts buffered only if the system memory
 *                                   pressure is normal at the first open and the memory
 *                                   monitor works (fail closed).
 *   PGRN_BUFFERED_FALLBACK=0        disables the fallback (buffered for the whole run —
 *                                   the 2026-11-28 experiment arm, and the old meaning of
 *                                   PGRN_BUFFERED=1 for DRAM-less external drives). The app
 *                                   sets it for "On" when the PGRN lives on an external disk.
 *
 * Load-time one-shot passes never use the page cache whatever the mode: the GGUF identity
 * hash and the dual-SSD mirror probe read through their own F_NOCACHE fds.
 *
 * Fallback: a monitor thread samples the memory-pressure level, the compressor size and
 * the swap-out counter every PGRN_BUFFERED_POLL_MS (1000, clamped >= 50). It yields — sets
 * F_NOCACHE on every tracked PGRN fd and drops the file's clean pages from the cache (mmap +
 * msync(MS_INVALIDATE), unprivileged, verified with mincore; done outside the lock on dup()ed
 * fds) — when
 *   - the level leaves normal, OR
 *   - macOS swapped out more than PGRN_BUFFERED_SWAP_PAGES (256) pages within 10 s, or swapped
 *     at all while the compressor grew >= 1/4 of the growth threshold in those 10 s, OR
 *   - the compressor grew by >= PGRN_BUFFERED_COMPRESS_MB (1024) within 10 s (with hot PGRN
 *     pages macOS compresses other apps from the first GiB of an external squeeze, ~1 GiB per
 *     3 s in the 2026-11-28 test, long before "warn"; a normal buffered session grew it
 *     <= 0.68 GiB in any 10 s), OR
 *   - the compressor sits >= PGRN_BUFFERED_CREEP_MB (3072) above its baseline: the lowest
 *     30 s average within the last 5 min (sliding), re-set at every yield, every restore and
 *     at the end of the load grace — the slow version (a normal buffered Groot session on a
 *     full 36 GB Mac grew it by 1.5 GiB over 60 s where F_NOCACHE grew it by 0). A sliding
 *     baseline cannot latch: slow unrelated drift, a squeeze long gone or an app that quit
 *     (compressor drop) age out of it.
 * The two growth criteria wait for the model load: they start PGRN_BUFFERED_GRACE_S (30) s
 * after pgr_pc_load_done() (called at the end of the model load), or 120 s after the first
 * PGRN open if no load-done ever arrives. Warn and swap count from the first sample.
 * It restores buffered reads after the system stayed calm (level normal, < 1/4 of the swap
 * bound per window, < 1/4 of the growth threshold per window, compressor below 3/4 of the
 * creep bound over its baseline) for PGRN_BUFFERED_RESTORE_S (30) s; every yield within
 * 10 min of the last restore doubles that wait (max 8x) so a held squeeze cannot make it flap.
 * If the memory readings fail, auto mode stays on F_NOCACHE (logged once, retried every poll).
 * Reads only change where bytes come from: lossless.
 */
#ifndef PEREGRINE_PAGECACHE_H
#define PEREGRINE_PAGECACHE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { PGR_PC_OFF = 0, PGR_PC_ON = 1, PGR_PC_AUTO = 2 };

/* Mode parsed from PGRN_BUFFERED (cached; pgr_pc_reload_env re-reads, for tests). */
int  pgr_pc_mode(void);
void pgr_pc_reload_env(void);

/* Track an expert-record fd: applies the current cache mode (F_NOCACHE unless buffered
 * is active) and registers it so a runtime switch reaches it. Starts the monitor on the
 * first fd when the mode is on/auto. Untrack BEFORE close(). */
void pgr_pc_track(int fd);
void pgr_pc_untrack(int fd);

/* The model finished loading: the growth criteria's grace starts now. */
void pgr_pc_load_done(void);

/* 1 = buffered reads active, 0 = F_NOCACHE (mode off, or yielded to memory pressure). */
int      pgr_pc_active(void);
uint64_t pgr_pc_yields(void);     /* number of buffered -> F_NOCACHE switches so far */
int      pgr_pc_tracked(void);    /* number of tracked fds (tests) */

/* Switch every tracked fd now. drop != 0 also evicts the tracked files' clean pages (after
 * the lock is released, on dup()ed fds). Returns the number of fds switched. Logs the
 * transition once per change. */
int pgr_pc_set_active(int active, int drop, const char * reason);

/* Clamp for PGRN_BUFFERED_POLL_MS (tests). */
double pgr_pc_clamp_poll_ms(double ms);
/* Tests: make every memory reading fail (fail-closed path). */
void pgr_pc_test_fail_readings(int on);

/* ---- policy (pure, unit-tested) ---- */
typedef struct {
    double   t;             /* seconds, monotonic */
    int      level;         /* kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical */
    uint64_t compressor;    /* pages occupied by the compressor (vm_statistics64.compressor_page_count) */
    uint64_t swapouts;      /* cumulative swap-outs (pages) */
} pgr_pc_sample;

#define PGR_PC_RING    256
#define PGR_PC_BUCKETS 10

typedef struct {
    /* config */
    double   window_s;            /* compressor-growth / swap window (10 s) */
    uint64_t compress_bytes;      /* yield when the compressor grew this much within the window */
    uint64_t creep_bytes;         /* yield when it sits this much above its sliding baseline */
    double   creep_window_s;      /* sliding baseline window (300 s, PGR_PC_BUCKETS buckets) */
    uint64_t swap_pages;          /* yield when more pages than this were swapped out in the window */
    uint64_t page_bytes;
    double   restore_s;           /* base calm time before restoring */
    double   grace_s;             /* growth criteria ignored this long after the load finished (30 s) */
    double   max_grace_s;         /* ... or this long after the first sample without a load-done (120 s) */
    /* state */
    int      active;
    int      backoff;             /* restore wait multiplier exponent (0..3) */
    double   calm_since;          /* < 0: not calm */
    double   last_restore;        /* t of the last restore (< 0: never) */
    double   start_t;             /* t of the first sample (< 0: none yet) */
    double   load_t;              /* t of the load-done (< 0: not yet); set by the caller */
    int      graced;              /* grace over and the baseline re-set after it */
    int      nb;                  /* baseline buckets (30 s averages), oldest first */
    double   b_start[PGR_PC_BUCKETS];
    double   b_sum[PGR_PC_BUCKETS];
    int      b_cnt[PGR_PC_BUCKETS];
    int      n;                   /* samples in ring */
    pgr_pc_sample ring[PGR_PC_RING];
} pgr_pc_policy;

void pgr_pc_policy_init(pgr_pc_policy * p, int active, double restore_s, uint64_t compress_bytes,
                        uint64_t creep_bytes, uint64_t page_bytes);
/* Feed one sample. Returns +1 = restore buffered, -1 = yield, 0 = no change; *reason set. */
int  pgr_pc_policy_step(pgr_pc_policy * p, const pgr_pc_sample * s, const char ** reason);
/* Current creep baseline in pages (tests / diagnostics). */
uint64_t pgr_pc_policy_base(const pgr_pc_policy * p);

#ifdef __cplusplus
}
#endif
#endif

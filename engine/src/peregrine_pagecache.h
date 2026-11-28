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
 *   PGRN_BUFFERED unset / 0 / off   F_NOCACHE as before (no monitor, no change).
 *   PGRN_BUFFERED=1 (any other)     buffered from the start + pressure fallback.
 *   PGRN_BUFFERED=auto              same, but starts buffered only if the system memory
 *                                   pressure is normal at the first open.
 *   PGRN_BUFFERED_FALLBACK=0        disables the fallback (buffered for the whole run —
 *                                   the 2026-11-28 experiment arm).
 *
 * Fallback: a monitor thread samples the memory-pressure level, the compressor size and
 * the swap-out counter every PGRN_BUFFERED_POLL_MS (1000). It yields — sets F_NOCACHE on
 * every tracked PGRN fd and drops the file's clean pages from the cache (mmap +
 * msync(MS_INVALIDATE), unprivileged, verified with mincore) — when the level leaves
 * normal, OR anything was swapped out, OR the compressor grew by >=
 * PGRN_BUFFERED_COMPRESS_MB (1024) within 10 s. With hot PGRN pages macOS compresses
 * other apps from the first GiB of an external squeeze (~1 GiB per 3 s in the
 * 2026-11-28 test), long before "warn"; a normal buffered session grew it <= 0.68 GiB
 * in any 10 s (model load included; the growth criterion also waits 30 s after start
 * for the load to finish), OR the compressor grew by >= PGRN_BUFFERED_CREEP_MB (3072) above
 * the lowest size seen since start — the slow version: a normal buffered Groot session
 * on a full 36 GB Mac grew it by 1.5 GiB over 60 s where the F_NOCACHE session grew it by 0
 * (2026-11-28 probe), so this bounds what the page cache may cost other apps. It restores buffered reads after the system stayed
 * calm (level normal, no swap-out, < 1/4 of the threshold per window, compressor back
 * below 3/4 of the creep bound) for
 * PGRN_BUFFERED_RESTORE_S (30) s;
 * every yield within 10 min of the last restore doubles that wait (max 8x) so a held
 * squeeze cannot make it flap. Reads only change where bytes come from: lossless.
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

/* 1 = buffered reads active, 0 = F_NOCACHE (mode off, or yielded to memory pressure). */
int      pgr_pc_active(void);
uint64_t pgr_pc_yields(void);     /* number of buffered -> F_NOCACHE switches so far */
int      pgr_pc_tracked(void);    /* number of tracked fds (tests) */

/* Switch every tracked fd now. drop != 0 also evicts the tracked files' clean pages.
 * Returns the number of fds switched. Logs the transition once per change. */
int pgr_pc_set_active(int active, int drop, const char * reason);

/* ---- policy (pure, unit-tested) ---- */
typedef struct {
    double   t;             /* seconds, monotonic */
    int      level;         /* kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical */
    uint64_t compressor;    /* pages occupied by the compressor (vm_statistics64.compressor_page_count) */
    uint64_t swapouts;      /* cumulative swap-outs */
} pgr_pc_sample;

typedef struct {
    /* config */
    double   window_s;            /* compressor-growth window (10 s) */
    uint64_t compress_bytes;      /* yield when the compressor grew this much within the window */
    uint64_t creep_bytes;         /* yield when it grew this much above its lowest size since start */
    uint64_t page_bytes;
    double   restore_s;           /* base calm time before restoring */
    double   grace_s;             /* growth criterion ignored this long after the first sample (30 s) */
    /* state */
    int      active;
    int      backoff;             /* restore wait multiplier exponent (0..3) */
    double   calm_since;          /* < 0: not calm */
    double   last_restore;        /* t of the last restore (< 0: never) */
    double   start_t;             /* t of the first sample (< 0: none yet) */
    uint64_t base;                /* lowest compressor size seen (pages) */
    int      n;                   /* samples in ring */
    pgr_pc_sample ring[64];
} pgr_pc_policy;

void pgr_pc_policy_init(pgr_pc_policy * p, int active, double restore_s, uint64_t compress_bytes,
                        uint64_t creep_bytes, uint64_t page_bytes);
/* Feed one sample. Returns +1 = restore buffered, -1 = yield, 0 = no change; *reason set. */
int  pgr_pc_policy_step(pgr_pc_policy * p, const pgr_pc_sample * s, const char ** reason);

#ifdef __cplusplus
}
#endif
#endif

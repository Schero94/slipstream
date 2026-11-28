/* peregrine_io.h — one place to say how a file will be read, per platform.
 *
 * PGRN manages its expert cache in user space against an explicit RAM budget, so
 * the kernel keeping a second copy is not a bonus: it is a competitor for the very
 * memory the budget is protecting. On macOS one fcntl says all of that at once.
 * Linux needs the same intent spelled out differently, and — this is the part that
 * bit us — `fcntl(fd, F_NOCACHE, 1)` is not portable in the silent way it looks:
 * F_NOCACHE is undefined there, so the previous `#define F_NOCACHE 48` fallback
 * issued an unknown fcntl command that failed with EINVAL and was discarded. The
 * reads then ran fully buffered with readahead — the opposite of what every call
 * site asked for.
 *
 * The functions below therefore name the access pattern rather than the syscall:
 *
 *   pgr_io_hint_random      scattered record reads (expert streaming)
 *   pgr_io_hint_sequential  one pass front to back (hashing, converting)
 *   pgr_io_forget           this range is consumed; no need to keep it
 *   pgr_io_nocache          one-shot pass whose pages are never read again (GGUF
 *                           identity hash, disk probe): uncached even with PGRN_BUFFERED
 *
 * PGRN_BUFFERED disables the hints (not pgr_io_nocache), for drives that genuinely run
 * smoother through the page cache (DRAM-less externals) and to use free RAM as a second
 * expert cache.
 * Expert-record fds go through peregrine_pagecache.h, which can switch them back to
 * F_NOCACHE at runtime under memory pressure.
 *
 * The macOS path is deliberately unchanged — plain F_NOCACHE, no added F_RDAHEAD —
 * because every published measurement was taken with exactly that.
 */
#ifndef PEREGRINE_IO_H
#define PEREGRINE_IO_H

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#if defined(__APPLE__)
#include <fcntl.h>
#elif defined(__linux__)
#include <fcntl.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* PGRN_BUFFERED: unset / "" / 0 / off / false / no = not requested; auto, 1, on (and any
 * other value, as before) = requested. The runtime on/off switch for expert reads lives in
 * peregrine_pagecache.h; this header only answers "may load-time passes use the cache". */
static inline int pgr_io_buffered_requested(void) {
    const char * v = getenv("PGRN_BUFFERED");
    if (!v || !v[0] || !strcmp(v, "0") || !strcasecmp(v, "off") || !strcasecmp(v, "false") ||
            !strcasecmp(v, "no")) return 0;
    return 1;
}

static inline void pgr_io_hint_random(int fd) {
    if (fd < 0 || pgr_io_buffered_requested()) return;
#if defined(__APPLE__)
    (void) fcntl(fd, F_NOCACHE, 1);
#elif defined(__linux__)
    /* POSIX_FADV_RANDOM switches readahead off: an expert record is one bounded
     * read at an offset nobody can predict from the last one, so reading ahead
     * only spends bandwidth on data that will be dropped. */
    (void) posix_fadvise(fd, 0, 0, POSIX_FADV_RANDOM);
#else
    (void) fd;
#endif
}

/* Always uncached, whatever PGRN_BUFFERED says. The identity hash reads the whole GGUF
 * once at every start; with PGRN_BUFFERED it used to fill the page cache with ~11-21 GB
 * the pressure fallback never dropped (it only knows the PGRN fds). 8 MiB reads keep it at
 * 1.7-1.9 GB/s without read-ahead (bench/RESULTS.md 2026-11-28). */
static inline void pgr_io_nocache(int fd, int sequential) {
    if (fd < 0) return;
#if defined(__APPLE__)
    (void) sequential;
    (void) fcntl(fd, F_NOCACHE, 1);
#elif defined(__linux__)
    (void) posix_fadvise(fd, 0, 0, sequential ? POSIX_FADV_SEQUENTIAL : POSIX_FADV_RANDOM);
#else
    (void) fd; (void) sequential;
#endif
}

static inline void pgr_io_hint_sequential(int fd) {
    if (fd < 0 || pgr_io_buffered_requested()) return;
#if defined(__APPLE__)
    (void) fcntl(fd, F_NOCACHE, 1);
#elif defined(__linux__)
    (void) posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
#else
    (void) fd;
#endif
}

/* Best effort by construction: Linux only drops clean pages, and macOS has
 * already been told not to keep any. Length 0 means "to end of file". */
static inline void pgr_io_forget(int fd, long long offset, long long length) {
    if (fd < 0 || pgr_io_buffered_requested()) return;
#if defined(__linux__)
    (void) posix_fadvise(fd, (off_t) offset, (off_t) length, POSIX_FADV_DONTNEED);
#else
    (void) fd; (void) offset; (void) length;
#endif
}

#ifdef __cplusplus
}
#endif
#endif

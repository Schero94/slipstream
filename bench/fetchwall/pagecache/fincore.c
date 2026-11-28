/* fincore — how much of each file is resident in macOS's unified buffer cache.
 * mmap(PROT_READ) + mincore(); touches no page, so it does not change the answer.
 * usage: fincore FILE...   -> "<resident_MiB> <size_MiB> <pct> <path>" per file */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char ** argv) {
    long pg = sysconf(_SC_PAGESIZE);
    int rc = 0;
    for (int i = 1; i < argc; ++i) {
        int fd = open(argv[i], O_RDONLY);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size == 0) { perror(argv[i]); rc = 1; if (fd >= 0) close(fd); continue; }
        size_t len = (size_t) st.st_size, res = 0;
        const size_t chunk = (size_t) 1 << 30;           /* map 1 GiB at a time */
        char * vec = malloc(chunk / pg + 1);
        for (size_t off = 0; off < len; off += chunk) {
            size_t n = len - off < chunk ? len - off : chunk;
            void * p = mmap(NULL, n, PROT_READ, MAP_SHARED, fd, (off_t) off);
            if (p == MAP_FAILED) { perror("mmap"); rc = 1; break; }
            size_t np = (n + pg - 1) / pg;
            if (mincore(p, n, vec) == 0)
                for (size_t k = 0; k < np; ++k) if (vec[k] & MINCORE_INCORE) res += (size_t) pg;
            munmap(p, n);
        }
        free(vec); close(fd);
        printf("%.0f %.0f %.1f %s\n", res / 1048576.0, len / 1048576.0, 100.0 * res / len, argv[i]);
    }
    return rc;
}

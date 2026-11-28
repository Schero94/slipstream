/* fdrop — drop a file's clean pages from macOS's file cache, unprivileged:
 * read-only shared mmap + msync(MS_INVALIDATE), 1 GiB at a time. Verified with fincore
 * (100 % -> 0 % resident; the next read runs at SSD speed). Changes no system setting.
 * usage: fdrop FILE... */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
int main(int argc, char ** argv) {
    int rc = 0;
    for (int i = 1; i < argc; ++i) {
        int fd = open(argv[i], O_RDONLY); struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0) { perror(argv[i]); rc = 1; continue; }
        const off_t chunk = (off_t)1 << 30;
        for (off_t off = 0; off < st.st_size; off += chunk) {
            size_t len = (size_t)((st.st_size - off) < chunk ? (st.st_size - off) : chunk);
            void * p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, off);
            if (p == MAP_FAILED) { perror("mmap"); rc = 1; break; }
            if (msync(p, len, MS_INVALIDATE) != 0) { perror("msync"); rc = 1; }
            munmap(p, len);
        }
        close(fd);
    }
    return rc;
}

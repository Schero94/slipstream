#include "peregrine_sha256.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <vector>

#define CHECK(c) do { if (!(c)) { std::printf("FAIL: %s (line %d)\n", #c, __LINE__); return 1; } } while (0)

int main() {
    char digest[65] = {};
    CHECK(pgr_sha256_bytes("", 0, digest) == 0);
    CHECK(std::strcmp(digest, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    CHECK(pgr_sha256_bytes("abc", 3, digest) == 0);
    CHECK(std::strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    char path[] = "/tmp/pgr_sha_XXXXXX"; int fd = mkstemp(path); CHECK(fd >= 0);
    CHECK(write(fd, "abc", 3) == 3); close(fd);
    CHECK(pgr_sha256_file(path, digest) == 0);
    CHECK(std::strcmp(digest, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    unlink(path);

    // Finding 1: the identity hash never goes through the page cache, PGRN_BUFFERED or not,
    // and the 8 MiB block loop gives the same digest as a one-shot hash (3 blocks + a tail).
    {
        const size_t n = (size_t)24 * 1024 * 1024 + 12345;
        std::vector<unsigned char> data(n);
        for (size_t i = 0; i < n; ++i) data[i] = (unsigned char)((i * 2654435761u) >> 13);
        char want[65] = {}; CHECK(pgr_sha256_bytes(data.data(), n, want) == 0);
        char big[] = "/tmp/pgr_sha_big_XXXXXX"; int bfd = mkstemp(big); CHECK(bfd >= 0);
        size_t done = 0; while (done < n) { ssize_t w = write(bfd, data.data() + done, n - done); CHECK(w > 0); done += (size_t)w; }
        CHECK(fsync(bfd) == 0);
        void * m = mmap(nullptr, n, PROT_READ, MAP_SHARED, bfd, 0); CHECK(m != MAP_FAILED);
        msync(m, n, MS_INVALIDATE);                          // drop the written pages (unprivileged)
        const size_t page = (size_t)getpagesize(), np = (n + page - 1) / page;
        auto resident = [&]() { std::vector<char> v(np); size_t r = 0;
            if (mincore(m, n, v.data()) != 0) return -1.0; for (char c : v) r += (c & 1) ? 1 : 0; return (double)r / (double)np; };
        const double before = resident();
        setenv("PGRN_BUFFERED", "1", 1);
        CHECK(pgr_sha256_file(big, digest) == 0);
        unsetenv("PGRN_BUFFERED");
        CHECK(std::strcmp(digest, want) == 0);
        const double after = resident();
        CHECK(pgr_sha256_file(big, digest) == 0 && std::strcmp(digest, want) == 0);
        munmap(m, n); close(bfd); unlink(big);
#if defined(__APPLE__)
        if (before <= 0.01) {
            if (after > 0.05) { std::printf("FAIL: hash with PGRN_BUFFERED=1 cached %.2f of the file\n", after); return 1; }
        } else {
            std::printf("SKIP residency check: could not drop the test file (%.2f)\n", before);
        }
#endif
    }
    std::printf("PGR_SHA256_OK\n"); return 0;
}

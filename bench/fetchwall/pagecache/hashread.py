#!/usr/bin/env python3
"""How fast can the load-time GGUF identity hash read with F_NOCACHE? (the engine uses 64 KiB
reads, pgr_sha256_file). usage: hashread.py FILE BLOCK_KIB [GIB_LIMIT]"""
import fcntl, os, sys, time, hashlib
f, bs = sys.argv[1], int(sys.argv[2]) * 1024; lim = float(sys.argv[3]) * 2**30 if len(sys.argv) > 3 else float("inf")
fd = os.open(f, os.O_RDONLY); fcntl.fcntl(fd, 48, 1)   # F_NOCACHE
h = hashlib.sha256(); n = 0; t = time.time()
while n < lim:
    b = os.read(fd, bs)
    if not b: break
    h.update(b); n += len(b)
dt = time.time() - t
print(f"block={bs//1024}KiB read={n/2**30:.2f}GiB {dt:.1f}s {n/dt/1e9:.2f} GB/s")

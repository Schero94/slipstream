#!/usr/bin/env python3
"""Evict target files from macOS's file cache without sudo: read other big files (plain
buffered reads) until every target is < MAX_PCT resident (fincore), reading at least MIN_GB.
usage: evict.py TARGET... (filler files from $EVICT_FILES, ':'-separated)"""
import os, subprocess, sys, time
HERE = os.path.dirname(os.path.abspath(__file__))
FINCORE = os.environ.get("FINCORE", os.path.join(HERE, "fincore"))
fillers = [f for f in os.environ.get("EVICT_FILES", "").split(":") if f]
targets = sys.argv[1:]
MIN_GB = float(os.environ.get("EVICT_MIN_GB", "8")); MAX_PCT = float(os.environ.get("EVICT_MAX_PCT", "2"))
def resident():
    out = subprocess.run([FINCORE, *targets], capture_output=True, text=True).stdout.split("\n")
    return [float(l.split()[2]) for l in out if l.strip()]
buf = bytearray(64 << 20); mv = memoryview(buf); read = 0; t0 = time.time(); r = resident()
print(f"evict: start resident% {r}", flush=True)
done = False
for f in fillers * 2:
    with open(f, "rb", buffering=0) as fh:
        while True:
            n = fh.readinto(mv)
            if not n: break
            read += n
            if read % (4 << 30) < n:
                r = resident()
                if read >= MIN_GB * 2**30 and max(r) < MAX_PCT: done = True; break
    if done: break
r = resident()
print(f"evict: read {read/2**30:.1f} GiB in {time.time()-t0:.0f} s, resident% {r}", flush=True)
sys.exit(0 if max(r) < MAX_PCT else 2)

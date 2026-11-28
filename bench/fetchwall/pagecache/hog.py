#!/usr/bin/env python3
"""Memory-pressure probe: allocate incompressible anonymous memory in STEP_GB steps (random
bytes per 16 KiB page, so the compressor cannot shrink it), up to MAX_GB, stopping early as
soon as kern.memorystatus_vm_pressure_level leaves 1 (normal). Holds HOLD_S seconds, then
frees everything. Also stops if swap grows > SWAP_GUARD_MB. Logs one line per step: step, held GiB, pressure level, swap used MiB,
free/file-backed/compressed pages (GiB), swapouts so far, and the time to spawn /bin/ls (responsiveness).
usage: hog.py LOGFILE"""
import os, re, subprocess, sys, time
STEP = float(os.environ.get("STEP_GB", "1")); MAX = float(os.environ.get("MAX_GB", "20"))
HOLD = float(os.environ.get("HOLD_S", "20")); SWAP_GUARD = float(os.environ.get("SWAP_GUARD_MB", "512")); PAUSE = float(os.environ.get("PAUSE_S", "3"))
log = open(sys.argv[1], "a")
def sh(c): return subprocess.run(c, shell=True, capture_output=True, text=True).stdout
def state():
    lvl = int(sh("sysctl -n kern.memorystatus_vm_pressure_level").strip() or 0)
    sw = float(re.search(r"used = ([0-9.]+)M", sh("sysctl -n vm.swapusage")).group(1))
    v = sh("vm_stat"); g = lambda k: int(re.search(k + r":\s+(\d+)", v).group(1)) * 16384 / 2**30
    return lvl, sw, g("Pages free"), g("File-backed pages"), g("Pages occupied by compressor"), int(re.search(r"Swapouts:\s+(\d+)", v).group(1))
def emit(tag, held):
    lvl, sw, fr, fb, cp, so = state()
    t = time.time(); subprocess.run(["/bin/ls", "/"], capture_output=True); spawn_ms = (time.time() - t) * 1000
    line = f"{time.strftime('%H:%M:%S')}\t{tag}\theld_gib={held:.0f}\tpressure={lvl}\tswap_mb={sw:.0f}\tfree_gib={fr:.2f}\tfile_gib={fb:.2f}\tcompr_gib={cp:.2f}\tswapouts={so}\tspawn_ms={spawn_ms:.1f}"
    print(line, flush=True); log.write(line + "\n"); log.flush(); return lvl, sw
pat = os.urandom(64 << 20); blocks = []; held = 0.0
_, sw0 = emit("start", 0)
while held < MAX:
    b = bytearray(int(STEP * 2**30))
    for off in range(0, len(b), len(pat)): b[off:off + len(pat)] = pat[:len(b) - off]
    blocks.append(b); held += STEP
    time.sleep(PAUSE)
    lvl, sw = emit("step", held)
    if lvl != 1 or sw - sw0 > SWAP_GUARD: break   # stop at "warn" (never go to critical) or on swap growth
t_end = time.time() + HOLD
while time.time() < t_end: time.sleep(5); emit("hold", held)
blocks.clear(); time.sleep(5); emit("released", 0)

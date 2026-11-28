# Slipstream 0.6.1 — the model starts ~3.5× faster, and can use free memory to answer faster

**What you notice first:** pressing Start gets you a ready model in seconds instead of half a minute
or a minute. On an M3 Pro with 36 GB, measured cold (nothing of the model in memory yet):

| Model | Model start in 0.6.0 | Model start in 0.6.1 |
|---|---:|---:|
| Qwen3.6-35B-A3B | 57 s | **16 s** |
| Groot-19B-A3B | 33 s | **9 s** |

This is for everybody, with every setting. Before the model loads, Slipstream checks that the model
file is the one its expert file was made from. That check now reads the file in large blocks
(8 MiB instead of 64 KiB). Same check, same result, 3.5× faster.

## New setting: "Use free memory to speed up the model"

In Settings → Advanced there is a new choice with three options:

- **Auto (recommended, the default).** Careful: it only turns on at Start when your Mac has a lot of free
  memory — enough for the model, its cache and the whole expert file, plus 4 GiB to spare. On a 36 GB Mac
  with a browser and an editor open that is usually **not** the case, so Auto usually leaves it off
  and you get the same speed as in 0.6.0.
- **On (fastest, uses more memory).** Uses it whenever the model streams from the SSD.
- **Off.** Never.

What it does: the model's experts (the parts of the model that are read from the SSD while it
answers) are kept in macOS's file cache, so many of them come from memory instead of the SSD.
Measured with **On**, M3 Pro 36 GB, 4 GiB expert cache, cold start, the app's settings:

| Model | Off (normal reads) | On |
|---|---:|---:|
| Groot-19B-A3B | 13.4 tok/s | **24 tok/s** |
| Qwen3.6-35B-A3B | 10.2 tok/s | **16.5–17 tok/s** |

The answers are exactly the same (same output, checked in every run), and there was no swap in these
sessions.

**The cost, honestly.** While the file cache holds memory, macOS may start compressing other apps'
memory sooner on a busy Mac. Slipstream watches for this: when macOS reports memory pressure, swaps a
lot, or compresses a lot of memory quickly (or keeps compressing more), the engine stops using the
file cache and hands the memory back within about a second, then runs at the normal speed. After 30 s
of calm it uses the cache again. In a test where another program grabbed more and more memory, the
hand-back worked every time — but the swap at the moment macOS warned was not clearly lower than
with normal reads. That is why **Auto** is careful and **On** is your choice.

- With the expert file on an **external disk**, On keeps the file cache even under pressure (like the
  old switch did), because those disks are very slow without it.
- If the expert cache already holds the whole expert file, On does nothing (nothing to gain).
- A paired Mac ("Your Macs") that starts the model on this Mac always gets this Mac's own setting, never more.
- **Upgrading:** there is no saved value for the new setting yet, so everybody starts on **Auto**. The old
  Advanced checkbox "buffered reads" is gone; a stale `pgrn_buffered: true` in an old start configuration
  (`~/Library/Application Support/Slipstream/last_server.json`, reused by a paired Mac's Start) is ignored.

## Correction: Groot-19B-A3B speed

Groot-19B-A3B with a 4 GiB expert cache answers at about **14 tok/s** from a cold start, not the
17.6 tok/s we first published with 0.5.3. The first measurement ran right after the expert file had
been written, so it was still in macOS's file cache (exactly the effect the new setting uses on
purpose). With 8 GiB it is ~28 tok/s. README, website, app note and the 0.5.3 notes were corrected
already; with **On** it is now ~24 tok/s at 4 GiB.

## For scripts: `PGRN_BUFFERED` changed meaning

Only relevant if you start the engine yourself with this environment variable.

| Value | Before (0.6.0 and older) | Now (0.6.1) |
|---|---|---|
| unset | normal reads (`F_NOCACHE`) | normal reads (`F_NOCACHE`) |
| `0`, `""`, `off`, `false`, `no` | file cache on (any set value counted) | **normal reads** |
| `1` / `on` / anything else | file cache for the whole run | file cache **with the hand-back under memory pressure** |
| `auto` | — | like `1`, but only if memory pressure is normal at start and the memory readings work |
| `PGRN_BUFFERED_FALLBACK=0` | — | file cache for the whole run (the old `1`) |

- Scripts that exported `PGRN_BUFFERED=1` for a slow external drive should add `PGRN_BUFFERED_FALLBACK=0`
  to keep the old behaviour (the app does this itself for "On" + external disk, detected with `diskutil`;
  unknown devices keep the hand-back).
- An exported `PGRN_BUFFERED` overrides the app setting for starts from the window; the app writes a line to
  the engine log and shows a note under the setting.
- The model-file check at load and the dual-SSD mirror speed probe never use the file cache now, in any mode
  (before, with `PGRN_BUFFERED` set, the check left the whole model file cached).
- New `/metrics` values: `llamacpp:pgrn_buffered_active` and `llamacpp:pgrn_buffered_yields`.

## Everything else

"Your Macs" (experimental, from 0.6.0) is unchanged and still untested between two real Macs; see
[`RELEASE_0.6.0.md`](RELEASE_0.6.0.md) and [`USE_YOUR_OTHER_MAC.md`](USE_YOUR_OTHER_MAC.md).

Raw data: `bench/RESULTS.md` — "CORRECTION: Groot-19B-A3B 4 GiB speed…", "Page cache for the PGRN…",
"Page cache auto mode + pressure fallback…", "page cache review fixes" and "0.6.1 release gate".

## Validation

What we checked on the files you download, and what we did **not** check.

- **Engine: changed since 0.6.0, rebuilt fresh.** The programs that run the model (llama-server and pgrn-convert)
  were rebuilt from the final source (built 23:31, newer than every source file), a fresh `apply.sh` reproduces the
  engine source exactly, both programs use only macOS system libraries, and 14/14 engine tests pass.
- **Same answers as before, with the normal setting and with the file cache.** On the final engine, with the app's
  settings, a 4 GiB cache and the model file pushed out of memory before every run (Qwen3.6-35B-A3B):
  - a 39,517-token coding-agent prompt, then a new conversation with the same setup, then a restart with the saved
    context: every answer identical to the earlier releases (all checksums match); the new conversation starts in
    1.4–1.8 s and the first request after a restart in 2.4 s;
  - the same with the file cache switched on (`PGRN_BUFFERED=1`): identical answers;
  - forcing a specific tool (`read_file`) works, the other tool modes behave as in 0.5.2.
  - The first long prompt took 142–154 s cold in these runs. A side-by-side check of the 0.6.0 and 0.6.1 engines
    (cold, alternating, 2 runs each) gave 134 vs 136 s on average with overlapping ranges, so 0.6.1 is not slower
    there; the spread comes from the Mac's background load.
- **The default setting does what we say.** On this Mac (36 GB, browser and editor open, ~18 GiB free) Auto would
  not turn the file cache on for Qwen3.6 (it needs ~32 GiB free), so the checks above ran with it off — what most
  people get by default.
- **Tests:** 340/340 Rust workspace tests, 122/122 app (Tauri) tests (+1 skipped by design), 44/44 Python
  tests, 9/9 UI contracts, 14/14 engine (peregrine) tests, headless asset check PASS.
- **DMG:** checksum valid. The mounted app passes `codesign --verify --deep --strict` (ad-hoc signature, not
  notarized) and reports 0.6.1. It contains 479 resource files (the same list as 0.6.0), all 16 runtime components, no
  Python bytecode cache and no Ollama files. All five programs inside are arm64 (Apple Silicon), llama-server only
  uses macOS system libraries, and the Local Network explanation and Bonjour service are in the Info.plist (English
  and German).
- **The app's built-in page has the new setting:** the script embedded in the shipped app is identical to
  `app/dist/app.js`, and the page has the 3-way choice "Use free memory to speed up the model" — Auto (recommended,
  preselected) / On (fastest, uses more memory) / Off — in English and German.
- **The engine inside the DMG gives the same answers.** We started the llama-server from the mounted DMG with the
  app's settings at a 4 GiB cache, cold every time (model file pushed out of memory first), short reference prompt:

  | Model | Setting | Model start | Writing speed | Output |
  |---|---|---:|---:|---|
  | Qwen3.6-35B-A3B | normal (as Auto on this Mac) | 15.8 s | 10.6 tok/s | `38b5b06864f1` (reference) |
  | Qwen3.6-35B-A3B | file cache on (`PGRN_BUFFERED=1`) | 15.3 s | 15.9 tok/s | `38b5b06864f1` |
  | Groot-19B-A3B | normal (as Auto on this Mac) | 8.6 s | 14.2 tok/s | `3a83d0323170` (reference) |
  | Groot-19B-A3B | file cache on (`PGRN_BUFFERED=1`) | 8.4 s | 24.7 tok/s | `3a83d0323170` |

  0 MB swap in all four. (Model start = server start until the model is loaded. Single runs, not a benchmark.)
- **"Your Macs" still works with the shipped programs (on one Mac).** `slipstream-node` 0.6.1 from the node archive
  and the llama-server from the DMG (Groot-19B-A3B, 4 GiB), two identities on this Mac over loopback, no network
  announcement: pairing with the 6-digit code worked (37 ms), a wrong code was refused; one chat answer through the
  connection was identical to the answer straight from the model (same text, 78 tokens); no key or a wrong key → 401,
  with the key → 200; saving the model's prompt files through the connection → 403; removing the paired Mac cut the
  connection at once and the other side removed the pairing too. 0 MB swap, no process or port left over.
- **App:** opens from the DMG and quits cleanly in 0.2 s; ports 8080/8081 stay free and no server process is left
  running. We did not turn on sharing in the app.
- **Zip:** unpacks to an app that is byte-identical to the one in the DMG, and its signature checks out.
- **Not checked:** "Your Macs" between two real Macs (still experimental, see 0.6.0); the memory hand-back of the
  file cache was tested before this release (bench/RESULTS.md), not again on the shipped files — we do not squeeze
  memory on purpose in release checks.

## Release artifacts

| Artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `Slipstream_0.6.1_aarch64.dmg` | 72,375,822 | `4fd33bda3994fc763e485c36212139642fcdebe301fbc867238556ed4a644bb5` |
| `Slipstream_0.6.1_aarch64.zip` | 70,821,898 | `99b09c0efaec5e2a4c28750d2d02f7f4842cd2b3e53393899c58ab93fbcc5d70` |
| `slipstream-node_0.6.1_macos_aarch64.tar.gz` | 7,220,488 | `a22cf9b9c85f6e8c754626c9dc1170d83d27e0c007cc2227a96d6007bf1e7cc0` |

The node archive reports 0.6.1 and is laid out exactly like 0.6.0 (arm64 binary, launchd/systemd/Docker templates,
deploy README, community mesh guide, `USE_YOUR_OTHER_MAC.md`). The Docker image has not been rebuilt.

The app is ad-hoc signed and **not notarized**. The first time you open it, right-click the app
and choose Open, or run `xattr -dr com.apple.quarantine Slipstream.app`.

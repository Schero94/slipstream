# Slipstream 0.6.3 — coding agents keep their context when memory is tight

**What you notice first:** in a coding agent like OpenCode or Kilo Code, the next turn starts in about a second more
often — also right after the editor sent a short side request, and when you come back to a project you were just
working on. Same answers, no extra memory.

## Why the next turn sometimes took a minute and a half

A coding agent sends a long prompt every turn: its instructions, the tool list and the files it has read — often
30,000 tokens or more. Reading that from scratch takes about 1.5 minutes on a 36 GB M3 Pro. Slipstream therefore keeps
the agent's prompt in a small **prompt memory** (1 GB on Macs under 20 GB, 1.5 GB on 20–32 GB Macs, 2 GB above), so
the next turn only reads the few new words.

When that prompt memory was full, the engine threw out the **oldest** saved prompt to make room. That was often the
agent's big prompt — pushed out by something tiny:

- **Side requests.** Editors send short extra requests between turns, for example to give the chat a title. Saving
  that tiny request could throw out the agent's whole context, and the next turn read everything again.
- **Two projects.** When you switch from project A to project B and back, saving B's prompt could throw out A's — even
  though A was the one you were about to use.

## What changed

The engine now keeps what is expensive to read again:

- It throws out **short, cheap entries first**, and rather skips saving a tiny entry than throw out a big one.
- It **never throws out the prompt the next request is about to use**.
- Old entries still lose their protection over time, so one stale conversation cannot block the memory forever.

Measured on an M3 Pro with 36 GB, Groot-19B-A3B, 4 GiB expert cache, the app's settings, the model pushed out of
memory before every run:

| Situation | 0.6.2 | 0.6.3 |
|---|---:|---:|
| 1 GB prompt memory, 32k context, 28,000-token agent prompt: next turn after a title request | 87.4 s | **1.4 s** |
| 1.5 GB prompt memory (20–32 GB Macs), two ~28,000-token projects alternating with title requests: coming back to project A | ~87 s | **~1.2 s** |
| same, all later turns together: tokens read again / time spent reading | 140,740 / 430 s | **55,448 / 172 s** (−61 %) |

Identical answers in every run (same output checksums), 0 MB swap, no extra memory: only the choice of *which* saved
prompts are kept changed, and a kept prompt is restored exactly as it was saved.

**Limits, honestly:**

- With 1.5 GB only one ~28,000-token project fits next to the other. Coming back to the project you just left is fast;
  switching **to** the other one still reads it again (~84 s).
- A prompt larger than the whole prompt memory cannot be kept (for example 40,000 tokens with 1 GB). That is why the
  app has given 20–32 GB Macs 1.5 GB since 0.6.2.
- With 2 GB (Macs with 36 GB or more) the measured agent runs were already fast and stay exactly the same.
- Roughly where it helps on Groot-19B-A3B: agent prompts up to ~32,000 tokens with 1 GB, ~52,000–60,000 with 1.5 GB,
  ~80,000–90,000 with 2 GB — when the agent's prompt fits but prompt + side request did not.

For scripts that start the engine themselves: `SLIPSTREAM_CACHE_COST=0` switches back to the old "oldest first" rule.

Raw data: `bench/RESULTS.md` — "E8 — recompute-cost-aware prompt-cache eviction", "E8 follow-up" and
"0.6.3 release gate".

## Unchanged

The app, its settings and the editor setup are the same as in 0.6.2; speed of answers, model start and models are
unchanged. "Your Macs" (experimental) is unchanged and still untested between two real Macs; see
[`RELEASE_0.6.0.md`](RELEASE_0.6.0.md).

## Validation

What we checked on the files you download, and what we did **not** check.

- **Engine: changed since 0.6.2, rebuilt fresh.** The programs that run the model (llama-server and pgrn-convert) were
  rebuilt from the final source (built 05:28, newer than every source file), a fresh `apply.sh` reproduces the engine
  source exactly (`engine_sync.sh --verify`), both programs use only macOS system libraries, and 16/16 engine tests
  pass — including the new prompt-memory test.
- **Same answers as before, and the fix works on the final engine.** With the app's settings, a 4 GiB expert cache
  and the model file pushed out of memory before every run:
  - Qwen3.6-35B-A3B, a 39,517-token coding-agent prompt, then a new conversation with the same setup, then a restart
    with the saved context: every answer identical to the earlier releases (all checksums match); the first long prompt
    took 130–132 s, the new conversation started in 1.5–1.8 s and the first request after a restart in 2.1 s;
  - forcing a specific tool (`read_file`) works, the other tool modes behave as in 0.6.1;
  - Groot-19B-A3B with 1 GB prompt memory and a 32k context: the turn after a title request started in **1.44 s**
    (28 new tokens read instead of 28,430), same answer as in development;
  - Groot-19B-A3B with 1.5 GB, two projects alternating with title requests: coming back to project A took
    1.11–1.35 s, all later turns together read 55,448 tokens again (172 s) — exactly the development numbers, same
    answers turn by turn.
  - 0 MB swap growth in every run.
- **The engine inside the DMG gives the same answers.** llama-server from the mounted DMG, the app's settings, 4 GiB
  cache, model files pushed out of memory before each run, short reference prompt, normal reads (what Auto picks on
  this Mac):

  | Model | Model start | Writing speed | Output | Swap |
  |---|---:|---:|---|---:|
  | Qwen3.6-35B-A3B | 15.4 s | 10.8 tok/s | `38b5b06864f1` (reference) | 0 MB |
  | Groot-19B-A3B | 8.5 s | 14.7 tok/s | `3a83d0323170` (reference) | 0 MB |

  (Single runs, not a benchmark.)
- **"Your Macs" still works with the shipped programs (on one Mac).** `slipstream-node` 0.6.3 from the node archive and
  the llama-server from the DMG (Groot-19B-A3B, 4 GiB), two identities on this Mac over loopback, no network
  announcement: pairing with the 6-digit code worked (35 ms), a wrong code was refused; one chat answer through the
  connection was identical to the answer straight from the model (78 tokens); no key or a wrong key → 401, with the key
  → 200; saving the model's prompt files through the connection → 403; removing the paired Mac cut the connection at
  once and the other side removed the pairing too. 0 MB swap, no process or port left over.
- **App:** opens from the DMG and quits cleanly in 0.2 s; ports 8080/8081 stay free and no server process is left
  running. The app's built-in page is unchanged from 0.6.2 (the embedded script is identical to `app/dist/app.js`).
- **Tests:** 340/340 Rust workspace tests, 138/138 app (Tauri) tests (+1 skipped by design), 44/44 Python tests,
  10/10 UI contracts, 16/16 engine tests, headless asset check PASS.
- **DMG:** checksum valid. The mounted app passes `codesign --verify --deep --strict` (ad-hoc signature, not
  notarized) and reports 0.6.3. It contains 479 resource files (the same list as 0.6.2), all 16 runtime components, no
  Python bytecode cache and no Ollama files. All five programs inside are arm64 (Apple Silicon), llama-server only uses
  macOS system libraries, and the Local Network explanation and Bonjour service are in the Info.plist (English and
  German). Compared with the 0.6.2 app only the app program, llama-server and Info.plist differ.
- **Zip:** unpacks to an app that is byte-identical to the one in the DMG, and its signature checks out.
- **Not checked:** a real OpenCode / Kilo Code session (the agent requests were replayed by our test scripts with the
  same shape); Macs with less than 36 GB (their prompt-memory sizes were set by hand on this Mac); the prompt-memory
  timings were measured on the final engine build, not again with the llama-server from the DMG (same file, same
  checksum); "Your Macs" between two real Macs (still experimental).

## Release artifacts

| Artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `Slipstream_0.6.3_aarch64.dmg` | 72,406,407 | `a0045dcfbd959c4c02345a5895c4fd7953d13c908b799f03a6f33c757ee303f4` |
| `Slipstream_0.6.3_aarch64.zip` | 70,849,771 | `691e34d4e7757df442d0a0d3b45209112c74b364f17482f63d5f5ed0ec3ba091` |
| `slipstream-node_0.6.3_macos_aarch64.tar.gz` | 7,217,865 | `2a8f186d6839b6931d7c23b6e0daa8f8d2667b0a7b11549ab36689a1f758d566` |

The node archive reports 0.6.3 and is laid out exactly like 0.6.2 (arm64 binary, launchd/systemd/Docker templates,
deploy README, community mesh guide, `USE_YOUR_OTHER_MAC.md`). The Docker image has not been rebuilt.

The app is ad-hoc signed and **not notarized**. The first time you open it, right-click the app
and choose Open, or run `xattr -dr com.apple.quarantine Slipstream.app`.

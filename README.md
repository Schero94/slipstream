<p align="center">
  <img src="docs/icon.png" alt="" width="128" height="128" />
</p>

# Slipstream

![Slipstream: the expert cache streaming live from SSD](docs/hero.gif)

**Run coding models that are bigger than your Mac's RAM, locally and at usable speed.**

Slipstream is a fork of [llama.cpp](https://github.com/ggml-org/llama.cpp) that streams Mixture-of-Experts (MoE) expert weights off your SSD instead of loading the whole model into memory. A 16-36 GB Apple-Silicon Mac can run 35B-480B MoE coding models and stay usable while it does it. Local inference stays on the machine; remote mesh inference is separate, explicit, and off by default.

It ships as a Mac app with the engine bundled inside. Download the `.dmg`, drag it to Applications, open it. Nothing to compile, no dependencies to install. Point your AI coding assistant (Kilo Code, Cline, Cursor, OpenCode, anything OpenAI-compatible) at `http://127.0.0.1:8080/v1` and go.

> “…it's quite terrible to have everybody have a bunch of the world's limited supply of DRAM sitting in their own computer…” ([source](https://www.xda-developers.com/sam-altman-says-its-quite-terrible-that-people-have-ram-in-their-pcs-during-a-shortage/)) — and weeks later: “I want people to have a lot of RAM.” ([source](https://www.pcgamer.com/hardware/memory/i-want-to-be-clear-i-want-people-to-have-a-lot-of-ram-says-sam-altman-weeks-after-seeming-to-say-the-opposite/)) — Sam Altman. We picked the second one, without buying any: **[⬇ Download more RAM](https://github.com/Schero94/slipstream/releases/latest)**.

**New in v0.6.3:** **coding agents keep their context better when memory is tight.** Slipstream keeps the
agent's long prompt in memory so the next turn starts almost at once. When that memory is small, the engine now keeps
what is expensive to read again: a short side request (the editor naming the chat) no longer pushes the agent's context
out (1 GB prompt memory, 32k context: next turn **1.4 s instead of 87 s**), and when you switch between two projects
the one you come back to stays ready (**~1.2 s instead of ~87 s**, 61 % less re-reading). Same answers, no extra
memory. Measured with Groot-19B-A3B on a 36 GB M3 Pro. Details in [`docs/RELEASE_0.6.3.md`](docs/RELEASE_0.6.3.md).

**v0.6.2:** **safer one-click editor setup** for Kilo Code / OpenCode. Slipstream never overwrites a
config it can't read (comments, a typo) — it shows the settings to copy instead — and saves the previous file as
`.slipstream-bak` before every change. Your key order and symlinks stay; later updates only change the limits, never
the model you picked. Older versions could replace an unreadable config completely: if you used "Set up" with a
commented `kilo.jsonc`, check that file. Also: the editor waits up to 10 minutes for the first word of a long first
prompt, knows the model's real context size, and Kilo's small side requests (titles, commit messages) stay on your
Mac. On 20–32 GB Macs the next answer after such a side request starts in ~1.4 s instead of ~88 s. Engine unchanged.
Details in [`docs/RELEASE_0.6.2.md`](docs/RELEASE_0.6.2.md).

**v0.6.1:** the model **starts ~3.5× faster** for everyone (cold start on a 36 GB M3 Pro: Qwen3.6
57 → 16 s, Groot 33 → 9 s). New setting **"Use free memory to speed up the model"**: Auto (default) is careful
and only turns on with lots of free memory, so on a busy Mac it usually stays off; **On** is the fastest
(4 GiB cache: Groot 13.4 → 24 tok/s, Qwen3.6 10.2 → 16.5–17 tok/s, same answers) and hands the memory back when
macOS runs short, but may make macOS compress other apps sooner. Groot's honest speed is ~14 tok/s at 4 GiB
(not 17.6). Scripts: `PGRN_BUFFERED` changed meaning. Details in [`docs/RELEASE_0.6.1.md`](docs/RELEASE_0.6.1.md).

**v0.6.0:** **Your Macs** (experimental) — your MacBook's editor can use the model on a bigger
Mac in the same network, paired with a 6-digit code, encrypted, nothing goes to the internet. Tested
on one Mac with two instances, not yet between two real Macs (network permission prompt, real Wi-Fi,
sleep/wake). Also new: a share card in the Live tab that draws a picture of your own numbers (made on
your Mac, nothing uploaded), and "Download more RAM" on the website. The engine is unchanged. Details
in [`docs/RELEASE_0.6.0.md`](docs/RELEASE_0.6.0.md) and [`docs/USE_YOUR_OTHER_MAC.md`](docs/USE_YOUR_OTHER_MAC.md).

**v0.5.3:** the app offers **Groot-19B-A3B**, a newer slimmed-down Qwen3.6 for coding
agents — about a third faster on small caches (~14 tok/s at 4 GiB, ~28 at 8 GiB) and half the disk space
(corrected 2026-11-28: the first figure, 17.6 tok/s, was measured with the file still in macOS's file cache).
Details in [`docs/RELEASE_0.5.3.md`](docs/RELEASE_0.5.3.md).

**v0.5.2:** the first long prompt is read about 5 seconds faster (39k-token agent prompt in the app: 136 s →
131 s) and Macs with a small expert cache (up to ~8 GiB) write 2–3.5 % faster, both with
bit-for-bit identical answers. Details in [`docs/RELEASE_0.5.2.md`](docs/RELEASE_0.5.2.md).

**v0.5.1:** real coding agents (OpenCode, Kilo Code) now start a new conversation in
1.6 s instead of 18 s, even after a side request such as a title; the engine runs on the newest
llama.cpp (decode +4.7 % at a 10 GiB cache); and forcing one specific tool works again. Details in
[`docs/RELEASE_0.5.1.md`](docs/RELEASE_0.5.1.md).

**v0.5.0:** coding agents never wait for the same prompt twice. A new conversation with
the same agent setup, and the first request after restarting the app, now start answering in
about 2 seconds instead of 3 minutes. The first long prompt is read about a third faster by
default (190 s → 137 s, same answers), and you can see its progress and stop it. First run takes
3 clicks. Details in [`docs/RELEASE_0.5.0.md`](docs/RELEASE_0.5.0.md).

**v0.4.1:** coding agents get follow-up answers in under a second. A ~40k-token agent
context now survives interleaved requests, so the next turn starts in 0.8 s instead of almost
four minutes. The first answer to a long prompt is 22% faster by default and about 35% faster
with the new opt-in "Fast prompt reading", lookahead prefetch works for every MoE model, and
LFM2.5 and JetBrains Mellum2.1 run. Details in [`docs/RELEASE_0.4.1.md`](docs/RELEASE_0.4.1.md).

**v0.4.0** made the streamed 35B a third faster without changing a single output token
(lookahead prefetch), added an opt-in Turbo mode, and moved the engine to current upstream
llama.cpp ([`docs/RELEASE_0.4.0.md`](docs/RELEASE_0.4.0.md)).

In v0.3.4 the app shell became properly clickable and announced: labelled path fields,
tablist semantics and spoken toasts.

Since v0.3.3, the macOS app carries a complete ad-hoc bundle seal. This adds
verifiable resource integrity while keeping the honest boundary: it is not an
Apple Developer ID signature and is not notarized.

Since v0.3.2, llama.cpp/PGRN bounds its prompt cache to 512 MiB and,
when Tools are enabled, warms Slipstream's fixed tool schema after startup. On
the qualified external-SSD Qwen run, first visible tool TTFT fell from 23.36 s
to 4.73 s with no swap growth. The UI shows the warm-up state and never applies
the optimization to oMLX, where the same cache reuse was not measured.

Since v0.3.1, both bundled native engines share one verified OpenAI streaming
contract. llama.cpp/PGRN and oMLX/PGRN pass deterministic plain, strict-JSON and
forced-tool requests; runtime preflight identifies every bundled component,
and storage admission protects the internal SSD and RAM reserve.

Since v0.3.0, the same sealed node also runs headlessly on Linux and macOS,
or as a direct authenticated QUIC peer. Community donation and remote Chat are
separate opt-ins. Traffic is encrypted, but the selected worker sees plaintext
during inference; sensitive and secret work stays local by default.

<p align="center">
  <img src="docs/screenshots/connect-editor.png" alt="Slipstream app: the model is running and Kilo Code or OpenCode connect with one click" width="820" /><br/>
  <img src="docs/screenshots/prompt-progress.png" alt="Slipstream app: progress bar while a 39,517-token agent prompt is read" width="820" /><br/>
  <sub>The app: one click connects Kilo Code or OpenCode; long agent prompts show live progress. (UI with demo data.)</sub>
</p>

> Not affiliated with Ollama. Slipstream is a llama.cpp/Metal fork with its own SSD expert-streaming layer (PGRN) and a self-contained control app.

---

## Why this exists

A MoE model is enormous on disk but only fires a few experts per token. In a 118B model with 8B active parameters, the overwhelming majority of the weights are idle at any given moment. So Slipstream keeps the always-needed weights resident and streams the routed experts off the SSD as they come up, into a bounded cache sized against your RAM (a per-layer CLOCK-LRU-K arena).

If a requested cache size would starve the system, admission refuses it outright. That check exists because I mmapped a 73 GB file on 36 GB of RAM early on and kernel-panicked the machine. The OS does not save you here.

Models that won't fit in your RAM become runnable. That's the entire pitch.

---

## Get started

1. Download the latest `Slipstream_x.y.z_aarch64.dmg` from [Releases](https://github.com/Schero94/slipstream/releases/latest).
2. Drag `Slipstream.app` into Applications. The first launch needs right-click → Open, once, because the app isn't notarized yet.
3. Open it. Slipstream detects your Mac and proposes settings for it: cache size, context and I/O threads derived from your RAM and core count. Click "Apply best".
4. Pick a model from the dropdown and download it (with progress), then generate its PGRN sidecar. See *Compatible models* below.
5. Click Start. Once the pill turns green you're serving an OpenAI-compatible API on `127.0.0.1:8080`.
6. In your coding assistant, add an OpenAI Compatible provider. For Kilo and OpenCode there's a one-click patch instead; restart VS Code afterwards.
   The one-click setup keeps your other editor settings, waits up to 10 minutes for the first
   answer (a long agent prompt can take 2–5 minutes on a smaller Mac), tells the editor the
   model's real context size, and sends the editor's small side requests (session titles,
   commit messages) to the same local model. A title between two turns no longer costs the
   next answer: it still starts in about 1.4 s (Groot, M3 Pro). On Macs with 20–32 GB the app
   now keeps 1.5 GB (was 1 GB) for this; with the old 1 GB the next answer read the whole prompt
   again (~88 s, measured with those Macs' settings on the M3 Pro).
   Your editor file is safe: before each change the app saves the previous version next to it
   (`kilo.jsonc.slipstream-bak`), a file with comments or other non-plain JSON is never rewritten
   (the app shows the settings to paste instead), and later updates (a new context size, another
   Mac, indexing) only adjust the limits and the address, never the model you picked.

Everything runs on-device. While you work, the app shows live SSD throughput, cache hit-rate, tokens/sec, token usage and RAM headroom. Two engine features have switches in the settings panel: Compact, which is on by default and is the fastest setting I've measured, and Predictive Prefetch, which is off by default and experimental. The UI is available in English and German.

### Codebase indexing (optional)

Streamed models are slow at prefill, so the less your assistant sends per request, the better it feels. The app can run the retrieval half of that for you, on-device: it starts a local embedding server, and it can download and start Qdrant as the vector store. Neither ships inside the `.dmg`. The app fetches the Qdrant release binary when you ask it to, and you pick an embedding model the same way you pick a chat model. Once both are up, point your assistant's codebase indexing at them and it will send small, relevant prompts instead of half the repository.

### Use your other Mac (v0.6, experimental)

Your MacBook's editor can use the model running on a bigger Mac in the same network (a Mac Studio
or Mac mini). The editor keeps `http://127.0.0.1:8080/v1`; the answers come from the other Mac.
Big Mac: **Your Macs → Share this Mac** shows a 6-digit code. MacBook: **Your Macs → Find my Macs**,
type the code. After that it reconnects by itself every day.

Only Macs you paired with the code can connect, and the traffic between them is encrypted. The big
Mac processes your prompts, so whoever administers it could see them; nothing goes to the internet.

> **Experimental.** Tested on one Mac with two instances. Not yet tested between two real Macs
> (network permission prompt, real Wi-Fi, sleep/wake). Please tell us how it works for you in
> [GitHub issues](https://github.com/Schero94/slipstream/issues).

Tested with the real model and two instances on one Mac: identical answers and tool calls, live
progress for a 39k-token agent prompt, the stop button reaches the big Mac within 0.1 s, a frozen big
Mac is reported to the editor after ~9 s, and no measurable speed cost (first word +10 ms on average,
13.7 tok/s both ways; raw data in [`bench/RESULTS.md`](bench/RESULTS.md)). How to use it, the privacy boundary and the full list of what is untested:
[`docs/USE_YOUR_OTHER_MAC.md`](docs/USE_YOUR_OTHER_MAC.md).

<p align="center">
  <img src="docs/screenshots/your-macs-experimental.png" alt="Slipstream app: the Your Macs tab with the Experimental badge, using the model of a Mac Studio" width="820" /><br/>
  <sub>The "Your Macs" tab on a MacBook that uses a Mac Studio's model. (UI with demo data.)</sub>
</p>

---

## Measured results

Numbers from a 36 GB Apple-Silicon Mac, raw logs in [`bench/RESULTS.md`](bench/RESULTS.md). The experiments that failed are recorded in the same place as the ones that worked. Full write-up: [`BENCHMARKS.md`](BENCHMARKS.md).

### Qwen3.6-35B-A3B (Q4), streamed from the internal NVMe

| Cache | Decode | Cache hit-rate |
|------:|-------:|---------------:|
| 2 GiB | ~5.5 tok/s | ~21% |
| 10 GiB | ~13 tok/s | ~78% |
| 14 GiB | ~19 tok/s | ~86% |

Prefill of a large (~30k-token) coding-agent prompt goes from 75 to 208 tok/s, a 2.7x gain, with `ubatch 2048` and parallel I/O threads.

#### Agent prompts (v0.5.0)

How long until the first word appears, with a 39.5k-token coding-agent prompt (instructions,
tools and source files), 4 GiB expert cache:

| Situation | v0.4.1 | v0.5.0 |
|---|---:|---:|
| First prompt ever (cold) | 183–190 s | **137 s** (131 s in v0.5.2) |
| New conversation, same agent setup | 187 s | **2.1 s** |
| First request after restarting the app or server | 187 s | **2.2 s** |
| Next turn in the same conversation | 0.8 s | 0.8 s |

Every reused answer is identical to a freshly computed one. The cold first prompt is now close
to what this Mac can compute (about 40 % of it is attention, which cannot be skipped without
changing answers; SSD loading is only ~6 s), so v0.5.0 makes sure it is read only once.

#### Agent prompts (v0.4.1)

Same setup, a 39,515-token coding-agent prompt:

| | v0.4.0 | v0.4.1 |
|---|---:|---:|
| Follow-up turn after an interleaved request | 229 s | **0.8 s** |
| First answer, 4 GiB cache | 235 s | **183 s** |
| First answer with Fast prompt reading (opt-in), 4 GiB | 235 s | **~154 s** |

The follow-up comes from the prompt cache (byte-identical to a fresh prefill). Fast prompt
reading runs every layer over the whole prompt before the next one, so each expert is read
from the SSD once per prompt instead of once per batch; output is bit-identical.

#### Lookahead prefetch and Turbo (v0.4.0)

Measured in the app's own setup (llama-server, greedy, GGUF and PGRN on the internal NVMe):

| Cache | Before | Lookahead (lossless, default) | + Turbo (opt-in) |
|------:|-------:|------------------------------:|-----------------:|
| 4 GiB | 7.8 tok/s | 10.3 tok/s (+32%) | 14.5 tok/s (+86%) |
| 10 GiB | 13.1 tok/s | 17.5 tok/s (+33%)\* | 19.6 tok/s (+49%)\* |

\* measured on the previous llama.cpp base; v0.4.0's base adds another 3–7%.

Lookahead runs the next layer's router on the current layer's hidden state, so the experts it
will ask for are already being read from the SSD while the current layer computes. It predicts
83% of them and changes no output: greedy text is byte-identical with it on or off. With it on,
the app turns MTP speculation off for streamed models, because a multi-token verify step needs
the union of several tokens' experts, which costs more than it saves here.

Turbo nudges the router, while generating, towards experts that are already in RAM or being
prefetched. It is lossy and off by default. In our test the next token matched the unmodified
model 93% of the time and perplexity stayed within noise; the prompt is always read exactly.
Method, raw numbers and the experiments that lost are in [`bench/RESULTS.md`](bench/RESULTS.md).

### Laguna S 2.1 (118B-A8B, Q4), a model that does not fit in 36 GB

| Configuration | Decode | vs. baseline |
|---|---:|---:|
| PGRN on external USB SSD, no draft | 0.72 tok/s | 1.0x |
| PGRN on internal NVMe (storage split) | 1.95 tok/s | 2.7x |
| + DFlash speculative draft | 2.36 tok/s | 3.3x |
| + larger cache | 2.83 tok/s | 3.9x |

The streamed file (PGRN) belongs on your fastest disk. The GGUF gets read once at load and can live anywhere. That storage split was the biggest single lever in the whole project, worth 2.7x on its own, and it involved no code at all.

---

## Compatible models

Slipstream streams experts, so it needs a MoE architecture (a model that only uses a few "experts" per word) that mainline llama.cpp can read, with Q4_K, Q5_K, Q6_K, Q4_0, Q4_1, Q5_0, Q5_1 or Q8_0 expert tensors. Dense models have no experts to stream. IQ, Q2, Q3 and MXFP4 expert quants don't work yet.

Interactive tier, small active parameter counts, the daily drivers:

| Model | Total / Active | Note |
|---|---|---|
| Qwen3.6-35B-A3B | 35B / 3B | recommended, MTP speed |
| Qwen3-30B-A3B | 30B / 3B | no MTP, lighter |
| DeepSeek-V2-Lite | 16B / 2.4B | smallest, lowest RAM |
| GLM-4.5-Air | 106B / 12B | strong quality |
| Laguna S 2.1 | 118B / 8B | DFlash speculative decoding |
| LFM2.5-24B-A2B | 24B / 2B | verified v0.4.1, lookahead +20 % at 8 GiB |
| JetBrains Mellum2.1-12B-A2.5B | 12B / 2.5B | verified v0.4.1, small code model, ~23 tok/s at 8 GiB |
| Groot-19B-A3B-261023 | 19B / 3B | verified v0.5.2. A slimmed-down Qwen3.6 tuned for coding agents and tool use. Needs only ~22 GB of disk (model + sidecar), about half of Qwen3.6-35B. Answers at ~14 tok/s with a 4 GiB cache and ~28 tok/s with 8 GiB. Leave MTP off for this one |

XL streaming tier, verified against mainline llama.cpp. These are 240-466 GB at Q4 and need a big fast SSD:

| Model | Total / Active | Note |
|---|---|---|
| Qwen3-Coder-480B | 480B / 35B | coding-focused |
| Llama 4 Maverick | 400B / 17B | fastest decode of the giants |
| DeepSeek V3 | 671B / 37B | general |
| DeepSeek R1 | 671B / 37B | reasoning; thinking tokens slow agent use |
| GLM-5.2 | 744B / 40B | top-tier, and large enough to need a big SSD or a lower quant |

Waiting on mainline llama.cpp support: MiniMax M3 (23B active) and DeepSeek V4-Flash (13B active).

The app's dropdown is seeded with these, but you can point it at any compatible GGUF. Model weights aren't included; you download those from Hugging Face. Slipstream is the engine and the tooling around it.

---

## How it works

A converter pulls the stacked expert tensors out of the GGUF into a streamable binary that sits next to it, the PGRN sidecar. Reads go through `pread` with `F_NOCACHE`, which keeps the OS page cache from ballooning and fighting the RAM budget.

When the Mac has memory to spare, the app can let macOS keep the expert file in its file cache instead (setting "Use free memory to speed up the model"). On an M3 Pro with 36 GB and a 4 GiB expert cache that made answers come out 65–77 % faster (Groot 13.6 → 24.1 tok/s, Qwen3.6 10.3 → 17.0), with the same answers and no swap. The cost: while the file cache holds memory, macOS may compress other apps sooner on a busy Mac. When memory gets short — macOS reports pressure, swaps a lot, or compresses fast or keeps compressing more — the engine stops using the file cache and hands it back within about a second, and uses it again after 30 s of calm. "Auto" (the default, recommended) only turns it on when the whole expert file fits in free memory with 4 GiB to spare; "On" (fastest, uses more memory) uses it whenever the model streams. With the expert file on an external disk, "On" keeps the file cache even under pressure, like the old switch did, because those disks are slow without it.

The converter is native (`llama-pgrn-convert`) and ships inside the app, so converting a model is a button rather than a Python setup. It reports progress as JSONL and takes about 2¼ minutes for a 22.8 GB source on this Mac. Because that is long enough for a laptop lid or a Ctrl-C to interfere, it is resumable: a cancelled run keeps its `.partial` next to a journal recording the directory entry of every chunk it finished, and `--resume` re-reads that prefix against the journalled CRCs before continuing. The payload is `fsync`ed *before* its records are journalled, so the journal can only ever lag the data — which is what makes the boundary trustworthy. Two runs of the 22.8 GB model, each interrupted twice and resumed, came out byte-identical to an uninterrupted one.

The cache is partitioned by layer, one bounded CLOCK-LRU-K tier each. Cross-layer eviction is impossible by construction, so streaming behaviour stays predictable. Above that sits the memory-health gate, which rejects any cache size that would push the Mac into swap. "The Mac stays usable" is a hard invariant here, not an aspiration.

Compact slots let single-token MoE layers execute straight out of the pinned arena, with no copy between cache and compute buffer. I measured this at a 2 GiB cache, saw nothing and shelved it. Re-measured at the cache sizes the app actually recommends it's worth +13-24%, peaking around +24% at 6 GiB, and the output stays bit-exact. The app enables it by default; on the command line it's `--pgrn-compact-slots`.

Speculative decoding uses MTP on Qwen models and DFlash on Laguna, drafting several tokens per target pass.

Lookahead prefetch is on by default and lossless. While one layer computes, the next layer's router is scored early on the same data, and the experts it will most likely pick are read from the SSD in parallel. It is right about 83 % of the time and makes decode 20–33 % faster. (The older predictor-table prefetch, `PGCT1`/`PGCC1`, never beat the SSD wall and stays hidden.)

Fast prompt reading (layer-major prefill) is on by default since v0.5.0. Instead of pushing the prompt through all 40 layers in 2,048-token batches, which reloads the same experts for every batch, it runs one layer over the whole prompt, then the next. Each expert is read from the SSD once per prompt: SSD time in a 39k-token prompt drops from ~100 s to ~6 s. The output is bit-identical, the read can be stopped at any time, and it reports progress layer by layer.

Prompt reuse: llama-server keeps the model's state at the start of each user message, so a follow-up turn or a new conversation with the same agent setup only reads its new words. Before the server stops, the app saves that state to the internal SSD and loads it back after the next start.

A parity test asserts that streamed output is bit-identical to fully-resident output, NMSE = 0. Optimizations that only reorder eviction are parity-neutral by construction, which is what makes them safe to ship.

Architecture notes live in [`docs/ARCH.md`](docs/ARCH.md).

---

## Limitations

Speed scales with your SSD and your RAM. More resident cache means a higher hit-rate means faster decode. External USB SSDs are a genuine bottleneck, so keep the streamed PGRN on internal NVMe. Decode is roughly 78-92% bound on SSD fetch.

Big agentic prompts are prefill-heavy. A 30k-token first request against a streamed model takes minutes. Raise `--pgrn-io-threads` and turn on codebase indexing (see above) so your assistant sends small, relevant prompts; later turns reuse the KV cache and come back quickly.

118B on 36 GB runs at about 2.8 tok/s. That's batch work. It is not chat, and I'd rather say so here than have you find out after the download. The 35B at ~13-19 tok/s, depending on cache size, is the interactive one.

Converting an XL model is minutes of work, and the app has to be open for it. It survives interruption without losing that work (see below), but it does not run in the background after you quit.

"Use your other Mac" (v0.6) is experimental: it was tested with two instances on one Mac, not yet between two real Macs (macOS network permission prompt, real Wi-Fi, sleep/wake, Wi-Fi ↔ Ethernet). See [`docs/USE_YOUR_OTHER_MAC.md`](docs/USE_YOUR_OTHER_MAC.md).

The app isn't notarized, so the first launch needs right-click → Open, or `xattr -dr com.apple.quarantine Slipstream.app`.

The app is macOS-only. The *engine* now also builds on Linux and streams correctly there: a 32-expert reference MoE produces identical output whether its experts come from the GGUF or are streamed from a PGRN, in 487 MiB instead of 853 MiB, and the same text as both macOS/Metal arms ([`bench/m2/`](bench/m2/)). Since there is no app on Linux to compute a memory plan, `--pgrn model.pgrn` on its own is enough — the cache budget and RAM reserve are derived from the host, including from the cgroup limit inside a container. That is a correctness result, not a performance one: no tuned Linux numbers exist, and CUDA is untested. Expect it to work and don't expect it to be fast yet.

---

## Repository layout

```
engine/    new source files (PGRN streaming, prefetch, admission, arena, …), path-preserving and browsable
patches/   slipstream-seams.patch, the changes to upstream llama.cpp files
apply.sh   clones ggml-org/llama.cpp @ pinned commit, drops in engine/, applies the patch
app/       the Tauri 2 control app (dist/ frontend + src-tauri/ Rust backend)
bench/     benchmark methodology and recorded results (RESULTS.md); bench/m2/ are the Linux gates
docs/      architecture notes
```

## Building from source

Requires Xcode command-line tools, CMake, and Rust with the Tauri CLI.

```bash
# 1. Reconstruct the engine (upstream llama.cpp @ pin + the Slipstream changes)
./apply.sh                    # -> ./llama.cpp-slipstream

# 2. Build a self-contained, Metal-embedded server binary (no external deps)
cd llama.cpp-slipstream
cmake -B build-static -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF \
      -DLLAMA_OPENSSL=OFF -DLLAMA_CURL=OFF -DGGML_METAL_EMBED_LIBRARY=ON \
      -DCMAKE_OSX_ARCHITECTURES=arm64
cmake --build build-static --target llama-server llama-pgrn-convert -j
cd ..

# 3. Bundle both into the app and build the .dmg
cp llama.cpp-slipstream/build-static/bin/llama-server     app/src-tauri/resources/llama-server
cp llama.cpp-slipstream/build-static/bin/llama-pgrn-convert app/src-tauri/resources/pgrn-convert
cd app/src-tauri && cargo tauri build   # -> the self-contained .dmg
```

`otool -L build-static/bin/llama-server` should list only system frameworks. No `@rpath`, no Homebrew, no OpenSSL. That's what makes the app copy-and-run on any Apple-Silicon Mac.

## Running the engine directly

One flag is enough. Everything else is tuning:

```bash
./llama-server -m model.gguf --pgrn model.pgrn
```

The cache budget and the RAM reserve are derived from the machine: the reserve from its size and platform (on Linux, from the cgroup limit where one is set), the cache from whatever is left once the dense weights, KV and overhead fit. If a plan can't be made, the refusal names what it measured and a value that works:

```
an expert cache of 1 MiB is too small: each of the 24 layers needs one slot of
996 KiB, so use at least 24 MiB (--pgrn-cache-gb 0.03) or omit the flag
```

Those two flags were required until 2026-07-28, which the macOS app hid by computing them and a Linux user could not. If you want to set them yourself:

```bash
./llama-server -m model.gguf \
  --pgrn model.pgrn \
  --pgrn-cache-gb 10 \
  --pgrn-headroom-gb 6 \
  --pgrn-io-threads 8 \
  --pgrn-compact-slots
```

| Flag | What it does |
|---|---|
| `--pgrn FILE` | Stream experts from this PGRN sidecar. Disables mmap of the model. |
| `--pgrn-cache-gb N` | Hard upper bound in GiB on the resident expert cache. Omit it to take the largest that fits. A bound above the total expert size caches all of them. |
| `--pgrn-headroom-gb N` | RAM in GiB kept out of reach so the rest of the system stays usable. Omit it for a default derived from this machine. |
| `--pgrn-io-threads N` | Parallel cold-read threads per layer stream, 1 to 64. This is the flag that moves prefill: 8 to 16 took a 30k-token prompt from 75 to 208 tok/s. |
| `--pgrn-compact-slots` | Run single-token MoE layers straight from pinned arena slots. Worth +13-24%. |
| `--pgrn-predict FILE` | PGCT1 hot-set table for speculative next-layer prefetch. Warms the cache only, never changes output. |
| `--pgrn-coupling FILE` | PGCC1 table, conditioned on the experts the current layer fired. Takes precedence over `--pgrn-predict`. |
| `--pgrn-hot-percent N` | Share of the cache reserved for HOT experts. 0 keeps pure CLOCK-LRU-K, which measured best. |
| `--pgrn-ane-draft MANIFEST` | Fail-closed Core ML one-shot draft. Every candidate is verified against the target model. |
| `--pgrn-ane-budget-mib N` | Memory ceiling in MiB for that Core ML draft. |

There are further HOT/WARM tuning flags (`--pgrn-promote-hits`, `--pgrn-demote-idle`, `--pgrn-hot-cooldown`). The tier reservation measured between -1% and -6%, so the default of 0 is also the best setting I found. `llama-server --help` lists them all.

One default worth knowing about: `--pgrn` turns CPU weight repacking off. A streamed expert can't live in a repacked buffer — repacking rewrites a whole tensor at load, streaming writes one expert at an offset — so leaving it on would run repacked dense weights against plain experts. That's a third numeric regime, matching neither the resident baseline nor the streamed one, which is a poor thing to get by default from a project whose claim is that the two agree. It's worth +2.8% (7.35 vs 7.15 tok/s on the reference MoE), so `--repack` still wins if you ask for it by name and don't need to match the published output.

Two environment variables cover the multi-disk case:

| Variable | What it does |
|---|---|
| `PGRN_MIRROR=/path/to/copy.pgrn` | A byte-identical PGRN copy on a second SSD. Reads get striped across both, split in proportion to each disk's probed cold-read bandwidth. |
| `PGRN_MIRROR_WEIGHT=N` | Override that split, as a percentage sent to the primary disk. |
| `PGRN_BUFFERED=auto\|1` | Let the OS file cache back the expert reads (65–77 % faster decode when the memory is free). The engine switches back to `F_NOCACHE` and drops the cached pages when macOS reports pressure, swaps > 256 pages in 10 s, compresses ≥ 1 GiB in 10 s, or the compressed memory sits 3 GiB above its 5-minute low, and returns after 30 s of calm. `auto` = only if pressure is normal at start and the memory readings work. Lossless. The app's "Use free memory to speed up the model" sets it; an exported value overrides the app setting (logged, and shown under the setting). **Changed 2026-11-28:** `0`, `""`, `off` now mean off (before, any set value meant buffered), and `1` now includes the pressure fallback — `PGRN_BUFFERED_FALLBACK=0` restores the old always-buffered behaviour (the app sets it for "On" when the expert file is on an external disk). |
| `PGRN_LOOKAHEAD=N` | Lookahead prefetch, on by default with `--pgrn` (N = 0). N > 0 also prefetches N extra predicted experts per layer; `-1` turns it off. Lossless. |
| `PGRN_STEER=0.02` | Turbo: while generating, prefer experts already in RAM or being prefetched. Lossy, off by default (see Measured results). |

Striping is a capacity feature first. On an internal NVMe paired with a slow USB drive it comes out slower, because they share a bus.

## Converting a model by hand

The app does this for you. On the command line:

```bash
./llama-pgrn-convert --input model.gguf --output model.pgrn --io-threads 4

# if it was interrupted (exit code 2 means "resumable"):
./llama-pgrn-convert --input model.gguf --output model.pgrn --io-threads 4 --resume
```

Multi-part GGUFs are converted in one pass — point `--input` at the first shard. `--progress jsonl` emits one line per percent for the phases `resume`, `sha256`, `write` and `verify`; `--dry-run` reports the space and time it would need without writing. `--no-verify` skips the closing CRC sweep, and `--no-journal` opts out of resumability, in which case a cancelled run deletes its own `.partial` again.

`--io-threads` is worth setting: it drives the parallel reads in the write phase *and* the CRC sweep. On this Mac, going from 1 to 4 took a 22.8 GB conversion from 191 s to 133 s, and the sweep itself from 318 to 1188 MB/s. Output is identical either way.

---

## Research behind Slipstream

Every idea we kept comes from a paper we read and then measured on a real Mac.

| What it does in Slipstream | Paper |
|---|---|
| Stream model weights from the SSD instead of holding them all in RAM | [LLM in a flash (Apple), 2312.11514](https://arxiv.org/abs/2312.11514) |
| Lookahead: guess the next layer's experts early and start reading them (on by default, lossless) | [Fast Inference of MoE Models with Offloading, 2312.17238](https://arxiv.org/abs/2312.17238) |
| Turbo: prefer experts that are already loaded (opt-in, small measured quality change) | [Prefetch-Steered Routing, 2610.34721](https://arxiv.org/abs/2610.34721) · [Cache-Conditional Experts, 2412.00099](https://arxiv.org/abs/2412.00099) · [CECAR, 2611.20119](https://arxiv.org/abs/2611.20119) |
| Draft several tokens at once (MTP, DFlash) and hide SSD reads behind them | [Medusa, 2401.10774](https://arxiv.org/abs/2401.10774) · [EAGLE, 2401.15077](https://arxiv.org/abs/2401.15077) · [DFlash, 2602.06036](https://arxiv.org/abs/2602.06036) · [SP-MoE, 2510.10302](https://arxiv.org/abs/2510.10302) · [Hiding offloading latency, 2508.21706](https://arxiv.org/abs/2508.21706) |
| Comparable designs for MoE on small-memory machines | [eMoE, 2503.06823](https://arxiv.org/abs/2503.06823) · [FloE, 2505.05950](https://arxiv.org/abs/2505.05950) |
| Reference for fast native Metal inference on Apple chips | [BaseRT, 2607.00501](https://arxiv.org/abs/2607.00501) · [BaseRT M5, 2607.19438](https://arxiv.org/abs/2607.19438) |

Ideas we tested and dropped are recorded with their numbers in `bench/RESULTS.md`.

## Acknowledgements

Slipstream was inspired by [Colibrì](https://github.com/JustVugg/colibri) by JustVugg, the project that showed a 700B-scale MoE model streaming from disk on consumer hardware. Colibrì is pure C on CPU and CUDA; Slipstream takes the idea to Apple Silicon (Metal, unified memory) with a native app and its own PGRN engine. The disk-benchmarking methodology, the route-trace and expert-coupling analysis, and the RAM admission idea all came from reading it. Thank you. 🐦

---

## License & attribution

The Slipstream additions, meaning the PGRN expert-streaming layer (`engine/`), the seams patch and the control app (`app/`), are released under the MIT License. See [`LICENSE`](LICENSE).

Slipstream is built on llama.cpp (MIT, © the ggml authors). The upstream sources are not vendored here: `apply.sh` fetches them from the pinned commit and retains their original license. Model weights belong to their respective creators and are not distributed here.

---

*Performance figures are hypotheses until they're recorded in `bench/RESULTS.md`.*

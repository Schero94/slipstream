# Slipstream 0.6.2 — safer one-click setup for your editor

**What you notice first:** "Set up" for Kilo Code and OpenCode now handles your editor's settings file with care.

- **It never overwrites a file it cannot read.** If your `kilo.jsonc` or `opencode.json` has `//` comments,
  a trailing comma or a typo, Slipstream leaves the file exactly as it is and shows you the settings to copy in
  yourself ("Copy settings").
- **It keeps a backup before every change.** The previous version is saved next to the file as
  `kilo.jsonc.slipstream-bak` (or `opencode.json.slipstream-bak`), readable only by you. The message after
  "Set up" says where.
- **Your file stays yours.** Other providers and settings stay, in the order you wrote them; new entries are added
  at the end. If the file is a link into a dotfiles folder, the link stays a link (and the app warns you that the
  file now holds your local API key, so you don't commit it).
- **Your chosen model stays.** When the app offers to update the settings later (the model now runs with another
  context size, you use another Mac, you set up indexing), it only changes the limits, the address and the key —
  never the model you picked in the editor.

**Honest note — please check your config if this applies to you.** Older versions (0.6.1 and before) read the file,
and if it was not plain JSON they wrote a fresh one in its place. A `kilo.jsonc` with comments then lost its
comments and every setting that was not Slipstream's, and there was no backup. If you ever used "Set up" with a
commented `kilo.jsonc`, open `~/.config/kilo/kilo.jsonc` and check that your own settings are still there.

## The editor waits long enough, knows the real limits, and keeps side requests local

- **Long first prompts no longer time out.** A coding agent's first prompt can be 30,000–40,000 tokens, and reading
  it takes about 2–2.5 minutes on a 36 GB M3 Pro and longer on smaller Macs. The editors give up after 5 minutes
  without a first word by default. The setup now allows **10 minutes until the first word**, 10 minutes between
  words, and 30 minutes for the whole answer — only where you have not set your own values.
- **Real limits.** The editor is told the context size the model really runs with (for example 40,960 tokens) and a
  matching answer limit (a fifth of it, at most 8,192 tokens), so it compacts the conversation at the right time.
  If the model later runs with another context size, the app offers to update this.
- **Kilo's small side requests stay on your Mac.** Kilo and OpenCode use a "small model" for session titles and commit
  messages. If none is set and you are signed in to Kilo, Kilo sends them to its own cloud model. The setup now sets
  your local Slipstream model for this — unless you chose a small model yourself.
- **On 20–32 GB Macs, a side request no longer costs the next answer.** Such a title request between two agent turns
  used to push the agent's saved prompt out of the app's prompt memory on these Macs, so the next answer read the
  whole prompt again: **~88 s**. The app now keeps 1.5 GB (was 1 GB) of prompt memory there, and the next answer
  starts in **~1.4 s**. Measured on the M3 Pro with those Macs' settings (Groot-19B-A3B, 4 GiB cache, 28,000-token
  prompt; `bench/RESULTS.md` "E7"); this costs about 125 MB more memory. Macs with 36 GB or more already kept 2 GB
  and were not affected (1.4 s).
- The earlier setup also wrote an `experimental.codebase_search` entry that neither editor knows; it is removed now.

## Small fix

The tooltip for "Use free memory to speed up the model" now shows the same numbers as the 0.6.1 notes: Groot about
14 → 24 tok/s, Qwen3.6 about 10.5 → 16–17 tok/s (M3 Pro, 4 GiB cache).

## Unchanged

The engine (the program that runs the model) is the same as in 0.6.1, byte for byte: same speed, same answers. "Your
Macs" (experimental) is unchanged and still untested between two real Macs; see [`RELEASE_0.6.0.md`](RELEASE_0.6.0.md).

Raw data and review: `bench/RESULTS.md` — "E7 — editor side requests …" and "Editor config review fixes".

## Validation

What we checked on the files you download, and what we did **not** check.

- **Engine: same as 0.6.1, not rebuilt.** No engine source changed since 0.6.1 (`git diff v0.6.1 -- engine patches
  apply.sh` is empty). The two engine programs (llama-server, pgrn-convert) were taken from the 0.6.1 build (built
  2026-11-28 23:31, newer than every engine source), a fresh `apply.sh` reproduces the engine source exactly
  (`engine_sync.sh --verify`), and inside the new app they are byte-identical to the ones in the 0.6.1 app. 14/14
  engine tests pass.
- **The engine inside the DMG gives the same answers.** llama-server from the mounted DMG, the app's settings, 4 GiB
  cache, model files pushed out of memory before each run, short reference prompt, normal reads (what Auto picks on
  this Mac):

  | Model | Model start | Writing speed | Output | Swap |
  |---|---:|---:|---|---:|
  | Qwen3.6-35B-A3B | 15.6 s | 11.0 tok/s | `38b5b06864f1` (reference) | 0 MB |
  | Groot-19B-A3B | 8.5 s | 14.6 tok/s | `3a83d0323170` (reference) | 0 MB |

  (Single runs, not a benchmark.)
- **The safer setup works, tested on a throw-away home folder.** The app's setup code (same source as the shipped
  app) ran against a temporary home folder with a `kilo.jsonc` that has a `//` comment and a plain `opencode.json`
  with another provider:
  - `kilo.jsonc`: refused with "kilo.jsonc has comments or isn't plain JSON — Slipstream didn't change it. Copy these
    settings instead:", the file stayed byte-identical, no backup was made, and the copy-settings text was produced.
  - `opencode.json`: merged — the other provider, `theme` and `autoupdate` kept in their order, Slipstream's entry
    added with 10-minute first-word and chunk timeouts, context 40,960 / output 8,192, and the local model as main
    and small model; the previous file was saved as `opencode.json.slipstream-bak` (both files readable only by you).
  - The real `~/.config/kilo` and `~/.config/opencode` were not touched (kilo.jsonc unchanged since July).
- **The app's built-in page has the new texts:** the script embedded in the shipped app is identical to
  `app/dist/app.js`; it contains the "isn't plain JSON" message, "Copy settings", the backup note and the symlink
  warning (English and German) and uses the limits-only update for the later offers.
- **"Your Macs" still works with the shipped programs (on one Mac).** `slipstream-node` 0.6.2 from the node archive and
  the llama-server from the DMG (Groot-19B-A3B, 4 GiB), two identities on this Mac over loopback, no network
  announcement: pairing with the 6-digit code worked (40 ms), a wrong code was refused; one chat answer through the
  connection was identical to the answer straight from the model (78 tokens); no key or a wrong key → 401, with the key
  → 200; saving the model's prompt files through the connection → 403; removing the paired Mac cut the connection at
  once and the other side removed the pairing too. 0 MB swap, no process or port left over.
- **App:** opens from the DMG and quits cleanly in 0.2 s; ports 8080/8081 stay free and no server process is left
  running.
- **Tests:** 340/340 Rust workspace tests, 138/138 app (Tauri) tests (+1 skipped by design), 44/44 Python tests,
  10/10 UI contracts, 14/14 engine tests, headless asset check PASS.
- **DMG:** checksum valid. The mounted app passes `codesign --verify --deep --strict` (ad-hoc signature, not
  notarized) and reports 0.6.2. It contains 479 resource files (the same list as 0.6.1), all 16 runtime components, no
  Python bytecode cache and no Ollama files. All five programs inside are arm64 (Apple Silicon), llama-server only uses
  macOS system libraries, and the Local Network explanation and Bonjour service are in the Info.plist (English and
  German). Compared with the 0.6.1 app only the app program and Info.plist differ.
- **Zip:** unpacks to an app that is byte-identical to the one in the DMG, and its signature checks out.
- **Not checked:** clicking "Set up" in the running app window (the setup code was tested directly, see above); real
  Kilo Code / OpenCode reading the merged file; the side-request timing was measured during development (RESULTS
  "E7"), not again on the shipped files; "Your Macs" between two real Macs (still experimental).

## Release artifacts

| Artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `Slipstream_0.6.2_aarch64.dmg` | 72,402,448 | `1f0a75bfb97fc18b0692c7b904820e15a2e3cb1fec610912d530cd1db488627c` |
| `Slipstream_0.6.2_aarch64.zip` | 70,844,031 | `1f12af879de5fef978ce4bef389229ce0bd9d6ac2fd6a79c9cb9833e00c272c1` |
| `slipstream-node_0.6.2_macos_aarch64.tar.gz` | 7,220,791 | `6d5e285e5dbf618856108d70c76afe8c8b7ef060418c36188d4ae06ba3d5beb2` |

The node archive reports 0.6.2 and is laid out exactly like 0.6.1 (arm64 binary, launchd/systemd/Docker templates,
deploy README, community mesh guide, `USE_YOUR_OTHER_MAC.md`). The Docker image has not been rebuilt.

The app is ad-hoc signed and **not notarized**. The first time you open it, right-click the app
and choose Open, or run `xattr -dr com.apple.quarantine Slipstream.app`.

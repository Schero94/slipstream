# Next release — draft notes (page cache)

Draft, not released. Collects what the next release notes must say about the page-cache setting.

## Use free memory to speed up the model

- New setting **"Use free memory to speed up the model"**: Auto (recommended, default) / On (fastest, uses
  more memory) / Off. It lets macOS keep the model's expert file in its file cache. Measured on an M3 Pro
  with 36 GB and a 4 GiB expert cache: Groot 13.6 → 24.1 tok/s, Qwen3.6 10.3 → 17.0 tok/s, same answers,
  no swap (bench/RESULTS.md 2026-11-28).
- The cost, honestly: while the file cache holds memory, macOS may compress other apps sooner on a busy
  Mac. Slipstream hands the memory back within about a second when memory gets short and uses it again after
  30 s of calm.
- **Auto** only turns it on at Start when the whole expert file fits in free memory plus 4 GiB.
  **On** uses it whenever the model streams — except when the expert cache already holds the whole file
  (nothing to gain). With the expert file on an external disk, On keeps the file cache even under pressure.
- **Upgrading:** there is no saved value for the new setting, so everybody starts on **Auto**. The old
  Advanced checkbox "buffered reads" is gone; a stale `pgrn_buffered: true` in an old start configuration
  (`~/Library/Application Support/Slipstream/last_server.json`, reused by a paired Mac's Start) is ignored.
- A paired Mac starting the model on this Mac always gets this Mac's own setting, never more.

## Engine switch semantics changed (`PGRN_BUFFERED`)

| Value | Before | Now |
|---|---|---|
| unset | F_NOCACHE | F_NOCACHE |
| `0`, `""`, `off`, `false`, `no` | buffered (any set value counted) | **F_NOCACHE** |
| `1` / `on` / anything else | buffered for the whole run | buffered **with the pressure fallback** |
| `auto` | — | like `1`, but only if pressure is normal at start and memory readings work |
| `PGRN_BUFFERED_FALLBACK=0` | — | buffered for the whole run (the old `1`) |

- Scripts that exported `PGRN_BUFFERED=1` for a DRAM-less external drive should add
  `PGRN_BUFFERED_FALLBACK=0` to keep the old behaviour (the app does this itself for "On" + external disk,
  detected with `diskutil`'s Internal flag; unknown devices keep the fallback).
- An exported `PGRN_BUFFERED` overrides the app setting for starts from the window; the app writes a line to
  the engine log and shows a note under the setting.
- The GGUF identity check at load and the dual-SSD mirror speed probe never use the file cache now, in any
  mode (before, with `PGRN_BUFFERED` set, the identity check left the whole GGUF cached).

# Next release — draft notes (plain language)

## Side requests no longer wipe your agent's memory on smaller Macs

Coding agents like OpenCode and Kilo Code send short extra requests between turns, for example to
name the chat. Slipstream keeps the agent's long context in memory so the next turn starts almost at
once. With a small memory budget for this (1 GB, the old setting for Macs under 32 GB, or a large
context you picked by hand), saving that tiny title request used to push the agent's context out, and
the next turn had to read everything again.

Now the engine keeps what is expensive to rebuild: it throws out cheap, short entries first and skips
saving a tiny one rather than evicting a big one. Old entries still give way over time, so one stale
conversation cannot block the memory forever.

| Groot-19B-A3B, M3 Pro 36 GB, 1 GB prompt memory, 28k-token agent context | before | after |
|---|---|---|
| next agent turn after a title request starts in | 87.4 s | 1.4 s |

Same answers as before (identical output), no extra memory. Engine switch to turn it off:
`SLIPSTREAM_CACHE_COST=0`. Details: bench/RESULTS.md, E8.

- **Switching between two projects keeps both warm where possible.** When the server saves the
  conversation you leave, it no longer throws away the one you are switching to. Measured with two
  alternating 28k-token agent projects and title requests (1.5 GB prompt memory): returning to a
  project starts in about 1.2 s instead of ~87 s, 61 % less re-reading, same answers.

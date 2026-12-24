# libmu50 snapshot (mu50 engine)

Verbatim snapshot of the libmu50 standalone MU50 SWP00 core from
`~/workspace/libmu50/`, copied here so the kernel tree is self-contained
for the local `feature/mu50-engine-scaffold` branch. The copied files
are NOT modified.

2026-11-15–17 HEAD overhaul: the vendored core is BASED on MAME HEAD's
SWP00 (synthesis overhaul b75872c 2025-11-14, plus the 84fde62
delay-attack / interpolation-step and 40dd6fc envelope-status/active
corrections, Route A hybrid with the 0.277 filter as the default).
The note below about a 2026-11-03 0.277-based refresh is STALE -- it
described the pre-overhaul snapshot; do NOT re-copy from
`~/workspace/libmu50/` (the old 0.277 port), which would regress the
HEAD overhaul. The HEAD snapshot is preserved in
`~/workspace/libmu50-head-backup/` (and in PR #7's vendored copy).

2026-12-22: MAME PR #17110 ported (envelope: new decay target
restarts a finished decay; decay writes after a release held until
key-on). See the EnvelopeBlock comment in `src/swp00_0277.hpp` and
`tests/host/pr17110.cpp`. The PR is open/unmerged upstream as of
Dec 22, 2026.

2026-11-03 vendor refresh (STALE -- see above): libmu50 is now BASED
on MAME 0.277's SWP00
(Listening verdict: 0.277 sounds best of 0.277–0.289). The
HEAD-based voice pipeline (with the DPCM loop-skip behavior) is
replaced by 0.277's flat 32-channel core with sequential-by-address
DPCM decode. The HEAD snapshot is preserved in
`~/workspace/libmu50-head-backup/` (and in PR #7's vendored copy).

Contents:

- `include/libmu50/synth.hpp` — host-facing API (register-level SWP00 core)
- `src/synth.cpp`, `src/swp00_0277.*`, `src/swp00_meg.*` — the core
- `LICENSE` — MAME BSD-3-Clause (as in libmu50's `licenses/`)

Refresh: do NOT re-copy from `~/workspace/libmu50/` -- that is the old
0.277 port and would regress the HEAD overhaul (see above). Fixes
belong in the vendored copies here, following the core's own
conventions, and are verified by `tests/host/make check`. The engine
uses only the public Synth API (Config.sample_rate, load_wave_rom,
write_register, read_register, render, version); no HEAD-only Config
toggles (bypass_filter, nearest_interp, wrap_decode) were set by the
engine, so the 0.277 Config (which drops them) is a drop-in.

VENDERING DECISION REQUIRED BEFORE ANY PUSH: this is a plain snapshot,
not a submodule (libmu50 has no published repo yet). Before this branch
is ever pushed, either publish libmu50 and replace this directory with
a submodule (like external/emusc, external/nuked-sc55), or keep the
snapshot deliberately and record that choice here. ROMs are NEVER part
of this directory — they stay user-supplied under `roms/yamaha/`.

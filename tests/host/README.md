# Host tests for the MU50 engine

Host-side tests for the MU50 engine (PR #15 and later). They build
with the system g++ against the repo's own sources -- no Pi, no
Circle build, no cross toolchain.

## Layout

- `smoke.cpp`, `meg_state.cpp`, `swp00_0277.cpp` -- libmu50 unit
  tests (ported verbatim from the libmu50 test suite; the vendored
  core lives in `external/mu50`, its tests were never in this repo).
- `keyon_test.cpp` -- KeyOnStatus gate (PR #15 Finding 3, review
  item 8): 7 hand-derived golden cases + 4000 seeded random cases
  comparing `libmu50::KeyOnStatus` against a scratch Swp0277Core
  driven directly in the test. See the file header for what the
  random comparison does and does not prove (it guards the register
  mapping; the core formulas are pinned by the goldens and by
  `swp00_0277.cpp`).
- `render_guards.cpp` -- `Synth::render` guards (review item 5):
  7 cases (null output, sample rate, ROM).
- `reg_scan.cpp` -- split-mode register readback scan (Finding 7,
  the 0x2e/0x2f written-mask): 896 never-written voice regs + 66
  write/readback pairs, through the real `CMU50Synth` wrapper.
- `xg_render.cpp` -- full MIDI render harness (split-only,
  filter mode, FIFO cap). Used for the tiny-queue stress and the
  render regression test.
- `meg_offsets.cpp` -- dump the firmware-programmed MEG
  delay-offset table (registers 0x180-0x1ff) after rendering the
  start of a MIDI file. Used to check a proposed reverb-tap fix
  against the delay table before shipping it (PR #15 round 2:
  the inferred right-channel taps failed the check -- see the PR
  body -- so the fix was NOT shipped and this tool is the evidence).
- `compare_raw.py` -- compare two raw s16 stereo PCM files
  (bit-identical check + RMS/max/first-mismatch stats).
- `compare_pcm.py` -- same, for WAV files (libmu50 tool, ported).
- `midi_to_events.py` -- MIDI -> events.txt for `xg_render`.
- `mu50_render_regress.py` -- render regression test (see
  "MU50 vs MAME regression coverage" below): Musithm fixtures
  through `xg_render`, levels vs goldens. Runs under `make check`.
  Skips cleanly (exit 0) when the fixtures are absent.
- `compare_mame.py` -- optional lib-vs-MAME comparison (same
  section); skips cleanly without a MAME binary, not in `make check`.
  Also skips cleanly when the fixtures are absent.
- `fixtures/` -- NOT committed and NOT in this repo: the small
  MIDI/events inputs for the two scripts above are generated
  locally (see "Generating fixtures locally" below). Their source
  MIDIs are copyrighted, so they must never be committed.
- `stub/` -- Circle-API shims the engine tier needs (copied from
  the mu50-dualsplit host harnesses' engstub; test support, not
  firmware code).
- `stub-capture/` -- shims for the capture/trace tests: a
  write-capable FatFs over stdio (maps `SD:/<name>` onto
  `$MU50_CAPTURE_TEST_DIR/<name>`), a settable `CConfig` (the
  `OutputCaptureEnabled` / `MU50TraceEnabled` flags), and the
  shared Circle stubs they build on. Separate from `stub/`, whose
  FatFs is read-only and maps `SD:/` onto the ROM tree.
- `capture_test.cpp` -- host test for the MU50 output capture
  (`src/outputcapture.cpp`, the exact shipping code): ring + WAV
  header + start/stop state machine, no ROMs, ~6 s. Runs under
  `make check`, in both modes (enabled + `CAPTURE_TEST_DISABLED=1`).
- `trace_test.cpp` -- host test for the MU50 Pi-side trace
  (`src/mu50trace.cpp`, the exact shipping code): rings + dump
  triggers + auto-stop, no ROMs, ~19 s. Runs under `make check`,
  in both modes (enabled + `--disabled`).

## Build and run

```
make            # all binaries into build/
make check      # build + run the unit tier + reg_scan + render regression test
make render-check  # just the render regression test (~20 s)
```

`make check` needs the MU50 ROMs for `reg_scan` (wave ROM parts +
firmware `xr174c0.ic7` at `$HOME/roms/yamaha`, found via the
engstub fatfs mapping `SD:/roms/yamaha`). The unit tier needs no
ROMs.

## Split-only rendering (dual-core only, since Dec 24, 2026)

MU50 has exactly one mode now: split (H8 on the audio thread,
SWP on the worker thread -- the Pi layout, and the only layout
the host harness runs). The single-core path was removed Dec 24,
2026: the Pi always ran split, and the split render was proven
bit-identical to single-core that day (same peak/RMS on the
Musithm ch5 fixture, gaps -90.3 dB in both), so there is nothing
left to compare a split render against. `xg_render` records
`mode=split` in its stderr; both render scripts assert on it, so
a future single-core reintroduction fails loudly instead of
silently passing against split-mode goldens.

Arguments: `<events> <out.pcm> <seconds> <filter0277 0|1>
[bootsec=10] [cap 0]`. `seconds` is song time after the boot
lead-in; `filter0277=1` is the default Route A hybrid. Events
files are NOT in the repo (they are derived from game MIDIs);
generate them with `midi_to_events.py`:

```
python3 midi_to_events.py <M_E1M1.mid> e1m1_events.txt --seconds 200
./build/xg_render e1m1_events.txt e1m1_split.pcm 100 1 10
```

## Tiny-queue stress

A 15-entry W-event FIFO cap (the `tiny` config from the
dual-core harnesses), same E1M1 render as above:

```
./build/xg_render e1m1_events.txt e1m1_split.pcm 100 1 10
./build/xg_render e1m1_events.txt e1m1_tiny.pcm 100 1 10 15
python3 compare_raw.py e1m1_split.pcm e1m1_tiny.pcm   # RMS diff + waits in DONE line
```

The stress is a diagnostic, not a bit-identical gate: with a
15-entry cap the producer waits on nearly every push and writes
land at coarser timing, so the tiny-cap render diverges from the
full-cap split render. The number to watch is the RMS diff (and
`waits=` in the DONE line); see the PR #15 round-2 response for
the baselines.

## MU50 vs MAME regression coverage

Two later bugs are pinned by render-level tests so they cannot
come back silently. Both use the small fixtures in `fixtures/`
(see "Generating fixtures locally" below); goldens are numbers
in the scripts, never audio files.

### What each test guards

- **PR #17110 stuck release** (MAME PR #17110, ported Dec 22):
  a release writes decay speed with bit 7 set, then level `0xff`;
  if the voice was already at sustain, the decay against the old
  target finished in the gap and the new target was ignored -- the
  note sounded until the channel's next key-on. Pinned at unit
  level by `pr17110.cpp` (5 cases) and at render level by the
  Zelda tail check below.
- **ch5 KeyOnStatus 0x3F drone** (Dec 23-24): the H8 runs ahead
  of the SWP core (up to two render blocks in the split
  pipeline), so it polls a voice's envelope byte shortly after
  key-on, while the key-on is still queued; the key-on overlay
  reported the immediate post-key-on level `0x3F` (max
  attenuation), which the firmware reads as "already silent", so
  it never polled the voice again and never issued its release.
  Channel 5's long notes (decay `0x7E/0x00`) then droned at a
  constant ~-20 dB and masked ElGrPno2 at 0:27 in the Musithm.
  Fixed by settling the scratch envelope 512 samples in
  `KeyOnStatus` (`external/mu50/src/synth.cpp`). Pinned at unit
  level by the `ch5-release` golden in `keyon_test.cpp` and at
  render level by the solo-ch5 gap checks below.
- **ElGrPno2 masking bands**: the drone's energy at 241/605 Hz
  buried ElGrPno2's 932 Hz line. The full-mix high-line bands
  and the solo ch8/ch3 ratio pin the mix against MAME.
- **Amp-sim variation send too quiet** (Dec 24): the
  variation-routed Gt.Pinch guitar was ~+8 dB too quiet in both
  engines (MEG amp-sim is a pass-through for this program, so the
  shortfall was in the voice send). Fixed by not including m_cglo
  in the variation send (`external/mu50/src/swp00_0277.cpp`,
  `MixerBlock::step`; a deliberate deviation from MAME -- see the
  comment there for evidence and uncertainty). Pinned at render
  level by the re-centered goldens below: full 241 Hz -67.4 dB,
  full 605 Hz -65.3 dB, solo ch8/ch3 ratio -11.2 dB (ch3 +8.1 dB,
  ch8 bit-identical). The ratio intentionally no longer matches
  MAME (-3.1 dB): lib now matches the hardware MU50 recording,
  MAME does not.

### `make check` render test (no MAME needed)

```
make render-check        # ~20 s; also runs as the last step of `make check`
python3 mu50_render_regress.py [--keep-workdir]
```

Renders 4 short fixtures through `xg_render` (split/dual-core,
filter0277=1, 10 s boot) and checks 14 levels (stdlib only, no
numpy). The discriminating check is the solo-ch5 gap: song
30-65 s must be at/below -80 dB (post-fix -90.3 dB, the DC floor;
pre-fix -18.5 dB constant drone). The full-mix bands and the
ch8/ch3 ratio pin the mix but do NOT discriminate the ch5 bug on
their own (pre-fix bands were 241 -69.0 / 605 -71.6 / 808 -68.8 /
932 -74.3 dB, all inside the +/-3 dB bands) -- if only the gap
checks fail, the drone is back. Needs the MU50 ROMs at
`$HOME/roms/yamaha` (same requirement as `reg_scan`); exits 2
with a clear message without them.

### Optional MAME comparison (not in `make check`)

```
MAME_MU50_BIN=/path/to/mu50trace python3 compare_mame.py [--check all|ch5|musithm|zelda]
python3 compare_mame.py            # no MAME binary -> clean SKIP, exit 0
```

Renders the same inputs through MAME and libmu50 and compares
per-5 s RMS (systematic +8.0 dB lib-louder gap, tolerance
+4..+12 dB), the full-mix high-line integrated bands (tolerance
0..+20 dB over MAME -- a smoke-level closeness check, not a
discriminator; single-bin DFT was dropped after MAME run-to-run
jitter moved the 808 Hz gap from +5.9 to +25.4 dB), the ch8/ch3
ratio (lib - MAME in [-10.1,-6.1] dB since the Dec 24 amp-sim fix:
lib -11.2 dB, MAME -3.1 dB -- lib's guitar matches hardware now), and the Zelda tail (song 54-64 s
<= -80 dB in both engines). Timeline
alignment: lib PCM is 48 kHz, MAME PCM is 44.1 kHz; song time
maps linearly in each file as file = 10 s boot + song, at that
file's own rate. The MAME binary must have PR #17110 applied
(rebuild with `~/workspace/pr17110/build_fullpr.sh`; the Dec 23
post-PR binary is
`~/workspace/pr17110/mu50trace_post_pr17110`) -- a pre-PR MAME
fails its own side of the Zelda tail check, which is the script
catching a stale MAME, not a lib regression. MAME ROMs default
to `~/workspace/mame-harness/roms` (`MAME_MU50_ROMPATH`).

To compare two existing renders instead of re-rendering:

```
python3 compare_mame.py --check ch5 --lib-pcm ch5_lib.pcm --mame-pcm ch5_mame.pcm.sink1.raw
```

### Generating fixtures locally

The fixtures are deliberately NOT in the repo: they derive from
copyrighted source MIDIs (the Yamaha MU50 demo song "The Musithm"
and the Zelda 3 Boss Theme), which must never be committed. Both
regression scripts print `SKIP` and exit 0 when the fixtures are
absent, so `make check` stays green on a bare checkout. To run the
render checks yourself, generate the fixtures from your own copies
of the source MIDIs with the scripts in this directory (and
`filter_midi.py` at `scripts/dev/munt-ab/filter_midi.py`, which
keeps all SysEx setup + tempo and drops other channels' events):

```
cd tests/host && mkdir -p fixtures
# Musithm (full mix + channel solos). Use the 120 BPM Musithm
# MIDI -- the events files encode its timing. The channel filter
# is the mame-harness one (~/workspace/mame-harness/filter_midi.py);
# the repo's scripts/dev/munt-ab/filter_midi.py is a different
# filter and does NOT reproduce these fixtures.
cp <your Musithm MIDI> fixtures/musithm.mid
python3 midi_to_events.py --seconds 120 fixtures/musithm.mid fixtures/musithm_full_events.txt
for ch in 5 8 3; do
  python3 ~/workspace/mame-harness/filter_midi.py fixtures/musithm.mid fixtures/musithm_ch${ch}.mid $ch
  python3 midi_to_events.py --seconds 120 fixtures/musithm_ch${ch}.mid fixtures/musithm_ch${ch}_events.txt
done
# Zelda 3 Boss Theme (tail check):
cp <your Zelda MIDI> fixtures/zelda3_boss.mid
python3 midi_to_events.py --seconds 65 fixtures/zelda3_boss.mid fixtures/zelda3_boss_events.txt
```

The channel numbers above are the MIDI channels as numbered in
the source file (ch5 = the droning synth pad, ch8 = ElGrPno2,
ch3 = the Gt.Pinch guitar). `fixtures/` is git-ignored so a
locally generated set can never be committed by accident. If a
fixture ever needs to change (new song, different filter),
regenerate it the same way and update the goldens in
`mu50_render_regress.py` / `compare_mame.py` from a fresh measured
run -- never edit a golden to match a failing run without
understanding why it moved.

### Updating goldens

Goldens are numbers recorded from measured renders, with their
provenance in the script headers. To update one deliberately:

1. Re-run the failing test and confirm the new value by an
   independent measurement (the analysis scripts in
   `~/workspace/ch5-fix/` / `~/workspace/pr17110/`, or a fresh
   MAME render through `compare_mame.py`).
2. Change the golden AND its comment (value, date, what changed
   and why), in the same commit as the code change that moved it.
3. Never widen a tolerance to make a failing run pass without
   understanding why it moved -- a moved golden is a signal, not
   noise. In particular the solo-ch5 gap must stay at/below
   -80 dB: anything above that is the drone returning, not a
   calibration drift.

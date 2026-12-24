#!/usr/bin/env python3
"""Optional MU50 libmu50-vs-MAME comparison (NOT part of `make check`).

Renders the same inputs through the libmu50 host harness (xg_render)
and through a MAME mu50trace binary, aligns the timelines, and
compares per-5 s RMS and the key spectral bands against the
tolerances recorded 2026-12-24.

Timeline alignment: lib renders at 48 kHz, MAME at 44.1 kHz. Song
time maps linearly in each file: file time = 10 s boot + song time,
at that file's own sample rate. (The "stretch" seen in the Dec 23
MP3 comparison came from playing 48 kHz lib PCM back at 44.1 kHz;
it does not apply when each file is read at its native rate.)

Checks:
  ch5      Musithm solo ch5: per-5 s RMS gap [+4,+12] dB (systematic
           +8 dB lib-louder) in sounding windows; gap windows 30-65 s
           silent in both (MAME -inf, lib <= -80 dB -- the ch5 drone
           gate). No band check here: solo-ch5 bands at 241/932 Hz sit
           near MAME spectral nulls (-87 dBFS) and read +16 dB even
           post-fix; the full-mix bands below are the stable ones.
  musithm  Full Musithm: high-line integrated bands 26.9-27.6 s
           lib-MAME in [0,+20] dB (smoke-level closeness only -- see
           band_db; the RMS checks discriminate); per-5 s RMS 0-30 s
           in [+4,+12] dB; solo ch8/ch3 ratio 26.8-27.6 s:
           lib - MAME in [-10.1,-6.1] dB (lib -11.2 dB, MAME -3.1 dB
           since the 2026-12-24 amp-sim variation-send fix: lib's
           guitar is ~+8 dB louder, matching hardware; MAME is not.
           +/-2 dB tolerance: MAME's own ratio jitters ~1 dB
           run to run, -3.1 dB Dec 23 vs -2.1 dB Dec 24).
  zelda    Zelda 3 Boss Theme tail: song 54-64 s RMS <= -80 dB in
           BOTH engines (the PR #17110 stuck-note gate: pre-fix lib
           tail was -22.9 dB, post-fix digital silence); sounding
           window 20-25 s lib-MAME in [+4,+12] dB.

The MAME binary must have MAME PR #17110 applied (else the MAME
side of the Zelda tail check fails -- that is the script catching a
stale MAME, not a lib regression). Rebuild it with
~/workspace/pr17110/build_fullpr.sh; the post-PR binary used for
the Dec 23 numbers is ~/workspace/pr17110/mu50trace_post_pr17110.

Usage:
  MAME_MU50_BIN=/path/to/mu50trace python3 compare_mame.py [--check all|ch5|musithm|zelda]
  python3 compare_mame.py --check ch5 --lib-pcm old.pcm --mame-pcm old.raw
      # compare two existing renders instead of re-rendering (used to
      # demonstrate the failure mode against pre-fix PCMs)
Exit: 0 pass (or clean SKIP when no MAME binary is given, or when
the fixture files are absent), 1 fail, 2 environment error. No
MAME binary -> SKIP, never fail. Fixtures are NOT committed: the
source MIDIs they derive from are copyrighted, so
tests/host/fixtures/ lives only on the machine that generated it;
without them this script prints SKIP and exits 0 (see
tests/host/README.md, "Generating fixtures locally").
"""
import argparse
import array
import math
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
FIX = os.path.join(HERE, "fixtures")
ROM = os.path.expanduser("~/roms/yamaha/xr174c0.ic7")
DEFAULT_ROMPATH = os.path.expanduser("~/workspace/mame-harness/roms")
BOOT = 10.0

LIB_SR = 48000
MAME_SR = 44100


def load_pcm(path):
    a = array.array("h")
    with open(path, "rb") as f:
        a.frombytes(f.read())
    if sys.byteorder == "big":
        a.byteswap()
    return a


def rms_db(a, sr, t0, t1):
    s = a[int((BOOT + t0) * sr) * 2:int((BOOT + t1) * sr) * 2]
    if not s:
        return float("-inf")
    m = sum(x * x for x in s) / len(s)
    return 20 * math.log10(math.sqrt(m) / 32768.0) if m > 0 else float("-inf")


def band_db(a, sr, t0, t1, freq):
    """Integrated band level: sum of Goertzel power over freq +/-20 Hz
    in 5 Hz steps, mono mean of L/R, same window as rms_db.

    A single-bin DFT at the exact frequency is NOT used here: MAME's
    run-to-run jitter moves narrow peaks between bins, so the 808 Hz
    single-bin lib-MAME gap read +5.9 dB on the Dec 23 MAME render
    and +25.4 dB on a fresh one. The integrated band is stable
    within ~2-4 dB across MAME runs (241: +7.0..+9.3, 605: +3.6..+5.5,
    808: +10.4..+13.2, 932: +12.4..+16.3 dB, Dec 23 vs fresh renders).
    Tolerance [0, +20] dB is a smoke-level closeness check only: it
    does NOT discriminate the ch5 drone (pre-fix lib gaps were
    241 +12.5 / 605 +9.0 / 808 +15.1 / 932 +19.4 dB, all inside it).
    The per-5 s RMS gap checks are the discriminators."""
    lo, hi = int((BOOT + t0) * sr), int((BOOT + t1) * sr)
    n = hi - lo
    tot = 0.0
    for f in range(freq - 20, freq + 21, 5):
        w = 2 * math.pi * f / sr
        coeff = 2 * math.cos(w)
        s1 = s2 = 0.0
        for i in range(lo, hi):
            v = (a[2 * i] + a[2 * i + 1]) / 2.0
            s0 = v + coeff * s1 - s2
            s2, s1 = s1, s0
        tot += max(s2 * s2 + s1 * s1 - coeff * s1 * s2, 0.0)
    amp = math.sqrt(tot) * math.sqrt(2) / n
    return 20 * math.log10(amp / 32768.0) if amp > 0 else float("-inf")


class Checker:
    def __init__(self):
        self.failures = 0
        self.skipped = []

    def check(self, name, val, lo, hi):
        ok = (lo is None or val >= lo) and (hi is None or val <= hi)
        if not ok:
            self.failures += 1
        lo_s = f"{lo:.1f}" if lo is not None else "-inf"
        hi_s = f"{hi:.1f}" if hi is not None else "+inf"
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}: {val:.1f} dB "
              f"(want {lo_s}..{hi_s})")
        return ok

    def gap_check(self, lib, mame, sr_lib, sr_mame, t0, t1, name):
        lv, mv = rms_db(lib, sr_lib, t0, t1), rms_db(mame, sr_mame, t0, t1)
        ok_l = lv <= -80.0
        ok_m = mv <= -90.0
        if not (ok_l and ok_m):
            self.failures += 1
        print(f"  [{'PASS' if ok_l and ok_m else 'FAIL'}] {name}: "
              f"lib {lv:.1f} dB (want <= -80), MAME {mv:.1f} dB "
              f"(want <= -90)")

    def sounding_check(self, lib, mame, sr_lib, sr_mame, t0, t1, name):
        gap = (rms_db(lib, sr_lib, t0, t1)
               - rms_db(mame, sr_mame, t0, t1))
        self.check(f"{name} lib-MAME gap", gap, 4.0, 12.0)


def run(cmd, what):
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print(f"ERROR: {what} failed: {r.stderr.strip()[-500:]}",
              file=sys.stderr)
        sys.exit(2)
    return r


def render_lib(xg_render, events, seconds, out):
    r = run([xg_render, events, out, str(seconds), "1", "10"],
            f"xg_render {os.path.basename(events)}")
    # Split-mode assertion (see mu50_render_regress.py): the
    # harness records mode=split in its stderr; a render that was
    # not split-mode must fail loudly, not silently compare
    # against split-mode expectations.
    if "mode=split" not in r.stderr:
        print(f"ERROR: xg_render {os.path.basename(events)} did not "
              f"report mode=split -- refusing to compare", file=sys.stderr)
        sys.exit(2)
    # xg_render writes exactly (boot + seconds) * 48000 stereo s16
    # frames. A short file means the render died or the disk filled
    # (seen Dec 24: a full /tmp tmpfs truncated MAME output while
    # mu50trace still exited 0) -- fail loudly instead of comparing
    # garbage.
    want = (10 + seconds) * 48000 * 4
    got = os.path.getsize(out)
    if got != want:
        print(f"ERROR: lib render {os.path.basename(out)} is {got} bytes, "
              f"want {want} (render truncated? disk full?)", file=sys.stderr)
        sys.exit(2)


def render_mame(mame_bin, rompath, midi, tail, workdir, tag, expect_secs):
    trace = os.path.join(workdir, f"{tag}.trace")
    pcm = os.path.join(workdir, f"{tag}_mame")
    run([mame_bin, "--trace", trace, "--pcm", pcm, "--midi", midi,
         "--tail", str(tail), "--rompath", rompath],
        f"mu50trace {os.path.basename(midi)}")
    out = pcm + ".sink1.raw"
    # Same truncation guard as render_lib: the sink must hold ~ the
    # full run and the trace must contain its "# END writes=..."
    # line. mu50trace can exit 0 on a truncated run. (The END line
    # is NOT at EOF: CHUNKMAP/FRAMETICK lines follow it, so the
    # whole trace is scanned.) The expected length comes from the
    # trace header's own run_seconds -- NOT from the caller's guess:
    # a channel-filtered MIDI can end earlier than the full song
    # (musithm_ch3.mid: midi_seconds 76.59, run 92 s, vs 94.06/110 s
    # for ch5/ch8), and a hardcoded 110 s would false-alarm.
    run_secs = expect_secs
    ended = False
    try:
        with open(trace, "rb") as f:
            head = f.read(1 << 20)
            for line in head.decode("utf-8", "replace").splitlines():
                if line.startswith("# run_seconds"):
                    run_secs = float(line.split()[-1])
                    break
        with open(trace, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                if b"# END writes=" in chunk:
                    ended = True
                    break
    except OSError:
        pass
    want = int(run_secs * 44100 * 4)
    got = os.path.getsize(out) if os.path.isfile(out) else 0
    if got < 0.9 * want or not ended:
        print(f"ERROR: MAME render {os.path.basename(out)} is {got} bytes "
              f"(want ~{want}, run {run_secs}s) or trace has no END -- "
              f"truncated run (disk full?) -- refusing to compare",
              file=sys.stderr)
        sys.exit(2)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--mame-bin", default=os.environ.get("MAME_MU50_BIN"))
    ap.add_argument("--mame-rompath",
                    default=os.environ.get("MAME_MU50_ROMPATH", DEFAULT_ROMPATH))
    ap.add_argument("--xg-render", default=os.path.join(HERE, "build", "xg_render"))
    ap.add_argument("--check", choices=["all", "ch5", "musithm", "zelda"],
                    default="all")
    ap.add_argument("--lib-pcm", default=None,
                    help="compare this lib render instead of re-rendering")
    ap.add_argument("--mame-pcm", default=None,
                    help="compare this MAME render instead of re-rendering")
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--keep-workdir", action="store_true")
    args = ap.parse_args()

    if not args.mame_bin and not (args.lib_pcm and args.mame_pcm):
        print("SKIP: no MAME binary -- set MAME_MU50_BIN=/path/to/mu50trace "
              "(or pass --lib-pcm/--mame-pcm to compare existing renders)")
        return 0
    if args.mame_bin and not os.path.isfile(args.mame_bin):
        print(f"ERROR: MAME binary not found: {args.mame_bin}", file=sys.stderr)
        return 2
    if not os.path.isfile(ROM):
        print(f"ERROR: MU50 ROMs not found at {ROM}", file=sys.stderr)
        return 2
    if not os.path.isfile(args.xg_render):
        print(f"ERROR: harness not built: {args.xg_render} "
              f"(run `make` in tests/host first)", file=sys.stderr)
        return 2

    workdir = args.workdir or tempfile.mkdtemp(prefix="mu50-compare-mame-")
    os.makedirs(workdir, exist_ok=True)
    c = Checker()
    want = ["ch5", "musithm", "zelda"] if args.check == "all" else [args.check]

    # Fixtures are NOT committed (their source MIDIs are
    # copyrighted); skip cleanly instead of failing when they are
    # absent. Not needed when comparing override renders.
    if not (args.lib_pcm and args.mame_pcm):
        needed = set()
        if "ch5" in want:
            needed.update(["musithm_ch5.mid", "musithm_ch5_events.txt"])
        if "musithm" in want:
            needed.update(["musithm.mid", "musithm_full_events.txt",
                           "musithm_ch8.mid", "musithm_ch8_events.txt",
                           "musithm_ch3.mid", "musithm_ch3_events.txt"])
        if "zelda" in want:
            needed.update(["zelda3_boss.mid", "zelda3_boss_events.txt"])
        missing = [f for f in sorted(needed)
                   if not os.path.isfile(os.path.join(FIX, f))]
        if missing:
            print("SKIP: fixture file(s) not present: "
                  + ", ".join(missing) + " -- tests/host/fixtures/ is "
                  "not committed; generate the fixtures locally from "
                  "your own MIDI files (see tests/host/README.md, "
                  "\"Generating fixtures locally\")")
            return 0

    def pcm_pair(tag, midi, midi_tail, events, seconds, expect_secs):
        """Return (lib_pcm, mame_pcm), rendering unless overrides given."""
        if args.lib_pcm and args.mame_pcm:
            return load_pcm(args.lib_pcm), load_pcm(args.mame_pcm)
        lib_out = os.path.join(workdir, f"{tag}_lib.pcm")
        render_lib(args.xg_render, os.path.join(FIX, events), seconds, lib_out)
        lib = load_pcm(lib_out)
        if not os.path.isfile(midi):
            c.skipped.append(tag)
            print(f"SKIP {tag}: MIDI not found: {midi}")
            return lib, None
        mame_out = render_mame(args.mame_bin, args.mame_rompath, midi,
                               midi_tail, workdir, tag, expect_secs)
        return lib, load_pcm(mame_out)

    if "ch5" in want:
        print("== ch5 (Musithm solo ch5) ==")
        lib, mame = pcm_pair("ch5", os.path.join(FIX, "musithm_ch5.mid"), 5,
                             "musithm_ch5_events.txt", 70, 110)
        if mame is not None:
            for t0, t1 in ((5, 10), (10, 15), (15, 20), (20, 25), (25, 30),
                           (65, 70)):
                c.sounding_check(lib, mame, LIB_SR, MAME_SR, t0, t1,
                                 f"ch5 {t0}-{t1}s")
            for t0, t1 in ((30, 35), (35, 40), (40, 41), (45, 50),
                           (55, 60), (60, 65)):
                c.gap_check(lib, mame, LIB_SR, MAME_SR, t0, t1,
                            f"ch5 gap {t0}-{t1}s")

    if "musithm" in want:
        print("== musithm (full mix) ==")
        lib, mame = pcm_pair("musithm", os.path.join(FIX, "musithm.mid"), 5,
                             "musithm_full_events.txt", 30, 110)
        if mame is not None:
            for t0, t1 in ((5, 10), (10, 15), (15, 20), (20, 25), (25, 30)):
                c.sounding_check(lib, mame, LIB_SR, MAME_SR, t0, t1,
                                 f"full {t0}-{t1}s")
            for f in (241, 605, 808, 932):
                gap = (band_db(lib, LIB_SR, 26.9, 27.6, f)
                       - band_db(mame, MAME_SR, 26.9, 27.6, f))
                c.check(f"full {f} Hz band lib-MAME", gap, 0.0, 20.0)
            # Solo ch8/ch3 ratio in both engines. Skipped when
            # comparing override files: those are full-mix renders,
            # not solos (the ratio is also covered by
            # mu50_render_regress.py).
            if args.lib_pcm and args.mame_pcm:
                print("  (ch8/ch3 ratio skipped: override files are "
                      "full-mix renders)")
            else:
                for key, ev in (("ch8", "musithm_ch8_events.txt"),
                                ("ch3", "musithm_ch3_events.txt")):
                    lo = os.path.join(workdir, f"{key}_lib.pcm")
                    render_lib(args.xg_render, os.path.join(FIX, ev), 30, lo)
                    mo = render_mame(args.mame_bin, args.mame_rompath,
                                     os.path.join(FIX, f"musithm_{key}.mid"),
                                     5, workdir, key, 110)
                    setattr(c, f"_{key}", (load_pcm(lo), load_pcm(mo)))
                lr = (rms_db(c._ch8[0], LIB_SR, 26.8, 27.6)
                      - rms_db(c._ch3[0], LIB_SR, 26.8, 27.6))
                mr = (rms_db(c._ch8[1], MAME_SR, 26.8, 27.6)
                      - rms_db(c._ch3[1], MAME_SR, 26.8, 27.6))
                c.check("ch8/ch3 ratio lib-vs-MAME", lr - mr, -10.1, -6.1)
                print(f"  (ratios: lib {lr:.1f} dB, MAME {mr:.1f} dB)")

    if "zelda" in want:
        print("== zelda (Zelda 3 Boss Theme tail) ==")
        lib, mame = pcm_pair("zelda", os.path.join(FIX, "zelda3_boss.mid"), 10,
                             "zelda3_boss_events.txt", 64, 74)
        if mame is not None:
            c.sounding_check(lib, mame, LIB_SR, MAME_SR, 20, 25,
                             "zelda 20-25s")
            c.gap_check(lib, mame, LIB_SR, MAME_SR, 54, 64,
                        "zelda tail 54-64s song")

    if c.failures:
        print(f"FAIL: {c.failures} check(s) failed")
        return 1
    if c.skipped:
        print(f"PASS (with skips: {', '.join(c.skipped)})")
    else:
        print("PASS")
    if not args.keep_workdir and not args.workdir:
        import shutil
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())

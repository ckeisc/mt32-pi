#!/usr/bin/env python3
"""Render-level regression test for the MU50 engine (no MAME needed).

Renders the Musithm fixtures through the libmu50 host harness
(xg_render, split/dual-core -- the only mode since Dec 24, 2026,
filter0277=1, 10 s boot) and checks the levels against goldens
recorded 2026-12-24 on the fixed tree
(branch feature/mu50-ch5-release).

What it guards:
  * ch5 drone (KeyOnStatus 0x3F bug): the Musithm ch5 solo must go
    silent in the 30-65 s song gap (ch5 has no notes there). Pre-fix
    it drones at a constant ~-19.8 dB; post-fix it is at the DC floor
    (-90.3 dB). This is the discriminating check.
  * ElGrPno2 audibility: the full-mix high-line bands at 26.9-27.6 s
    and the solo ch8/ch3 ratio pin the mix against the post-fix
    values (MAME cross-check: 241 Hz +7.6 dB, 605 Hz +12.9 dB,
    808 Hz +5.9 dB, 932 Hz +7.7 dB over MAME, i.e. at the systematic
    +8 dB lib-louder gap; solo ch8/ch3 ratio -3.1 dB in both engines).
  * Amp-sim / variation-send fix (2026-12-24, branch
    feature/mu50-amp-sim): the variation send no longer includes
    m_cglo, so the variation-routed Gt.Pinch guitar is ~+8 dB louder
    (solo ch3 RMS 26.8-27.6 s -33.5 -> -25.4 dB; every solo-ch3 band
    +7.4..+9.3 dB; solo ch8 bit-identical, +0.0 dB everywhere).
    Three goldens moved legitimately and were re-centered (old ->
    new, same +/-3 dB bands / +/-1 dB ratio): full 241 Hz -70.5 ->
    -67.4 dB, full 605 Hz -74.6 -> -65.3 dB (the guitar dominates
    605 Hz in the full mix once the ch5 drone is gone), solo
    ch8/ch3 ratio -3.1 -> -11.2 dB (ch3 +8.1 dB, ch8 unchanged).
    The ratio no longer matches MAME (-3.1 dB) -- that is the point:
    lib now matches the hardware MU50 recording (554 Hz rel
    -18.5 dB vs -18.3 dB device), MAME does not. Full mix 25-30 s
    RMS -20.8 -> -19.5 dB, still in range. ch5 gap/sounding checks
    are unchanged (ch5 is dry-routed).
  * The full-mix bands also pin the overall mix: pre-fix values were
    241 -69.0 / 605 -71.6 / 808 -68.8 / 932 -74.3 dB, so they do NOT
    discriminate the ch5 bug on their own -- the solo-ch5 gap does.

Measurement method (keep it fixed; goldens depend on it):
  * RMS: interleaved stereo s16, window [10+song_t0, 10+song_t1) at
    48 kHz, dBFS = 20*log10(rms/32768).
  * Bands: mono mean of L/R, single-bin Goertzel DFT at the exact
    frequency over [10+26.9, 10+27.6) s, same definition as the
    Dec 23 analysis scripts (full_verify.py in the workspace).
  * xg_render renders at 48 kHz, so song time maps linearly to file
    time: file = boot + song. (The "stretch" seen in the Dec 23 MP3
    comparison came from playing 48 kHz lib PCM back at 44.1 kHz;
    it does not apply here.)

Runtime: ~30 s (4 short renders). Needs the MU50 ROMs at
$HOME/roms/yamaha (same requirement as reg_scan in make check);
exits 2 with a clear message if they are missing.

Usage:  python3 mu50_render_regress.py [--xg-render PATH]
        [--workdir DIR] [--keep-workdir]
Exit: 0 pass (or clean SKIP when the fixture files are absent),
1 fail, 2 environment error (no ROMs / no harness).

Fixtures are NOT committed: the source MIDIs they derive from
(the Yamaha MU50 demo song and the Zelda 3 Boss Theme) are
copyrighted, so tests/host/fixtures/ lives only on the machine
that generated it. Without the fixtures this script prints SKIP
and exits 0 -- see tests/host/README.md ("Generating fixtures
locally") for how to make them from your own MIDI files.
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
SR = 48000
BOOT = 10.0

# (name, kind, window, low, high) -- kind "rms" or "band" or "ratio".
# Goldens measured 2026-12-24 on the fixed tree (see module docstring).
CHECKS = [
    # Solo ch5 gap: THE regression gate (pre-fix -19.8 dB, post -90.3).
    ("ch5 gap 30-35s", "rms", "ch5", (30, 35), None, -80.0),
    ("ch5 gap 35-40s", "rms", "ch5", (35, 40), None, -80.0),
    ("ch5 gap 40-41s", "rms", "ch5", (40, 41), None, -80.0),
    ("ch5 gap 45-50s", "rms", "ch5", (45, 50), None, -80.0),
    ("ch5 gap 55-60s", "rms", "ch5", (55, 60), None, -80.0),
    ("ch5 gap 60-65s", "rms", "ch5", (60, 65), None, -80.0),
    # Solo ch5 sounding windows: sanity, guards against a vacuous
    # pass from a silent/empty render (post-fix -24.4 / -33.1 dB).
    ("ch5 sounding 5-10s", "rms", "ch5", (5, 10), -30.0, -18.0),
    ("ch5 sounding 65-70s", "rms", "ch5", (65, 70), -40.0, -25.0),
    # Full mix 25-30 s RMS sanity (amp-sim fix: -19.5 dB; was -20.8).
    ("full mix 25-30s", "rms", "full", (25, 30), -24.0, -18.0),
    # Full-mix high-line bands, 26.9-27.6 s (amp-sim fix values,
    # +/-3 dB; 241/605 re-centered 2026-12-24, see docstring).
    ("full 241 Hz", "band", "full", (26.9, 27.6), -70.4, -64.4, 241),
    ("full 605 Hz", "band", "full", (26.9, 27.6), -68.3, -62.3, 605),
    ("full 808 Hz", "band", "full", (26.9, 27.6), -71.5, -65.5, 808),
    ("full 932 Hz", "band", "full", (26.9, 27.6), -79.3, -73.3, 932),
    # Solo ch8/ch3 ratio 26.8-27.6 s (amp-sim fix: -11.2 dB, +/-1 dB;
    # was -3.1 dB before the variation-send fix, see docstring).
    ("ch8/ch3 ratio", "ratio", ("ch8", "ch3"), (26.8, 27.6), -12.2, -10.2),
]

# Renders: (key, events file, song seconds). Full/ch8/ch3 only need
# 30 s of song (their windows are all < 28 s); ch5 needs 70 s to
# cover the 30-65 s gap plus the 65-70 s sounding window.
RENDERS = [
    ("ch5", "musithm_ch5_events.txt", 70),
    ("full", "musithm_full_events.txt", 30),
    ("ch8", "musithm_ch8_events.txt", 30),
    ("ch3", "musithm_ch3_events.txt", 30),
]


def load_pcm(path):
    a = array.array("h")
    with open(path, "rb") as f:
        a.frombytes(f.read())
    if sys.byteorder == "big":
        a.byteswap()
    return a


def rms_db(a, t0, t1):
    s = a[int((BOOT + t0) * SR) * 2:int((BOOT + t1) * SR) * 2]
    if not s:
        return float("-inf")
    m = sum(x * x for x in s) / len(s)
    return 20 * math.log10(math.sqrt(m) / 32768.0) if m > 0 else float("-inf")


def band_db(a, t0, t1, freq):
    # Mono mean, single-bin Goertzel DFT (same definition as the
    # Dec 23 full_verify.py analysis).
    lo, hi = int((BOOT + t0) * SR), int((BOOT + t1) * SR)
    n = hi - lo
    w = 2 * math.pi * freq / SR
    coeff = 2 * math.cos(w)
    s1 = s2 = 0.0
    for i in range(lo, hi):
        v = (a[2 * i] + a[2 * i + 1]) / 2.0
        s0 = v + coeff * s1 - s2
        s2, s1 = s1, s0
    p = s2 * s2 + s1 * s1 - coeff * s1 * s2
    amp = math.sqrt(max(p, 0.0)) * math.sqrt(2) / n
    return 20 * math.log10(amp / 32768.0) if amp > 0 else float("-inf")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--xg-render", default=os.path.join(HERE, "build", "xg_render"))
    ap.add_argument("--workdir", default=None)
    ap.add_argument("--keep-workdir", action="store_true")
    args = ap.parse_args()

    if not os.path.isfile(ROM):
        print(f"ERROR: MU50 ROMs not found at {ROM} "
              f"(same requirement as reg_scan in make check)", file=sys.stderr)
        return 2
    if not os.path.isfile(args.xg_render):
        print(f"ERROR: harness not built: {args.xg_render} "
              f"(run `make` in tests/host first)", file=sys.stderr)
        return 2
    # Fixtures are NOT committed (their source MIDIs are
    # copyrighted); skip cleanly instead of failing when they are
    # absent. See tests/host/README.md for how to generate them.
    missing = [ev for _, ev, _ in RENDERS
               if not os.path.isfile(os.path.join(FIX, ev))]
    if missing:
        print("SKIP: fixture file(s) not present: "
              + ", ".join(missing) + " -- tests/host/fixtures/ is not "
              "committed; generate the fixtures locally from your own "
              "MIDI files (see tests/host/README.md, \"Generating "
              "fixtures locally\")")
        return 0

    workdir = args.workdir or tempfile.mkdtemp(prefix="mu50-render-regress-")
    os.makedirs(workdir, exist_ok=True)
    pcms = {}
    try:
        for key, events, seconds in RENDERS:
            out = os.path.join(workdir, f"{key}.pcm")
            cmd = [args.xg_render, os.path.join(FIX, events), out,
                   str(seconds), "1", "10"]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                print(f"ERROR: xg_render failed for {key}: {r.stderr.strip()}")
                return 2
            # Split-mode assertion: the harness records mode=split
            # in its stderr; a render that was not split-mode must
            # fail loudly here, not silently pass against goldens
            # measured in split mode.
            if "mode=split" not in r.stderr:
                print(f"ERROR: xg_render for {key} did not report "
                      f"mode=split (stderr: {r.stderr.strip()[-200:]}) -- "
                      f"refusing to check split-mode goldens")
                return 2
            # xg_render writes exactly (boot + seconds) * 48000 stereo
            # s16 frames; a short file means the render died or the
            # disk filled -- fail loudly instead of measuring garbage.
            want = (10 + seconds) * 48000 * 4
            got = os.path.getsize(out)
            if got != want:
                print(f"ERROR: {key} render is {got} bytes, want {want} "
                      f"(render truncated? disk full?)")
                return 2
            pcms[key] = load_pcm(out)
            print(f"rendered {key}: {seconds}s song + 10s boot "
                  f"({os.path.getsize(out)} bytes)")
    except Exception as e:  # noqa: BLE001 - report and exit 2
        print(f"ERROR: {e}", file=sys.stderr)
        return 2

    failures = 0
    for check in CHECKS:
        name, kind, key, (t0, t1), lo, hi = check[0], check[1], check[2], check[3], check[4], check[5]
        if kind == "rms":
            val = rms_db(pcms[key], t0, t1)
        elif kind == "band":
            val = band_db(pcms[key], t0, t1, check[6])
        elif kind == "ratio":
            val = (rms_db(pcms[key[0]], t0, t1)
                   - rms_db(pcms[key[1]], t0, t1))
        ok = (lo is None or val >= lo) and (hi is None or val <= hi)
        status = "PASS" if ok else "FAIL"
        if not ok:
            failures += 1
        lo_s = f"{lo:.1f}" if lo is not None else "-inf"
        hi_s = f"{hi:.1f}" if hi is not None else "+inf"
        print(f"[{status}] {name}: {val:.1f} dB (want {lo_s}..{hi_s})")

    print("PASS" if failures == 0 else f"FAIL: {failures} check(s) failed")
    if not args.keep_workdir and not args.workdir:
        import shutil
        shutil.rmtree(workdir, ignore_errors=True)
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

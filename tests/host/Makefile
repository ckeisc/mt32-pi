# Host tests for the MU50 engine (PR #15 and later).
#
# These run on the host (x86_64, g++) against the repo's own sources --
# no Pi, no Circle build. Two tiers:
#
#   Unit (libmu50 only, no ROMs, no stubs):
#     smoke          Synth smoke: ROM guards, register readback, audible voice
#     meg_state      MegState unit test (offsets/constants/dry path)
#     swp00_0277     Swp0277Core unit test (key-on state, DPCM, formats)
#     keyon_test     KeyOnStatus: 8 hand-derived goldens + 4000 seeded
#                    random cases vs a directly-driven scratch core
#                    (incl. the ch5-release golden: the Musithm ch5
#                    voice must not report max attenuation just after
#                    key-on, or the firmware drops it unreleased)
#     render_guards  Synth::render guards: 7 cases (null/rate/ROM)
#     mu50_render_regress (script, run by `make check` after the
#                    binaries above): renders the Musithm fixtures
#                    through xg_render and checks levels against
#                    goldens -- the solo-ch5 30-65 s gap must be
#                    silent (the ch5-drone gate), full-mix high-line
#                    bands + ch8/ch3 ratio pin the mix. See README.md.
#     compare_mame.py (OPTIONAL, not in `make check`): same inputs
#                    through a MAME mu50trace binary (MAME_MU50_BIN)
#                    for a direct lib-vs-MAME comparison.
#
#   Engine (full CMU50Synth + H8 firmware; needs MU50 ROMs at
#   $HOME/roms/yamaha, found via the engstub fatfs mapping):
#     reg_scan       split-mode register readback scan: 896 never-written
#                    voice regs + 66 write/readback pairs (Finding 7 mask)
#     xg_render      full MIDI render harness (split-only, filter mode,
#                    FIFO cap for the tiny-queue stress)
#
# Build:  make           (all binaries into build/)
#         make unit      (unit tier only)
#         make engine    (engine tier only)
# Run:    make check     (build + run the unit tier + reg_scan +
#                         the render regression test below)
#         make render-check  (just the render regression test;
#                         ~20 s, needs MU50 ROMs at $HOME/roms/yamaha)
#         make stress    (tiny-queue E1M1 stress; needs the events files)
#
# The stub/ dir holds the Circle-API shims the engine tier needs
# (copied from the mu50-dualsplit host harnesses' engstub; they are
# test support, not firmware code).

CXX ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall

ROOT := $(abspath ../..)
LIBINC := -I$(ROOT)/external/mu50/include -I$(ROOT)/external/mu50/src
STUBINC := -I$(ROOT)/tests/host/stub
# NOTE: the stub dir comes FIRST: it shadows the Pi-only headers of
# the same names in include/ (config.h, diaglog.h, circle/*, fatfs/*,
# lcd/*) with host shims. The engine sources include those by bare
# name, so include order is what selects the host build.
ENGINC := $(STUBINC) -I$(ROOT)/include $(LIBINC)
# Capture test: stub-capture comes before stub, so its write-capable
# FatFs and settable CConfig shadow the shared read-only stubs.
CAPTUREINC := -I$(ROOT)/tests/host/stub-capture $(ENGINC)

LIBMU50 := $(ROOT)/external/mu50/src/synth.cpp \
           $(ROOT)/external/mu50/src/swp00_0277.cpp \
           $(ROOT)/external/mu50/src/swp00_meg.cpp
ENGINE := $(ROOT)/src/synth/mu50synth.cpp \
          $(ROOT)/src/synth/mu50h8.cpp \
          $(LIBMU50) \
          $(ROOT)/tests/host/stub/ffdir.cpp \
          $(ROOT)/tests/host/stub/mu50trace_stub.cpp

BUILD := build

UNIT_BINS := $(BUILD)/smoke $(BUILD)/meg_state $(BUILD)/swp00_0277 \
             $(BUILD)/keyon_test $(BUILD)/envelope_shadow_test \
             $(BUILD)/render_guards $(BUILD)/pr17110
ENGINE_BINS := $(BUILD)/reg_scan $(BUILD)/xg_render $(BUILD)/meg_offsets

.PHONY: all unit engine check clean stress render-check

all: unit engine

unit: $(UNIT_BINS)

engine: $(ENGINE_BINS)

$(BUILD):
	mkdir -p $(BUILD)

$(BUILD)/smoke: smoke.cpp $(LIBMU50) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ smoke.cpp $(LIBMU50)

$(BUILD)/meg_state: meg_state.cpp $(ROOT)/external/mu50/src/swp00_meg.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ meg_state.cpp $(ROOT)/external/mu50/src/swp00_meg.cpp

$(BUILD)/swp00_0277: swp00_0277.cpp $(ROOT)/external/mu50/src/swp00_0277.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ swp00_0277.cpp $(ROOT)/external/mu50/src/swp00_0277.cpp

$(BUILD)/keyon_test: keyon_test.cpp $(LIBMU50) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ keyon_test.cpp $(LIBMU50)

# EnvelopeShadow (Fix 1, libmu50::EnvelopeShadow): the core-2 envelope
# copy answers exactly what a directly-stepped Swp0277Core would
# answer at the read moment -- attack-start 0x3f, then sounding one
# block on, 2000 seeded random register sets, advance_all, reset.
# No ROMs, no MIDI fixtures.
$(BUILD)/envelope_shadow_test: envelope_shadow_test.cpp $(LIBMU50) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ envelope_shadow_test.cpp $(LIBMU50)

$(BUILD)/render_guards: render_guards.cpp $(LIBMU50) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ render_guards.cpp $(LIBMU50)

$(BUILD)/pr17110: pr17110.cpp $(ROOT)/external/mu50/src/swp00_0277.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(LIBINC) -o $@ pr17110.cpp $(ROOT)/external/mu50/src/swp00_0277.cpp

$(BUILD)/reg_scan: reg_scan.cpp $(ENGINE) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ reg_scan.cpp $(ENGINE)

$(BUILD)/xg_render: xg_render.cpp $(ENGINE) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ xg_render.cpp $(ENGINE)

$(BUILD)/meg_offsets: meg_offsets.cpp $(ENGINE) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ meg_offsets.cpp $(ENGINE)

# Output capture (src/outputcapture.cpp, the exact shipping code):
# ring + WAV header + start/stop state machine, no ROMs, ~6 s
# (one 5 s idle wait). CAPTURE_TEST_DISABLED=1 runs the disabled
# no-op path instead.
$(BUILD)/capture_test: capture_test.cpp $(ROOT)/src/outputcapture.cpp \
		stub-capture/fatfs/ff.h stub-capture/config.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(CAPTUREINC) -pthread -o $@ capture_test.cpp $(ROOT)/src/outputcapture.cpp

# MU50 Pi-side trace (src/mu50trace.cpp, the exact shipping code):
# rings + dump triggers + auto-stop, no ROMs, ~19 s (four 2 s
# cooldown waits + one 10 s auto-stop wait). The --disabled run
# covers the disabled no-op path instead.
$(BUILD)/trace_test: trace_test.cpp $(ROOT)/src/mu50trace.cpp \
		stub-capture/fatfs/ff.h stub-capture/config.h stub/circle/serial.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(CAPTUREINC) -pthread -o $@ trace_test.cpp $(ROOT)/src/mu50trace.cpp

# MU50 RAM-dump trigger (src/synth/mu50synth.cpp + the exact shipping
# src/mu50trace.cpp, no stub): the (ch-idx 1, pitch 59) note-on /
# note-off / panic requests the right snapshots with the right
# voice-28 flag values, in ramdump-only mode. Needs the MU50 ROMs
# like reg_scan. ~5 s.
RAMDUMP_ENGINE := $(ROOT)/src/synth/mu50synth.cpp \
          $(ROOT)/src/synth/mu50h8.cpp \
          $(LIBMU50) \
          $(ROOT)/tests/host/stub/ffdir.cpp \
          $(ROOT)/src/mu50trace.cpp

$(BUILD)/ramdump_test: ramdump_test.cpp $(RAMDUMP_ENGINE) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ ramdump_test.cpp $(RAMDUMP_ENGINE)

# MU50 note-on/note-off pair log (src/synth/mu50synth.cpp + the
# exact shipping src/mu50trace.cpp, no stub): every note-on logs a
# P ON line with the allocated voice, every note-off a P OFF line
# with the table lookup's voice and the release outcome, a released
# voice a P SILENT line, and a note-off with no matching voice a
# P OFF line with voice_found=-1 and release_issued=0, in
# pairs-only mode. Needs the MU50 ROMs like ramdump_test. ~25 s
# (10 s boot lead-in + up to 15 s waiting for the release decay).
$(BUILD)/pairs_test: pairs_test.cpp $(RAMDUMP_ENGINE) | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ pairs_test.cpp $(RAMDUMP_ENGINE)

# MU50 pair-log file output (src/mu50trace.cpp WritePairs + Drain,
# the exact shipping code): the P lines land in mu50-trace.log in
# the exact text formats, in pairs-only mode, no ROMs. ~1 s.
$(BUILD)/pairs_file_test: pairs_file_test.cpp $(ROOT)/src/mu50trace.cpp \
		stub-capture/fatfs/ff.h stub-capture/config.h stub/circle/serial.h | $(BUILD)
	$(CXX) $(CXXFLAGS) $(CAPTUREINC) -pthread -o $@ pairs_file_test.cpp $(ROOT)/src/mu50trace.cpp

# SCI receive interrupt re-raise (Fix 2, src/synth/mu50h8.cpp): two
# MIDI bytes arriving back-to-back are both delivered without waiting
# for a third byte; RXI is re-raised while bytes remain and cleared
# when the buffer empties. No CPU execution, no firmware ROM, no
# MIDI fixtures. Links mu50h8.cpp alone (it references no trace or
# synth symbols).
$(BUILD)/sci_test: sci_test.cpp $(ROOT)/src/synth/mu50h8.cpp | $(BUILD)
	$(CXX) $(CXXFLAGS) $(ENGINC) -pthread -o $@ sci_test.cpp $(ROOT)/src/synth/mu50h8.cpp

check: unit engine $(BUILD)/capture_test $(BUILD)/trace_test $(BUILD)/ramdump_test $(BUILD)/pairs_test $(BUILD)/pairs_file_test $(BUILD)/sci_test
	./$(BUILD)/smoke
	./$(BUILD)/meg_state
	./$(BUILD)/swp00_0277
	./$(BUILD)/keyon_test
	./$(BUILD)/envelope_shadow_test
	./$(BUILD)/sci_test
	./$(BUILD)/render_guards
	./$(BUILD)/pr17110
	./$(BUILD)/capture_test
	CAPTURE_TEST_DISABLED=1 ./$(BUILD)/capture_test
	./$(BUILD)/trace_test
	./$(BUILD)/trace_test --disabled
	./$(BUILD)/ramdump_test
	./$(BUILD)/pairs_test
	./$(BUILD)/pairs_file_test
	./$(BUILD)/pairs_file_test --disabled
	./$(BUILD)/reg_scan
	$(MAKE) render-check

# Render regression test: Musithm fixtures through xg_render, levels
# vs goldens (ch5-drone gate + full-mix bands + ch8/ch3 ratio).
# No MAME dependency; needs the MU50 ROMs like reg_scan. ~20 s.
render-check: $(BUILD)/xg_render
	python3 mu50_render_regress.py

clean:
	rm -rf $(BUILD)

# Stress: needs MIDI events files (not in the repo -- generate them
# with midi_to_events.py, see README.md). This target just prints the
# commands; run them once the events files exist. (The old
# single-vs-split bit-identical gate is gone: single-core was removed
# Dec 24, 2026, after the split render was proven bit-identical.)
stress:
	@echo 'See README.md "Tiny-queue stress". Example:'
	@echo '  ./build/xg_render e1m1_events.txt e1m1_split.pcm 100 1 10'
	@echo '  ./build/xg_render e1m1_events.txt e1m1_tiny.pcm 100 1 10 15'
	@echo '  python3 compare_raw.py e1m1_split.pcm e1m1_tiny.pcm'

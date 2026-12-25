// ramdump_test.cpp -- host test for the MU50 Pi-side RAM-dump
// trigger (src/synth/mu50synth.cpp DrainMidiStage / AdvanceH8
// calling CMU50Trace::SubmitRamDump, the exact shipping code).
//
// What it proves, without a Pi (the ROMs at SD:/roms/yamaha are
// read through the engine stub's FatFs, as in reg_scan; the trace
// slots are read back directly, so no SD write is needed):
//   * A (ch-idx 1, pitch 59) note-on requests a post-step snapshot
//     whose voice-28 record is (ch=2, pitch=59, flag=1) -- the
//     firmware sets the flag ~220 cycles after the key-on, and the
//     B3 lands on voice 28 after 28 held notes occupy voices 0-27.
//   * The matching note-off requests TWO snapshots: pre-step
//     (flag still 1, the scan has not run) and post-step (flag 0,
//     the scan found the voice and cleared it).
//   * A panic (CC123) requests a post-step snapshot.
//   * Nothing is dropped, and the ramdump works with the trace
//     itself off (ramdump-only mode).
//
// Run: ./build/ramdump_test  (~5 s)
// Exit 0 on pass, 1 on the first failed check.

#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>

#include "config.h"
#include "diaglog.h"
#include "mu50trace.h"
#include "synth/mu50synth.h"

static int g_nFailures = 0;

#define CHECK(cond, ...)                                                     \
	do {                                                                 \
		if (!(cond)) {                                                   \
			++g_nFailures;                                             \
			std::fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
			std::fprintf(stderr, __VA_ARGS__);                        \
			std::fprintf(stderr, "\n");                               \
		}                                                                \
	} while (0)

static float g_FloatBuf[1024 * 2];

static void RenderBlocks(CMU50Synth& Synth, int nBlocks)
{
	for (int i = 0; i < nBlocks; ++i)
		Synth.Render(g_FloatBuf, 512);
}

// The submitted dump's summary fields by index; prints the actual
// values on a mismatch so a wrong voice allocation is diagnosable.
static bool CheckSummary(u64 nIndex, u8 nWantReason, u8 nWantFlag,
                         const char* pWhat)
{
	u8 nReason = 0;
	u64 nCycle = 0;
	u8 nCh = 0, nPitch = 0, nFlag = 0;
	u32 nMask = 0;
	if (!CMU50Trace::Get().GetRamDumpSummary(nIndex, nReason, nCycle,
	                                         nCh, nPitch, nFlag, nMask))
	{
		CHECK(false, "%s: no dump %llu", pWhat,
		      static_cast<unsigned long long>(nIndex));
		return false;
	}
	CHECK(nReason == nWantReason, "%s: reason 0x%02x, want 0x%02x",
	      pWhat, nReason, nWantReason);
	CHECK(nCh == 2 && nPitch == 59, "%s: v28 ch=%u pitch=%u, want 2/59",
	      pWhat, nCh, nPitch);
	CHECK(nFlag == nWantFlag, "%s: v28flag=%u, want %u (mask=0x%08x cycle=%llu)",
	      pWhat, nFlag, nWantFlag, nMask,
	      static_cast<unsigned long long>(nCycle));
	return nReason == nWantReason && nFlag == nWantFlag;
}

int main()
{
	CConfig* pConfig = CConfig::Get();
	pConfig->MU50TraceEnabled = false;	// ramdump-only mode
	pConfig->MU50RamDumpEnabled = true;
	CMU50Trace& Trace = CMU50Trace::Get();
	Trace.Initialize();
	CHECK(Trace.IsRamDumpEnabled(), "ramdump enabled");
	CHECK(!Trace.IsEnabled(), "trace off (ramdump-only)");

	FILE* pLogFile = std::fopen("/dev/null", "w");
	CDiagLog::SetLogFile(pLogFile);

	CMU50Synth Synth(48000, 1.0f, TMU50Resampler::Cubic);
	if (!Synth.Initialize())
	{
		std::fprintf(stderr, "Initialize failed (need MU50 ROMs at SD:/roms/yamaha)\n");
		return 1;
	}

	// SWP worker thread (split mode): without it AdvanceH8 wedges
	// once the 16-slot publish queue fills.
	std::atomic<bool> bStop{ false };
	std::thread Worker([&] {
		while (!bStop.load(std::memory_order_acquire))
		{
			Synth.PCMTaskIteration();
			std::this_thread::yield();
		}
	});

	// Boot lead-in (10 s, xg_render's default): the firmware is
	// still booting right after Initialize(), and MIDI sent during
	// the boot is dropped (as on hardware). No notes are staged
	// until the firmware is up and SCI RX is enabled.
	RenderBlocks(Synth, (int)(10.0 * 48000.0 / 512.0));

	// 28 held notes (pitches 60-87, ch-idx 1) occupy voices 0-27,
	// so the B3 lands on voice 28. Rendered first, on their own:
	// 28 note-ons are 84 MIDI bytes, ~269k H8 cycles at 31250
	// baud, so the B3 staged with them would not reach the
	// firmware until ~10 blocks later (its post-step snapshot
	// would predate its key-on).
	for (int i = 0; i < 28; ++i)
		Synth.HandleMIDIShortMessage(0x91 | ((60 + i) << 8) | (100 << 16));
	RenderBlocks(Synth, 20);
	CHECK(Trace.GetRamDumps() == 0, "held notes: no dumps (got %llu)",
	      static_cast<unsigned long long>(Trace.GetRamDumps()));

	// B3 note-on (ch-idx 1, pitch 59): one post-step snapshot,
	// voice 28 active.
	Synth.HandleMIDIShortMessage(0x91 | (59 << 8) | (100 << 16));
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetRamDumps() == 1, "note-on: dumps (got %llu)",
	      static_cast<unsigned long long>(Trace.GetRamDumps()));
	CheckSummary(0, CMU50Trace::RamDumpNoteOn, 1, "note-on");

	// B3 note-off (0x81): pre-step (flag still 1) + post-step
	// (flag 0, the scan cleared it).
	Synth.HandleMIDIShortMessage(0x81 | (59 << 8) | (64 << 16));
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetRamDumps() == 3, "note-off: dumps (got %llu)",
	      static_cast<unsigned long long>(Trace.GetRamDumps()));
	CheckSummary(1, CMU50Trace::RamDumpNoteOffPre, 1, "noteoff-pre");
	CheckSummary(2, CMU50Trace::RamDumpNoteOffPost, 0, "noteoff-post");

	// Panic (CC123, ch-idx 1): one post-step snapshot.
	Synth.HandleMIDIShortMessage(0xB1 | (123 << 8) | (0 << 16));
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetRamDumps() == 4, "panic: dumps (got %llu)",
	      static_cast<unsigned long long>(Trace.GetRamDumps()));
	{
		u8 nReason = 0;
		u64 nCycle = 0;
		u8 nCh = 0, nPitch = 0, nFlag = 0;
		u32 nMask = 0;
		CHECK(Trace.GetRamDumpSummary(3, nReason, nCycle, nCh, nPitch, nFlag, nMask),
		      "panic: summary present");
		CHECK(nReason == CMU50Trace::RamDumpPanic, "panic: reason 0x%02x", nReason);
	}
	CHECK(Trace.GetRamDumpDropped() == 0, "dropped (got %llu)",
	      static_cast<unsigned long long>(Trace.GetRamDumpDropped()));

	bStop.store(true, std::memory_order_release);
	Worker.join();

	std::fprintf(stderr, g_nFailures == 0 ? "ramdump_test: PASS\n" : "ramdump_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

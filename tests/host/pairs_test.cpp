// pairs_test.cpp -- host test for the MU50 note-on/note-off pair
// log (src/synth/mu50synth.cpp DrainMidiStage / OnH8SwpWrite /
// AdvanceH8 calling CMU50Trace::LogPair, the exact shipping code).
//
// What it proves, without a Pi (the ROMs at SD:/roms/yamaha are
// read through the engine stub's FatFs, as in ramdump_test; the
// pair entries are read back directly, so no SD write is needed):
//   * A note-on logs a P ON line with the voice the firmware
//     allocated (the first note after boot lands on voice 0).
//   * The matching note-off logs a P OFF line with the table
//     lookup's voice (voice_found=0) and release_issued=1, and
//     the release cycle follows the note-off cycle.
//   * The released voice logs a P SILENT line once its envelope
//     reaches DECAY_DONE at max attenuation.
//   * A note-off for a (ch,pitch) with no matching voice logs a
//     P OFF line with voice_found=-1 and release_issued=0 (the
//     lost-release case), and no SILENT line follows it.
//   * Every ON has a matching OFF (complete pairing), nothing is
//     dropped, and the pair log works with the trace itself off
//     (pairs-only mode).
//
// Run: ./build/pairs_test  (~20 s: 10 s boot lead-in + up to 15 s
//        waiting for the released voice to decay to silence)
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

// One pair-log entry by index; prints the actual values on a
// mismatch so a wrong voice or a missing release is diagnosable.
static bool ReadPair(u64 nIndex, u8& nKind, u64& nCycle, u8& nChan,
                     u8& nPitch, u8& nVel, s8& nVoice,
                     u8& bReleaseIssued, u64& nReleaseCycle, const char* pWhat)
{
	if (!CMU50Trace::Get().GetPairEntry(nIndex, nKind, nCycle, nChan,
	                                    nPitch, nVel, nVoice,
	                                    bReleaseIssued, nReleaseCycle))
	{
		CHECK(false, "%s: no pair entry %llu", pWhat,
		      static_cast<unsigned long long>(nIndex));
		return false;
	}
	return true;
}

int main()
{
	CConfig* pConfig = CConfig::Get();
	pConfig->MU50TraceEnabled = false;	// pairs-only mode
	pConfig->MU50RamDumpEnabled = false;
	pConfig->MU50PairsEnabled = true;
	CMU50Trace& Trace = CMU50Trace::Get();
	Trace.Initialize();
	CHECK(Trace.IsPairsEnabled(), "pairs enabled");
	CHECK(!Trace.IsEnabled(), "trace off (pairs-only)");
	CHECK(!Trace.IsRamDumpEnabled(), "ramdump off (pairs-only)");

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
	CHECK(Trace.GetPairsLogged() == 0, "boot: no pairs (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));

	// Note-on (ch-idx 1, pitch 60, vel 100): the first note after
	// boot lands on voice 0 (lowest free voice).
	Synth.HandleMIDIShortMessage(0x91 | (60 << 8) | (100 << 16));
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetPairsLogged() == 1, "note-on: pairs (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));
	u64 nOnCycle = 0;
	{
		u8 nKind = 0, nChan = 0, nPitch = 0, nVel = 0, bRel = 0;
		u64 nCycle = 0, nRelCycle = 0;
		s8 nVoice = -1;
		if (ReadPair(0, nKind, nCycle, nChan, nPitch, nVel, nVoice,
		             bRel, nRelCycle, "note-on"))
		{
			CHECK(nKind == CMU50Trace::PairOn, "note-on: kind %u, want ON", nKind);
			CHECK(nChan == 1 && nPitch == 60, "note-on: ch=%u pitch=%u, want 1/60",
			      nChan, nPitch);
			CHECK(nVel == 100, "note-on: vel=%u, want 100", nVel);
			CHECK(nVoice == 0, "note-on: voice=%d, want 0", static_cast<int>(nVoice));
			nOnCycle = nCycle;
		}
	}

	// Note-off (ch-idx 1, pitch 60): the table lookup finds
	// voice 0 and a release follows.
	Synth.HandleMIDIShortMessage(0x81 | (60 << 8) | (64 << 16));
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetPairsLogged() == 2, "note-off: pairs (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));
	u64 nOffCycle = 0;
	{
		u8 nKind = 0, nChan = 0, nPitch = 0, nVel = 0, bRel = 0;
		u64 nCycle = 0, nRelCycle = 0;
		s8 nVoice = -1;
		if (ReadPair(1, nKind, nCycle, nChan, nPitch, nVel, nVoice,
		             bRel, nRelCycle, "note-off"))
		{
			CHECK(nKind == CMU50Trace::PairOff, "note-off: kind %u, want OFF", nKind);
			CHECK(nChan == 1 && nPitch == 60, "note-off: ch=%u pitch=%u, want 1/60",
			      nChan, nPitch);
			CHECK(nVoice == 0, "note-off: voice_found=%d, want 0", static_cast<int>(nVoice));
			CHECK(bRel == 1, "note-off: release_issued=%u, want 1", bRel);
			CHECK(nRelCycle > nCycle, "note-off: release cycle %llu not after off %llu",
			      static_cast<unsigned long long>(nRelCycle),
			      static_cast<unsigned long long>(nCycle));
			CHECK(nRelCycle - nCycle < CMU50Synth::PairWindowCycles,
			      "note-off: release %llu cycles after off, past the window",
			      static_cast<unsigned long long>(nRelCycle - nCycle));
			CHECK(nCycle > nOnCycle, "note-off: cycle %llu not after on %llu",
			      static_cast<unsigned long long>(nCycle),
			      static_cast<unsigned long long>(nOnCycle));
			nOffCycle = nCycle;
		}
	}

	// The released voice decays to silence: poll for the SILENT
	// line for up to 15 s of rendering (the release decay from a
	// loud level takes a few seconds at the firmware's decay
	// speed). The SILENT line's voice/ch/pitch must match the
	// note that was released.
	bool bSilent = false;
	for (int nSec = 0; nSec < 15 && !bSilent; ++nSec)
	{
		RenderBlocks(Synth, (int)(1.0 * 48000.0 / 512.0));
		if (Trace.GetPairsLogged() >= 3)
		{
			u8 nKind = 0, nChan = 0, nPitch = 0, nVel = 0, bRel = 0;
			u64 nCycle = 0, nRelCycle = 0;
			s8 nVoice = -1;
			if (ReadPair(2, nKind, nCycle, nChan, nPitch, nVel, nVoice,
			             bRel, nRelCycle, "silent"))
			{
				CHECK(nKind == CMU50Trace::PairSilent, "silent: kind %u, want SILENT", nKind);
				CHECK(nVoice == 0, "silent: voice=%d, want 0", static_cast<int>(nVoice));
				CHECK(nChan == 1 && nPitch == 60, "silent: ch=%u pitch=%u, want 1/60",
				      nChan, nPitch);
				CHECK(nCycle > nOffCycle, "silent: cycle %llu not after off %llu",
				      static_cast<unsigned long long>(nCycle),
				      static_cast<unsigned long long>(nOffCycle));
				bSilent = (nKind == CMU50Trace::PairSilent && nVoice == 0 &&
				           nChan == 1 && nPitch == 60);
			}
		}
	}
	CHECK(bSilent, "silent: no SILENT line within 15 s (pairs=%llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));

	// Note-off for a (ch,pitch) with no matching voice (pitch 61
	// was never keyed on): the table lookup finds nothing and no
	// release follows -- the lost-release case, recorded as
	// voice_found=-1, release_issued=0.
	Synth.HandleMIDIShortMessage(0x81 | (61 << 8) | (64 << 16));
	// The OFF is emitted when the release window (50 ms) expires,
	// so render past it (20 blocks ~58 ms) before checking.
	RenderBlocks(Synth, 20);
	CHECK(Trace.GetPairsLogged() == 4, "stray off: pairs (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));
	{
		u8 nKind = 0, nChan = 0, nPitch = 0, nVel = 0, bRel = 0;
		u64 nCycle = 0, nRelCycle = 0;
		s8 nVoice = -1;
		if (ReadPair(3, nKind, nCycle, nChan, nPitch, nVel, nVoice,
		             bRel, nRelCycle, "stray off"))
		{
			CHECK(nKind == CMU50Trace::PairOff, "stray off: kind %u, want OFF", nKind);
			CHECK(nChan == 1 && nPitch == 61, "stray off: ch=%u pitch=%u, want 1/61",
			      nChan, nPitch);
			CHECK(nVoice == -1, "stray off: voice_found=%d, want -1", static_cast<int>(nVoice));
			CHECK(bRel == 0, "stray off: release_issued=%u, want 0", bRel);
			CHECK(nRelCycle == 0, "stray off: release_cycle=%llu, want 0",
			      static_cast<unsigned long long>(nRelCycle));
		}
	}
	// No SILENT line follows the stray note-off (no voice was
	// released for it).
	RenderBlocks(Synth, 5);
	CHECK(Trace.GetPairsLogged() == 4, "stray off: no SILENT (pairs=%llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));

	CHECK(Trace.GetPairsDropped() == 0, "pairs dropped (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsDropped()));
	CHECK(Synth.GetPairPendingDropped() == 0, "pending dropped (got %llu)",
	      static_cast<unsigned long long>(Synth.GetPairPendingDropped()));

	bStop.store(true, std::memory_order_release);
	Worker.join();

	std::fprintf(stderr, g_nFailures == 0 ? "pairs_test: PASS\n" : "pairs_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

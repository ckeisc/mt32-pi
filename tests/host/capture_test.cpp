// capture_test.cpp -- host test for the MU50 output capture
// (src/outputcapture.cpp, the exact shipping code, compiled against
// the stub-capture shims: write-capable FatFs over stdio, a
// settable CConfig, and the shared Circle stubs).
//
// What it proves, without a Pi:
//   * No file is created before the first note-on, and a non-note-on
//     message (CC) does not start a capture.
//   * Start returns Started and creates SD:/mu50-capture.wav with a
//     placeholder header; pushed post-limiter floats land in the
//     file as s16 stereo, sample-exact, including the reversed-
//     stereo swap.
//   * The idle stop needs BOTH 5 s without MIDI activity AND a
//     quiescent H8: Drain(false) after 5 s does not close the
//     file; Drain(true) does, returning Saved with the length in
//     whole seconds, and the WAV header is patched (RIFF/data
//     sizes, 48 kHz stereo s16).
//   * A full ring drops frames (counted) instead of blocking, and
//     the file still holds exactly the ring's capacity.
//   * A loop-restart note-on after RequestStop re-arms the capture
//     (continues the same file); a new note-on after a save
//     overwrites the file.
//   * Disabled mode (CAPTURE_TEST_DISABLED=1) is a complete no-op.
//
// Run: ./build/capture_test [--disabled]  (~6 s: one 5 s idle wait)
// Exit 0 on pass, 1 on the first failed check.

// mkdtemp/setenv need _DEFAULT_SOURCE under -std=c++17 (strict ANSI).
#define _DEFAULT_SOURCE 1

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "config.h"
#include "outputcapture.h"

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

static std::string g_TmpDir;

static std::string WavPath()
{
	return g_TmpDir + "/mu50-capture.wav";
}

static bool FileExists()
{
	FILE* f = std::fopen(WavPath().c_str(), "rb");
	if (f)
		std::fclose(f);
	return f != nullptr;
}

static std::vector<u8> ReadFile()
{
	std::vector<u8> Data;
	FILE* f = std::fopen(WavPath().c_str(), "rb");
	if (!f)
		return Data;
	std::fseek(f, 0, SEEK_END);
	const long nSize = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	Data.resize(static_cast<size_t>(nSize));
	if (nSize > 0)
	{
		const size_t nRead = std::fread(Data.data(), 1, Data.size(), f);
		(void) nRead;
	}
	std::fclose(f);
	return Data;
}

static u32 ReadU32(const std::vector<u8>& Data, size_t nOff)
{
	u32 nValue = 0;
	std::memcpy(&nValue, Data.data() + nOff, 4);
	return nValue;
}

static u16 ReadU16(const std::vector<u8>& Data, size_t nOff)
{
	u16 nValue = 0;
	std::memcpy(&nValue, Data.data() + nOff, 2);
	return nValue;
}

// Deterministic test pattern for frame i of a capture: L ramps,
// R is its mirror (so the stereo swap is detectable).
static void PatternFrame(size_t i, float& fL, float& fR)
{
	const int n = static_cast<int>((i * 7) % 32768) - 16384;
	fL = static_cast<float>(n) / 32768.0f;
	fR = -fL;
}

static s16 ExpectedS16(float f)
{
	if (f > 1.0f)
		f = 1.0f;
	else if (f < -1.0f)
		f = -1.0f;
	return static_cast<s16>(f * 32767.0f);
}

// Push nFrames of the pattern starting at frame nStart, in
// AudioTask-sized calls, draining after each call (the UITask
// rhythm). Returns the frames accepted.
static size_t PushPattern(COutputCapture& Capture, size_t nStart, size_t nFrames,
                          bool bReversedStereo)
{
	size_t nAccepted = 0;
	const size_t nCallFrames = 512;
	std::vector<float> FloatBuf(nCallFrames * 2);
	while (nAccepted < nFrames)
	{
		const size_t nBlock = nFrames - nAccepted < nCallFrames
		                      ? nFrames - nAccepted : nCallFrames;
		for (size_t i = 0; i < nBlock; ++i)
		{
			float fL = 0.0f, fR = 0.0f;
			PatternFrame(nStart + nAccepted + i, fL, fR);
			FloatBuf[i * 2] = fL;
			FloatBuf[i * 2 + 1] = fR;
		}
		const size_t nPushed = Capture.PushFrames(FloatBuf.data(), nBlock, bReversedStereo);
		CHECK(nPushed == nBlock, "push short: %zu of %zu", nPushed, nBlock);
		nAccepted += nPushed;
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::None,
		      "unexpected drain event %d during push", static_cast<int>(Outcome.Event));
		if (nPushed != nBlock)
			break;
	}
	return nAccepted;
}

static void CheckWavSamples(const std::vector<u8>& Wav, size_t nFirstFrame, size_t nFrames,
                            bool bSwapped)
{
	for (size_t k = 0; k < nFrames; ++k)
	{
		const size_t i = nFirstFrame + k;
		float fL = 0.0f, fR = 0.0f;
		PatternFrame(i, fL, fR);
		const s16 nWantL = ExpectedS16(bSwapped ? fR : fL);
		const s16 nWantR = ExpectedS16(bSwapped ? fL : fR);
		const size_t nOff = 44 + i * 4;
		s16 nGotL = 0, nGotR = 0;
		std::memcpy(&nGotL, Wav.data() + nOff, 2);
		std::memcpy(&nGotR, Wav.data() + nOff + 2, 2);
		if (nGotL != nWantL || nGotR != nWantR)
		{
			CHECK(false, "frame %zu: got (%d,%d) want (%d,%d)",
			      i, nGotL, nGotR, nWantL, nWantR);
			return;
		}
	}
}

static void CheckWavHeader(const std::vector<u8>& Wav, u32 nWantDataBytes)
{
	CHECK(Wav.size() == 44 + nWantDataBytes, "wav size %zu want %u",
	      Wav.size(), 44 + nWantDataBytes);
	if (Wav.size() < 44)
		return;
	CHECK(std::memcmp(Wav.data(), "RIFF", 4) == 0, "missing RIFF");
	CHECK(ReadU32(Wav, 4) == 36 + nWantDataBytes, "riff size %u", ReadU32(Wav, 4));
	CHECK(std::memcmp(Wav.data() + 8, "WAVE", 4) == 0, "missing WAVE");
	CHECK(std::memcmp(Wav.data() + 12, "fmt ", 4) == 0, "missing fmt");
	CHECK(ReadU32(Wav, 16) == 16, "fmt size %u", ReadU32(Wav, 16));
	CHECK(ReadU16(Wav, 20) == 1, "audio format %u", ReadU16(Wav, 20));
	CHECK(ReadU16(Wav, 22) == 2, "channels %u", ReadU16(Wav, 22));
	CHECK(ReadU32(Wav, 24) == 48000, "sample rate %u", ReadU32(Wav, 24));
	CHECK(ReadU32(Wav, 28) == 192000, "byte rate %u", ReadU32(Wav, 28));
	CHECK(ReadU16(Wav, 32) == 4, "block align %u", ReadU16(Wav, 32));
	CHECK(ReadU16(Wav, 34) == 16, "bits %u", ReadU16(Wav, 34));
	CHECK(std::memcmp(Wav.data() + 36, "data", 4) == 0, "missing data");
	CHECK(ReadU32(Wav, 40) == nWantDataBytes, "data size %u", ReadU32(Wav, 40));
}

int main(int argc, char** argv)
{
	(void) argc;
	(void) argv;

	char Tmpl[] = "/tmp/capture_test_XXXXXX";
	if (mkdtemp(Tmpl) == nullptr)
	{
		std::fprintf(stderr, "mkdtemp failed\n");
		return 1;
	}
	g_TmpDir = Tmpl;
	setenv("MU50_CAPTURE_TEST_DIR", g_TmpDir.c_str(), 1);

	CConfig* pConfig = CConfig::Get();
	COutputCapture& Capture = COutputCapture::Get();

	// Disabled mode: complete no-op, no file.
	if (std::getenv("CAPTURE_TEST_DISABLED") != nullptr)
	{
		pConfig->OutputCaptureEnabled = false;
		Capture.Initialize();
		CHECK(!Capture.IsEnabled(), "disabled: IsEnabled");
		Capture.NoteActivity(true);
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::None, "disabled: drain event");
		CHECK(Capture.PushFrames(nullptr, 0, false) == 0, "disabled: push");
		CHECK(!FileExists(), "disabled: file created");
		std::fprintf(stderr, g_nFailures == 0 ? "capture_test: PASS (disabled)\n"
		                                      : "capture_test: FAIL\n");
		return g_nFailures == 0 ? 0 : 1;
	}

	pConfig->OutputCaptureEnabled = true;
	pConfig->AudioSampleRate = 48000;
	Capture.Initialize();
	CHECK(Capture.IsEnabled(), "not enabled after Initialize");

	// No file before the first note-on; a CC does not start one.
	CHECK(Capture.PushFrames(nullptr, 0, false) == 0, "push before start");
	CHECK(!FileExists(), "file exists before note-on");
	Capture.NoteActivity(false);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "CC started a capture");
	CHECK(!FileExists(), "file exists after CC");

	// Note-on starts the capture; the file opens with a
	// placeholder header (data size 0).
	Capture.NoteActivity(true);
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Started,
		      "start event %d", static_cast<int>(Outcome.Event));
	}
	CHECK(FileExists(), "no file after start");
	{
		const std::vector<u8> Head = ReadFile();
		CHECK(Head.size() == 44, "placeholder size %zu", Head.size());
		if (Head.size() == 44)
			CHECK(ReadU32(Head, 40) == 0, "placeholder data size %u", ReadU32(Head, 40));
	}

	// 2 s normal + 0.5 s reversed-stereo, drained as we go.
	const size_t nNormalFrames = 2 * 48000;
	const size_t nSwappedFrames = 48000 / 2;
	CHECK(PushPattern(Capture, 0, nNormalFrames, false) == nNormalFrames,
	      "normal push short");
	CHECK(Capture.GetDroppedFrames() == 0, "drops during normal push");
	CHECK(PushPattern(Capture, nNormalFrames, nSwappedFrames, true) == nSwappedFrames,
	      "swapped push short");
	const size_t nTotalFrames = nNormalFrames + nSwappedFrames;

	// The idle stop needs BOTH conditions: after 5 s without
	// activity, a non-quiescent H8 must not close the file.
	std::this_thread::sleep_for(std::chrono::milliseconds(5100));
	CHECK(Capture.Drain(false).Event == COutputCapture::TDrainEvent::None,
	      "non-quiescent drain closed the file");
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "save event %d", static_cast<int>(Outcome.Event));
		CHECK(Outcome.nSeconds == 2, "saved seconds %u", Outcome.nSeconds);
	}
	CHECK(Capture.GetRecordedFrames() == nTotalFrames, "recorded %llu",
	      static_cast<unsigned long long>(Capture.GetRecordedFrames()));

	// The saved WAV: header patched, samples exact.
	{
		const std::vector<u8> Wav = ReadFile();
		CheckWavHeader(Wav, static_cast<u32>(nTotalFrames * 4));
		if (Wav.size() == 44 + nTotalFrames * 4)
		{
			CheckWavSamples(Wav, 0, 100, false);
			CheckWavSamples(Wav, nNormalFrames / 2, 100, false);
			CheckWavSamples(Wav, nNormalFrames - 100, 100, false);
			CheckWavSamples(Wav, nNormalFrames, 100, true);
			CheckWavSamples(Wav, nTotalFrames - 100, 100, true);
		}
	}

	// Full ring: 6 s pushed with no Drain must drop frames
	// (counted) instead of blocking, and the file still holds
	// exactly the ring's capacity (1024 chunks x 256 frames).
	Capture.NoteActivity(true);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::Started,
	      "drop-test start event");
	{
		const size_t nSixSeconds = 6 * 48000;
		size_t nAccepted = 0;
		size_t nAttempted = 0;
		std::vector<float> FloatBuf(512 * 2);
		// Loop on ATTEMPTED frames, not accepted: once the ring
		// is full PushFrames returns 0, and a loop on nAccepted
		// would spin forever. Every call still counts its
		// dropped frames, so the drop total stays exact.
		while (nAttempted < nSixSeconds)
		{
			const size_t nBlock = nSixSeconds - nAttempted < 512
			                      ? nSixSeconds - nAttempted : 512;
			for (size_t i = 0; i < nBlock; ++i)
			{
				float fL = 0.0f, fR = 0.0f;
				PatternFrame(nAttempted + i, fL, fR);
				FloatBuf[i * 2] = fL;
				FloatBuf[i * 2 + 1] = fR;
			}
			nAccepted += Capture.PushFrames(FloatBuf.data(), nBlock, false);
			nAttempted += nBlock;
		}
		const u64 nDropped = Capture.GetDroppedFrames();
		CHECK(nAccepted == 1024u * 256u, "ring accepted %zu", nAccepted);
		CHECK(nDropped == nSixSeconds - 1024u * 256u, "ring dropped %llu",
		      static_cast<unsigned long long>(nDropped));
	}
	Capture.RequestStop();
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "drop-test save event %d", static_cast<int>(Outcome.Event));
		CHECK(Outcome.nSeconds == 5, "drop-test seconds %u", Outcome.nSeconds);
	}
	{
		const std::vector<u8> Wav = ReadFile();
		CheckWavHeader(Wav, static_cast<u32>(1024u * 256u * 4));
	}

	// Loop restart: a note-on after RequestStop re-arms the
	// capture instead of closing the file.
	Capture.NoteActivity(true);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::Started,
	      "rearm start event");
	CHECK(PushPattern(Capture, 0, 12000, false) == 12000, "rearm push 1 short");
	Capture.RequestStop();
	Capture.NoteActivity(true);	// loop restart inside the window
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "re-armed capture closed anyway");
	CHECK(PushPattern(Capture, 12000, 12000, false) == 12000, "rearm push 2 short");
	Capture.RequestStop();
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "rearm save event %d", static_cast<int>(Outcome.Event));
	}
	CHECK(Capture.GetRecordedFrames() == 24000, "rearm recorded %llu",
	      static_cast<unsigned long long>(Capture.GetRecordedFrames()));

	// A new note-on after a save overwrites the file.
	Capture.NoteActivity(true);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::Started,
	      "overwrite start event");
	CHECK(PushPattern(Capture, 0, 12000, false) == 12000, "overwrite push short");
	Capture.RequestStop();
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::Saved,
	      "overwrite save event");
	{
		const std::vector<u8> Wav = ReadFile();
		CheckWavHeader(Wav, static_cast<u32>(12000 * 4));
	}

	// Clean up the temp dir.
	std::remove(WavPath().c_str());
	rmdir(g_TmpDir.c_str());

	std::fprintf(stderr, g_nFailures == 0 ? "capture_test: PASS\n" : "capture_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

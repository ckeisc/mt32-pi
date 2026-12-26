// capture_test.cpp -- host test for the MU50 output capture
// (src/outputcapture.cpp, the exact shipping code, compiled against
// the stub-capture shims: write-capable FatFs over stdio, a
// settable CConfig, and the shared Circle stubs).
//
// What it proves, without a Pi:
//   * No file is created before the first note-on, and a non-note-on
//     message (CC) does not start a capture.
//   * Start returns Started and creates a numbered file
//     (SD:/mu50-capture_0.wav, _1.wav, ...) with a placeholder
//     header; pushed post-limiter floats land in the file as s16
//     stereo, sample-exact, including the reversed-stereo swap.
//   * Numbering: two consecutive recordings produce two different
//     numbered files, and the first file's contents are intact
//     (never overwritten, including across a simulated reboot).
//   * The idle stop needs 5 s without MIDI activity AND 0.5 s of
//     silent audio AND a quiescent H8: Drain(false) after 5 s does
//     not close the file; Drain(true) does, returning Saved with
//     the length in whole seconds, and the WAV header is patched
//     (RIFF/data sizes, 48 kHz stereo s16).
//   * A held/loud note keeps the recording going past 5 s; it
//     stops once the audio goes silent. A note that never goes
//     silent is stopped by the 60 s hard cap.
//   * Pre-roll: the note attack pushed while the file is opening
//     (state StartRequested) is present at the start of the file.
//   * The WAV header is re-patched once a second while recording,
//     so the file is valid (correct data size) mid-recording, not
//     just after close -- a power loss leaves a playable file.
//   * A note arriving just before Drain prevents the stop (the
//     idle-check race: the post-CAS timestamp re-read cancels a
//     stop decided on a stale timestamp). A concurrent note/drain
//     stress run does not spuriously stop the capture.
//   * The 32-bit microsecond clock wrap (every 71.6 min) does not
//     spuriously stop a recording: the idle stop works correctly
//     across the wrap.
//   * A full ring drops frames (counted) instead of blocking, and
//     the file still holds exactly the ring's capacity.
//   * A loop-restart note-on after RequestStop re-arms the capture
//     (continues the same file).
//   * After a simulated SD error (write or open), the file is
//     closed, capture is off (IsFailed, no new recording starts),
//     and after a simulated reboot (ResetForTest) a new recording
//     starts cleanly in a new numbered file with no old audio
//     leaking in.
//   * Disabled mode (CAPTURE_TEST_DISABLED=1) is a complete no-op.
//
// Time is controlled, not slept: the stub clock has a test offset
// hook (CTimer::SetTestTickOffset), so the 5 s / 60 s waits and the
// clock-wrap placement are instant. The test runs in ~1 s.
//
// Run: ./build/capture_test [--disabled]
// Exit 0 on pass, 1 on the first failed check.

// mkdtemp/setenv need _DEFAULT_SOURCE under -std=c++17 (strict ANSI).
#define _DEFAULT_SOURCE 1

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include <circle/timer.h>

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

// --- Stub-clock time control (no real sleeps) -----------------------
// Advance the stub clock by nUs microseconds (instantly).
static void AdvanceTime(u64 nUs)
{
	CTimer::Get()->SetTestTickOffset(CTimer::Get()->GetTestTickOffset() +
	                                 static_cast<std::int64_t>(nUs));
}

// Place the stub clock at an absolute tick value (for the wrap test).
static void SetTime(u64 nTick)
{
	const std::int64_t nTarget = static_cast<std::int64_t>(nTick);
	const std::int64_t nNow = static_cast<std::int64_t>(CTimer::Get()->GetClockTicks());
	CTimer::Get()->SetTestTickOffset(CTimer::Get()->GetTestTickOffset() + (nTarget - nNow));
}

// --- Numbered capture files -----------------------------------------
static std::string WavPathFor(unsigned n)
{
	return g_TmpDir + "/mu50-capture_" + std::to_string(n) + ".wav";
}

// Sorted numbers of the mu50-capture_<N>.wav files in the temp dir.
static std::vector<unsigned> ListCaptureNumbers()
{
	std::vector<unsigned> Numbers;
	DIR* pDir = opendir(g_TmpDir.c_str());
	if (!pDir)
		return Numbers;
	for (dirent* pEntry = readdir(pDir); pEntry != nullptr; pEntry = readdir(pDir))
	{
		unsigned nNum = 0;
		char cTail = '\0';
		if (std::sscanf(pEntry->d_name, "mu50-capture_%u.wav%c", &nNum, &cTail) == 1)
			Numbers.push_back(nNum);
	}
	closedir(pDir);
	std::sort(Numbers.begin(), Numbers.end());
	return Numbers;
}

static bool FileExistsPath(const std::string& Path)
{
	FILE* f = std::fopen(Path.c_str(), "rb");
	if (f)
		std::fclose(f);
	return f != nullptr;
}

static std::vector<u8> ReadFilePath(const std::string& Path)
{
	std::vector<u8> Data;
	FILE* f = std::fopen(Path.c_str(), "rb");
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

static long FileSizePath(const std::string& Path)
{
	FILE* f = std::fopen(Path.c_str(), "rb");
	if (!f)
		return -1;
	std::fseek(f, 0, SEEK_END);
	const long nSize = std::ftell(f);
	std::fclose(f);
	return nSize;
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
// rhythm) and expecting no drain event. Returns the frames accepted.
static size_t PushPattern(COutputCapture& Capture, size_t nStart, size_t nFrames,
                          bool bReversedStereo, bool bDrain = true)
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
		if (bDrain)
		{
			const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
			CHECK(Outcome.Event == COutputCapture::TDrainEvent::None,
			      "unexpected drain event %d during push", static_cast<int>(Outcome.Event));
		}
		if (nPushed != nBlock)
			break;
	}
	return nAccepted;
}

// Push nFrames of a constant s16 value (as float), in
// AudioTask-sized calls, without draining (the caller drains
// explicitly). Value 0 is silence (peak 0 < threshold); 10000 is
// loud (peak 10000 >= threshold). Returns the frames accepted.
static size_t PushConstant(COutputCapture& Capture, s16 nValue, size_t nFrames)
{
	size_t nAccepted = 0;
	const size_t nCallFrames = 512;
	const float fValue = static_cast<float>(nValue) / 32767.0f;
	std::vector<float> FloatBuf(nCallFrames * 2, fValue);
	while (nAccepted < nFrames)
	{
		const size_t nBlock = nFrames - nAccepted < nCallFrames
		                      ? nFrames - nAccepted : nCallFrames;
		const size_t nPushed = Capture.PushFrames(FloatBuf.data(), nBlock, false);
		CHECK(nPushed == nBlock, "constant push short: %zu of %zu", nPushed, nBlock);
		nAccepted += nPushed;
		if (nPushed != nBlock)
			break;
	}
	return nAccepted;
}

// File positions [nFileFirst, nFileFirst+nFrames) must hold the
// pattern frames [nPatternFirst, nPatternFirst+nFrames). Used when
// the pushed pattern does not start at frame 0 of the file.
static void CheckWavSamplesAt(const std::vector<u8>& Wav, size_t nFileFirst, size_t nPatternFirst,
                              size_t nFrames, bool bSwapped)
{
	for (size_t k = 0; k < nFrames; ++k)
	{
		const size_t nFileFrame = nFileFirst + k;
		const size_t i = nPatternFirst + k;
		float fL = 0.0f, fR = 0.0f;
		PatternFrame(i, fL, fR);
		const s16 nWantL = ExpectedS16(bSwapped ? fR : fL);
		const s16 nWantR = ExpectedS16(bSwapped ? fL : fR);
		const size_t nOff = 44 + nFileFrame * 4;
		s16 nGotL = 0, nGotR = 0;
		std::memcpy(&nGotL, Wav.data() + nOff, 2);
		std::memcpy(&nGotR, Wav.data() + nOff + 2, 2);
		if (nGotL != nWantL || nGotR != nWantR)
		{
			CHECK(false, "file frame %zu (pattern %zu): got (%d,%d) want (%d,%d)",
			      nFileFrame, i, nGotL, nGotR, nWantL, nWantR);
			return;
		}
	}
}

static void CheckWavSamples(const std::vector<u8>& Wav, size_t nFirstFrame, size_t nFrames,
                            bool bSwapped)
{
	CheckWavSamplesAt(Wav, nFirstFrame, nFirstFrame, nFrames, bSwapped);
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

// Start a capture and check the Started event; returns the new
// file's number (the highest numbered file afterwards).
static unsigned StartCapture(COutputCapture& Capture)
{
	Capture.NoteActivity(true);
	const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
	CHECK(Outcome.Event == COutputCapture::TDrainEvent::Started,
	      "start event %d", static_cast<int>(Outcome.Event));
	const std::vector<unsigned> Numbers = ListCaptureNumbers();
	CHECK(!Numbers.empty(), "no capture file after start");
	return Numbers.empty() ? 0 : Numbers.back();
}

// Stop a capture (RequestStop + Drain) and check the Saved event.
static void SaveCapture(COutputCapture& Capture, u32 nWantSeconds)
{
	Capture.RequestStop();
	const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
	CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
	      "save event %d", static_cast<int>(Outcome.Event));
	if (Outcome.Event == COutputCapture::TDrainEvent::Saved)
		CHECK(Outcome.nSeconds == nWantSeconds, "saved seconds %u want %u",
		      Outcome.nSeconds, nWantSeconds);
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
		CHECK(ListCaptureNumbers().empty(), "disabled: file created");
		std::fprintf(stderr, g_nFailures == 0 ? "capture_test: PASS (disabled)\n"
		                                      : "capture_test: FAIL\n");
		return g_nFailures == 0 ? 0 : 1;
	}

	pConfig->OutputCaptureEnabled = true;
	pConfig->AudioSampleRate = 48000;
	Capture.Initialize();
	CHECK(Capture.IsEnabled(), "not enabled after Initialize");
	CHECK(!Capture.IsFailed(), "failed after Initialize");

	// --- Basic: no file before the first note-on -------------------
	CHECK(Capture.PushFrames(nullptr, 0, false) == 0, "push before start");
	CHECK(ListCaptureNumbers().empty(), "file exists before note-on");
	Capture.NoteActivity(false);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "CC started a capture");
	CHECK(ListCaptureNumbers().empty(), "file exists after CC");

	// Note-on starts the capture; the file opens with a
	// placeholder header (data size 0). First file is _0.
	const unsigned nFile0 = StartCapture(Capture);
	CHECK(nFile0 == 0, "first file number %u", nFile0);
	CHECK(FileExistsPath(WavPathFor(0)), "no file after start");
	{
		const std::vector<u8> Head = ReadFilePath(WavPathFor(0));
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

	// The idle stop needs the MIDI idle AND the silence AND a
	// quiescent H8: after 5 s without activity, a non-quiescent
	// H8 must not close the file. (Time is jumped, not slept;
	// the audio went silent when the pushes stopped, so the
	// silence condition is met too.)
	AdvanceTime(5100000);
	CHECK(Capture.Drain(false).Event == COutputCapture::TDrainEvent::None,
	      "non-quiescent drain closed the file");
	SaveCapture(Capture, 2);
	CHECK(Capture.GetRecordedFrames() == nTotalFrames, "recorded %llu",
	      static_cast<unsigned long long>(Capture.GetRecordedFrames()));

	// The saved WAV: header patched, samples exact.
	std::vector<u8> SavedFile0;
	{
		const std::vector<u8> Wav = ReadFilePath(WavPathFor(0));
		CheckWavHeader(Wav, static_cast<u32>(nTotalFrames * 4));
		if (Wav.size() == 44 + nTotalFrames * 4)
		{
			CheckWavSamples(Wav, 0, 100, false);
			CheckWavSamples(Wav, nNormalFrames / 2, 100, false);
			CheckWavSamples(Wav, nNormalFrames - 100, 100, false);
			CheckWavSamples(Wav, nNormalFrames, 100, true);
			CheckWavSamples(Wav, nTotalFrames - 100, 100, true);
		}
		SavedFile0 = Wav;
	}

	// --- (a) Numbering: a second recording is a new file ---------
	// and the first file is intact (never overwritten).
	const unsigned nFile1 = StartCapture(Capture);
	CHECK(nFile1 == 1, "second file number %u", nFile1);
	CHECK(FileExistsPath(WavPathFor(0)), "first file gone after second start");
	// A different pattern start, so the contents are distinguishable.
	CHECK(PushPattern(Capture, 50000, 12000, false) == 12000, "numbering push short");
	SaveCapture(Capture, 0);
	{
		const std::vector<u8> Wav1 = ReadFilePath(WavPathFor(1));
		CheckWavHeader(Wav1, static_cast<u32>(12000 * 4));
		if (Wav1.size() == 44 + 12000 * 4)
			CheckWavSamplesAt(Wav1, 0, 50000, 100, false);
		const std::vector<u8> Wav0Again = ReadFilePath(WavPathFor(0));
		CHECK(Wav0Again == SavedFile0, "first file changed by second recording");
	}

	// --- Full ring: drops instead of blocking ---------------------
	StartCapture(Capture);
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
	SaveCapture(Capture, 5);
	{
		const std::vector<unsigned> Numbers = ListCaptureNumbers();
		CHECK(!Numbers.empty(), "no file after drop test");
		const std::vector<u8> Wav = ReadFilePath(WavPathFor(Numbers.back()));
		CheckWavHeader(Wav, static_cast<u32>(1024u * 256u * 4));
	}

	// --- Loop restart: a note-on after RequestStop re-arms --------
	StartCapture(Capture);
	CHECK(PushPattern(Capture, 0, 12000, false) == 12000, "rearm push 1 short");
	Capture.RequestStop();
	Capture.NoteActivity(true);	// loop restart inside the window
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "re-armed capture closed anyway");
	CHECK(PushPattern(Capture, 12000, 12000, false) == 12000, "rearm push 2 short");
	SaveCapture(Capture, 0);
	CHECK(Capture.GetRecordedFrames() == 24000, "rearm recorded %llu",
	      static_cast<unsigned long long>(Capture.GetRecordedFrames()));

	// --- (c) Pre-roll: the attack pushed while the file opens ----
	// is present at the start of the file. Push the attack BEFORE
	// the first Drain (state StartRequested, file not yet open),
	// so it can only reach the file via the pre-roll flush.
	Capture.NoteActivity(true);	// StartRequested (no Drain yet)
	CHECK(PushPattern(Capture, 0, 8000, false, false) == 8000,
	      "pre-roll attack push short");
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Started,
		      "pre-roll start event %d", static_cast<int>(Outcome.Event));
	}
	CHECK(PushPattern(Capture, 8000, 8000, false) == 8000, "pre-roll live push short");
	SaveCapture(Capture, 0);
	{
		const std::vector<unsigned> Numbers = ListCaptureNumbers();
		CHECK(!Numbers.empty(), "no file after pre-roll test");
		const std::vector<u8> Wav = ReadFilePath(WavPathFor(Numbers.back()));
		CheckWavHeader(Wav, static_cast<u32>(16000 * 4));
		if (Wav.size() == 44 + 16000 * 4)
		{
			// Frames 0..7999 are the attack (pushed before the
			// file opened); 8000..15999 are the live frames.
			CheckWavSamples(Wav, 0, 100, false);
			CheckWavSamples(Wav, 7900, 100, false);
			CheckWavSamples(Wav, 8000, 100, false);
			CheckWavSamples(Wav, 15900, 100, false);
		}
	}

	// --- (d) Header is valid mid-recording ------------------------
	// (not just after close): after >1 s of recording, the
	// periodic patch must have written the current data size.
	StartCapture(Capture);
	CHECK(PushPattern(Capture, 0, 48000, false) == 48000, "header push 1 short");
	AdvanceTime(1100000);	// 1.1 s: past the header-update interval
	CHECK(PushPattern(Capture, 48000, 48000, false) == 48000, "header push 2 short");
	{
		// One more Drain to run the write path (which does the
		// periodic patch); the file is still open.
		CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
		      "header drain closed the file");
		const std::vector<unsigned> Numbers = ListCaptureNumbers();
		CHECK(!Numbers.empty(), "no file during header test");
		const std::vector<u8> Wav = ReadFilePath(WavPathFor(Numbers.back()));
		CHECK(Wav.size() == 44 + 96000 * 4, "mid-recording wav size %zu", Wav.size());
		if (Wav.size() >= 44)
		{
			// The header must have been patched mid-recording
			// (not the placeholder 0): the periodic update ran.
			// It reflects the payload at the last update, up
			// to 1 s behind the file's current size, so it is
			// <= the total and consistent with the RIFF size.
			const u32 nDataSize = ReadU32(Wav, 40);
			CHECK(nDataSize > 0, "mid-recording data size still 0");
			CHECK(nDataSize <= 96000 * 4, "mid-recording data size %u exceeds total",
			      nDataSize);
			CHECK(ReadU32(Wav, 4) == 36 + nDataSize,
			      "mid-recording riff size %u inconsistent with data %u",
			      ReadU32(Wav, 4), nDataSize);
		}
	}
	SaveCapture(Capture, 2);

	// --- (b) Held note: past 5 s while loud, stops on silence ----
	StartCapture(Capture);
	{
		// 6 s of loud audio in 0.25 s steps: the MIDI idle passes
		// 5 s, but the audio never goes silent, so the capture
		// must NOT stop. (The step is 0.25 s -- shorter than the
		// 0.5 s silence window -- so the last loud batch is
		// always fresh; a 0.5 s step would sit exactly on the
		// window and read as silent.)
		size_t nFrame = 0;
		for (int i = 0; i < 24; ++i)
		{
			AdvanceTime(250000);
			CHECK(PushPattern(Capture, nFrame, 12000, false) == 12000,
			      "held-note push %d short", i);
			nFrame += 12000;
			CHECK(Capture.IsRecording(), "held note stopped at step %d", i);
		}
		// Now silence: 0.5 s of zeros, then 0.6 s more time. The
		// MIDI idle is 6.6 s and the audio has been silent for
		// 0.6 s, so the next Drain must stop it.
		CHECK(PushConstant(Capture, 0, 24000) == 24000, "silence push short");
		AdvanceTime(600000);
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "silence stop event %d", static_cast<int>(Outcome.Event));
	}

	// --- (b) 60 s cap: a note that never goes silent stops anyway -
	StartCapture(Capture);
	{
		// 59 s of loud audio in 0.25 s steps (each step refreshes
		// the last-loud time, so the silence condition stays
		// false); the capture must still be recording at 59 s.
		size_t nFrame = 0;
		for (int i = 0; i < 236; ++i)
		{
			AdvanceTime(250000);
			CHECK(PushPattern(Capture, nFrame, 12000, false) == 12000,
			      "cap push %d short", i);
			nFrame += 12000;
			CHECK(Capture.IsRecording(), "cap stopped early at step %d", i);
		}
		// One more second (60 s since the last MIDI message):
		// the hard cap stops it even though the audio is loud.
		// Push without draining (PushPattern would drain and
		// expect None), then Drain explicitly for the Saved.
		AdvanceTime(1000000);
		CHECK(PushConstant(Capture, 10000, 12000) == 12000, "cap final push short");
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "cap stop event %d", static_cast<int>(Outcome.Event));
	}

	// --- (f) 32-bit clock wrap: no spurious stop ------------------
	// Place the clock 100 ms before the 2^32 us wrap, start a
	// capture, step 200 ms across the wrap: only 200 ms have
	// elapsed, so the capture must NOT stop (a naive unsigned
	// subtraction would see a huge elapsed time and stop it).
	SetTime((1ULL << 32) - 100000);
	StartCapture(Capture);
	AdvanceTime(200000);
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "wrap: spurious stop just after the wrap");
	CHECK(Capture.IsRecording(), "wrap: not recording just after the wrap");
	// 5 s after the note (across the wrap), with silent audio:
	// the idle stop must fire normally.
	CHECK(PushConstant(Capture, 0, 24000) == 24000, "wrap silence push short");
	AdvanceTime(5000000);
	{
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Saved,
		      "wrap: idle stop event %d", static_cast<int>(Outcome.Event));
	}

	// --- (e) Note arriving just before Drain prevents the stop ----
	StartCapture(Capture);
	CHECK(PushPattern(Capture, 0, 48000, false) == 48000, "race setup push short");
	AdvanceTime(5100000);	// 5.1 s: past the idle timeout
	Capture.NoteActivity(true);	// a note arrives: fresh timestamp
	CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
	      "note-before-drain stopped the capture");
	CHECK(Capture.IsRecording(), "note-before-drain: not recording");
	SaveCapture(Capture, 1);

	// --- (e) Concurrent note/drain stress: no spurious stop -------
	// Notes arrive on a second thread while the main thread drains
	// repeatedly with the clock advanced past the idle timeout.
	// The post-CAS timestamp re-read must cancel any stop decided
	// on a stale timestamp. (A stress test, not a deterministic
	// race test: the window is a few instructions wide.)
	StartCapture(Capture);
	CHECK(PushPattern(Capture, 0, 48000, false) == 48000, "stress setup push short");
	{
		std::atomic<bool> bStop{false};
		std::thread NoteThread([&]() {
			while (!bStop.load(std::memory_order_relaxed))
			{
				Capture.NoteActivity(true);
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
		});
		for (int i = 0; i < 200; ++i)
		{
			AdvanceTime(50000);	// 50 ms per iteration, 10 s total
			CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
			      "stress: spurious stop at iteration %d", i);
			CHECK(Capture.IsRecording(), "stress: not recording at iteration %d", i);
			// Let the note thread run: without this the main
			// thread advances the (offset) clock far faster
			// than the note thread can refresh the timestamp
			// in real time, and the idle stop fires for real
			// (not a race) -- the test would stop the capture
			// itself instead of testing the race.
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		bStop.store(true, std::memory_order_relaxed);
		NoteThread.join();
	}
	SaveCapture(Capture, 1);

	// --- (g) SD error: write failure disables capture ------------
	std::string FailedFile;
	long nFailedSize = -1;
	{
		const unsigned nNum = StartCapture(Capture);
		FailedFile = WavPathFor(nNum);
		CHECK(PushPattern(Capture, 0, 48000, false) == 48000, "fail setup push short");
		// Fail all further writes (the stub reads the env var on
		// every f_write call). Push more loud frames without
		// draining (PushPattern would drain and expect None),
		// then Drain: the write fails and the capture aborts.
		setenv("MU50_CAPTURE_TEST_FAIL_WRITES", "1", 1);
		CHECK(PushConstant(Capture, 10000, 48000) == 48000, "fail push short");
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Failed,
		      "write-fail event %d", static_cast<int>(Outcome.Event));
		CHECK(Capture.IsFailed(), "not failed after write error");
		CHECK(!Capture.IsEnabled(), "still enabled after write error");
		nFailedSize = FileSizePath(FailedFile);
		CHECK(nFailedSize > 0, "failed file missing/empty");
		// No new recording starts while failed.
		Capture.NoteActivity(true);
		CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
		      "new recording started while failed");
		CHECK(ListCaptureNumbers().size() == static_cast<size_t>(nNum + 1),
		      "file count changed while failed");
		// The failed file does not grow: pushing + draining
		// writes nothing while capture is disabled. PushFrames
		// returns 0 while failed (nothing accepted), which is
		// the expected behaviour -- the frames are dropped,
		// not written to the file.
		{
			std::vector<float> FloatBuf(512 * 2, 10000.0f / 32767.0f);
			CHECK(Capture.PushFrames(FloatBuf.data(), 512, false) == 0,
			      "push accepted frames while failed");
		}
		CHECK(Capture.Drain(true).Event == COutputCapture::TDrainEvent::None,
		      "drain event while failed");
		CHECK(FileSizePath(FailedFile) == nFailedSize, "failed file grew");
		unsetenv("MU50_CAPTURE_TEST_FAIL_WRITES");
	}
	// Simulated reboot: reset the state, and a new recording
	// starts cleanly in a new numbered file with no old audio
	// leaking in (the failed file is untouched).
	Capture.ResetForTest();
	CHECK(!Capture.IsFailed(), "still failed after reboot reset");
	CHECK(Capture.IsEnabled(), "not enabled after reboot reset");
	{
		const unsigned nNum = StartCapture(Capture);
		CHECK(WavPathFor(nNum) != FailedFile, "reboot reused the failed file");
		CHECK(FileSizePath(FailedFile) == nFailedSize, "failed file changed after reboot");
		CHECK(PushPattern(Capture, 70000, 12000, false) == 12000, "reboot push short");
		SaveCapture(Capture, 0);
		const std::vector<u8> Wav = ReadFilePath(WavPathFor(nNum));
		CheckWavHeader(Wav, static_cast<u32>(12000 * 4));
		if (Wav.size() == 44 + 12000 * 4)
			CheckWavSamplesAt(Wav, 0, 70000, 100, false);
	}

	// --- (g) SD error: open failure disables capture -------------
	{
		const size_t nBefore = ListCaptureNumbers().size();
		setenv("MU50_CAPTURE_TEST_FAIL_OPEN", "1", 1);
		Capture.NoteActivity(true);
		const COutputCapture::TDrainOutcome Outcome = Capture.Drain(true);
		CHECK(Outcome.Event == COutputCapture::TDrainEvent::Failed,
		      "open-fail event %d", static_cast<int>(Outcome.Event));
		CHECK(Capture.IsFailed(), "not failed after open error");
		CHECK(!Capture.IsEnabled(), "still enabled after open error");
		CHECK(ListCaptureNumbers().size() == nBefore, "file created on open failure");
		unsetenv("MU50_CAPTURE_TEST_FAIL_OPEN");
	}
	Capture.ResetForTest();
	CHECK(!Capture.IsFailed(), "still failed after second reboot reset");
	{
		StartCapture(Capture);
		CHECK(PushPattern(Capture, 0, 12000, false) == 12000, "post-open-fail push short");
		SaveCapture(Capture, 0);
	}

	// Clean up the temp dir.
	for (unsigned nNum : ListCaptureNumbers())
		std::remove(WavPathFor(nNum).c_str());
	rmdir(g_TmpDir.c_str());

	std::fprintf(stderr, g_nFailures == 0 ? "capture_test: PASS\n" : "capture_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

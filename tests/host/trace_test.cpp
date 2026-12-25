// trace_test.cpp -- host test for the MU50 Pi-side trace
// (src/mu50trace.cpp, the exact shipping code, compiled against
// the stub-capture shims: write-capable FatFs over stdio, a
// settable CConfig, and the shared Circle stubs).
//
// What it proves, without a Pi:
//   * No file is created before activity, and Drain is a no-op
//     with no session.
//   * W writes and 0x3f reads land in the log in the host trace's
//     exact text formats (W %llu %04x %02x %llu /
//     R %llu %u %02x %llu %llu %llu %u %u), so the Pi log is
//     directly comparable to the host log.
//   * A 0x3f read triggers a dump; dumps are rate-limited to one
//     per 2 s (a second trigger inside the window dumps nothing
//     until the cooldown elapses, and the pending reason survives).
//   * UART overrun counts and triggers a dump; framing counts
//     without triggering. SCI queue overruns count and trigger.
//   * The chunk histogram, the last-256 chunk values, and the SCI
//     depth histogram land in the dump header.
//   * Received MIDI bytes land in the log as hex, in arrival order.
//   * A stuck-voice report lands as an S line and triggers a dump.
//   * The W ring is circular: 50,000 writes keep exactly the last
//     43,690 entries (one 1 MiB half of 24-byte entries).
//   * The 0x3f log is kept whole to its 4096-entry cap, then counts
//     the overflow instead of growing.
//   * RequestStop writes a final dump and closes the file; a new
//     session appends to the same log.
//   * The auto-stop needs BOTH 10 s without MIDI activity AND a
//     quiescent H8: Drain(false) after 10 s dumps nothing;
//     Drain(true) writes the final dump.
//   * Disabled mode (--disabled) is a complete no-op.
//
// Run: ./build/trace_test [--disabled]  (~19 s: four 2 s cooldown
// waits + one 10 s auto-stop wait)
// Exit 0 on pass, 1 on the first failed check.

// mkdtemp/setenv need _DEFAULT_SOURCE under -std=c++17 (strict ANSI).
#define _DEFAULT_SOURCE 1

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "config.h"
#include "mu50trace.h"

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

static std::string LogPath()
{
	return g_TmpDir + "/mu50-trace.log";
}

static std::string BinPath(unsigned nIndex)
{
	return g_TmpDir + "/mu50-ramdump_" + std::to_string(nIndex) + ".bin";
}

static std::string ReadBin(const std::string& Path)
{
	std::string Data;
	FILE* f = std::fopen(Path.c_str(), "rb");
	if (!f)
		return Data;
	std::fseek(f, 0, SEEK_END);
	const long nSize = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	Data.resize(static_cast<size_t>(nSize));
	if (nSize > 0)
	{
		const size_t nRead = std::fread(&Data[0], 1, Data.size(), f);
		(void) nRead;
	}
	std::fclose(f);
	return Data;
}

static bool FileExists()
{
	FILE* f = std::fopen(LogPath().c_str(), "rb");
	if (f)
		std::fclose(f);
	return f != nullptr;
}

static std::string ReadFile()
{
	std::string Data;
	FILE* f = std::fopen(LogPath().c_str(), "rb");
	if (!f)
		return Data;
	std::fseek(f, 0, SEEK_END);
	const long nSize = std::ftell(f);
	std::fseek(f, 0, SEEK_SET);
	Data.resize(static_cast<size_t>(nSize));
	if (nSize > 0)
	{
		const size_t nRead = std::fread(&Data[0], 1, Data.size(), f);
		(void) nRead;
	}
	std::fclose(f);
	return Data;
}

static size_t CountOccurrences(const std::string& Text, const std::string& Needle)
{
	size_t nCount = 0;
	size_t nPos = 0;
	while ((nPos = Text.find(Needle, nPos)) != std::string::npos)
	{
		++nCount;
		nPos += Needle.size();
	}
	return nCount;
}

static size_t CountSections(const std::string& Text)
{
	return CountOccurrences(Text, "# --- mu50-trace dump ");
}

// The last dump section (from its header to the end of the file, or
// to its end marker).
static std::string LastSection(const std::string& Text)
{
	const std::string Header = "# --- mu50-trace dump ";
	const size_t nPos = Text.rfind(Header);
	if (nPos == std::string::npos)
		return "";
	const size_t nEnd = Text.find("# --- end dump ", nPos);
	if (nEnd == std::string::npos)
		return Text.substr(nPos);
	const size_t nLineEnd = Text.find('\n', nEnd);
	return Text.substr(nPos, nLineEnd - nPos + 1);
}

// Count lines starting with pPrefix inside one section's text.
static size_t CountLines(const std::string& Section, const char* pPrefix)
{
	size_t nCount = 0;
	size_t nPos = 0;
	const size_t nLen = std::strlen(pPrefix);
	while ((nPos = Section.find(pPrefix, nPos)) != std::string::npos)
	{
		if (nPos == 0 || Section[nPos - 1] == '\n')
			++nCount;
		nPos += nLen;
	}
	return nCount;
}

static void SleepSeconds(double fSeconds)
{
	std::this_thread::sleep_for(std::chrono::duration<double>(fSeconds));
}

int main(int argc, char** argv)
{
	const bool bDisabled = argc > 1 && std::strcmp(argv[1], "--disabled") == 0;

	char Tmpl[] = "/tmp/trace_test_XXXXXX";
	if (mkdtemp(Tmpl) == nullptr)
	{
		std::fprintf(stderr, "mkdtemp failed\n");
		return 1;
	}
	g_TmpDir = Tmpl;
	setenv("MU50_CAPTURE_TEST_DIR", g_TmpDir.c_str(), 1);

	CConfig* pConfig = CConfig::Get();
	CMU50Trace& Trace = CMU50Trace::Get();

	// Disabled mode: complete no-op, no file.
	if (bDisabled)
	{
		pConfig->MU50TraceEnabled = false;
		pConfig->MU50RamDumpEnabled = false;
		Trace.Initialize();
		CHECK(!Trace.IsEnabled(), "disabled: IsEnabled");
		CHECK(!Trace.IsRamDumpEnabled(), "disabled: IsRamDumpEnabled");
		Trace.LogSwpWrite(1000, 0x0b, 0x01, 1);
		Trace.LogEnvRead(2000, 3, 0x3f, 10, 11, 0, false, 1);
		Trace.LogUartError(-2);
		Trace.NoteActivity();
		static const u8 s_Ram[65536] = { 0 };
		CHECK(!Trace.SubmitRamDump(CMU50Trace::RamDumpNoteOn, 1000, s_Ram),
		      "disabled: ramdump submit");
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::None, "disabled: drain event");
		CHECK(!FileExists(), "disabled: file created");
		std::fprintf(stderr, g_nFailures == 0 ? "trace_test: PASS (disabled)\n"
		                                      : "trace_test: FAIL\n");
		return g_nFailures == 0 ? 0 : 1;
	}

	pConfig->MU50TraceEnabled = true;
	pConfig->MU50RamDumpEnabled = true;
	Trace.Initialize();
	CHECK(Trace.IsEnabled(), "enabled: IsEnabled");
	CHECK(Trace.IsRamDumpEnabled(), "enabled: IsRamDumpEnabled");

	// Phase A: no file before activity.
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::None, "A: drain event");
		CHECK(!FileExists(), "A: file created before activity");
	}

	// Phase B: W writes + one 0x3f read -> immediate first dump,
	// host-format lines.
	Trace.LogSwpWrite(1000, 0x0b, 0x01, 1);
	Trace.LogSwpWrite(2000, 0x0a, 0x02, 2);
	Trace.LogSwpWrite(3000, 0x28, 0x80, 3);
	Trace.LogEnvRead(4000, 3, 0x3f, 10, 11, 0, false, 1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "B: dump event");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonEnv0x3f) != 0, "B: reason 0x3f");
		CHECK(FileExists(), "B: file missing");
		const std::string Log = ReadFile();
		CHECK(CountSections(Log) == 1, "B: sections");
		CHECK(Log.find("reason=0x3f") != std::string::npos, "B: header reason");
		CHECK(Log.find("R 4000 3 3f 10 11 0 0 1\n") != std::string::npos, "B: R line");
		CHECK(Log.find("W 1000 000b 01 1\n") != std::string::npos, "B: W line 1");
		CHECK(Log.find("W 2000 000a 02 2\n") != std::string::npos, "B: W line 2");
		CHECK(Log.find("W 3000 0028 80 3\n") != std::string::npos, "B: W line 3");
		CHECK(Log.find("r_entries=1") != std::string::npos, "B: r_entries");
		CHECK(Log.find("w_entries=3") != std::string::npos, "B: w_entries");
	}

	// Phase C: the 2 s dump cooldown -- a trigger inside the window
	// dumps nothing; after the cooldown the pending dump lands.
	Trace.LogEnvRead(5000, 5, 0x3f, 20, 21, 0, true, 0);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::None, "C: dump inside cooldown");
	}
	SleepSeconds(2.1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "C: dump after cooldown");
		const std::string Log = ReadFile();
		CHECK(CountSections(Log) == 2, "C: sections");
		CHECK(Log.find("R 5000 5 3f 20 21 0 1 0\n") != std::string::npos, "C: new R line");
		// The first dump's R line is not repeated.
		CHECK(CountOccurrences(Log, "R 4000 3 3f 10 11 0 0 1\n") == 1, "C: old R line repeated");
	}

	// Phase D+E: UART errors, SCI overrun, chunk + depth histograms,
	// received MIDI bytes, stuck-voice report -- one dump after the
	// cooldown, reasons overrun + stuck.
	Trace.LogUartError(-3);	// framing: counts, does not trigger
	Trace.LogUartError(-2);	// overrun: counts + triggers
	Trace.LogUartError(-4);	// parity: counts, does not trigger
	Trace.LogSciOverrun();	// SCI queue overrun: counts + triggers
	CHECK(Trace.GetUartOverruns() == 1, "D: uart overruns");
	CHECK(Trace.GetSciOverruns() == 1, "D: sci overruns");
	Trace.LogChunk(128);
	Trace.LogChunk(128);
	Trace.LogChunk(128);
	Trace.LogChunk(512);
	Trace.LogChunk(64);
	Trace.LogSciDepth(0);
	Trace.LogSciDepth(5);
	Trace.LogSciDepth(100);
	{
		const u8 Bytes[] = { 0x90, 0x40, 0x7f, 0x80, 0x40, 0x00 };
		Trace.LogMidiBytes(Bytes, sizeof Bytes, 0);
	}
	Trace.LogStuckVoice(50000000ULL, 7, 0x1a, 0, CMU50Trace::StuckReleased);
	Trace.LogStuckVoice(60000000ULL, 9, 0x0c, 0, CMU50Trace::StuckOrphaned);
	SleepSeconds(2.1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "DE: dump event");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonOverrun) != 0, "DE: reason overrun");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonStuckVoice) != 0, "DE: reason stuck");
		const std::string Section = LastSection(ReadFile());
		CHECK(Section.find("uart_overrun=1") != std::string::npos, "DE: uart_overrun counter");
		CHECK(Section.find("uart_framing=1") != std::string::npos, "DE: framing counter");
		CHECK(Section.find("uart_parity=1") != std::string::npos, "DE: parity counter");
		CHECK(Section.find("sci_overrun=1") != std::string::npos, "DE: sci_overrun counter");
		CHECK(Section.find("midi_bytes=6") != std::string::npos, "DE: midi_bytes counter");
		CHECK(Section.find("# chunks: n=5 min=64 max=512 buckets=0,1,3,0,0,0,1,0,0,0") != std::string::npos, "DE: chunk histogram");
		CHECK(Section.find("# chunks last5: 128 128 128 512 64") != std::string::npos, "DE: chunk last values");
		CHECK(Section.find("# sci depth: max=100 buckets=1,1,0,1,0,0,0") != std::string::npos, "DE: sci depth histogram");
		CHECK(Section.find("M 90 40 7f 80 40 00\n") != std::string::npos, "DE: MIDI bytes line");
		CHECK(Section.find("S 50000000 7 1a 0 0\n") != std::string::npos, "DE: stuck line");
		CHECK(Section.find("S 60000000 9 0c 0 1\n") != std::string::npos, "DE: orphaned line");
	}

	// Phase F: the W ring is circular -- 50,000 writes keep exactly
	// the last 43,690 (one 1 MiB half of 24-byte entries). The W
	// writes alone do not trigger a dump; one 0x3f read does.
	for (u64 i = 0; i < 50000; ++i)
		Trace.LogSwpWrite(1000000ULL + i, 0x0b, 0x01, i + 1);
	Trace.LogEnvRead(2000000ULL, 1, 0x3f, 40, 41, 0, false, 1);
	SleepSeconds(2.1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "F: dump event");
		const std::string Section = LastSection(ReadFile());
		CHECK(CountLines(Section, "W ") == 43690, "F: W lines kept (got %zu)",
		      CountLines(Section, "W "));
		// First surviving entry is push 6310 (50000 - 43690).
		CHECK(Section.find("W 1006310 000b 01 6311\n") != std::string::npos, "F: first W line");
		CHECK(Section.find("W 1049999 000b 01 50000\n") != std::string::npos, "F: last W line");
	}

	// Phase G: the 0x3f log is kept whole to its 4096-entry cap,
	// then counts the overflow. (3 R entries logged so far: phases
	// B, C and F; 4100 more make 4103 total, 7 dropped.)
	for (u64 i = 0; i < 4100; ++i)
		Trace.LogEnvRead(9000000ULL + i, 5, 0x3f, 100, 101, 0, true, 0);
	CHECK(Trace.GetEnv0x3fReads() == 4103, "G: r_entries counter");
	SleepSeconds(2.1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "G: dump event");
		const std::string Log = ReadFile();
		CHECK(CountLines(Log, "R ") == 4096, "G: R lines kept (got %zu)",
		      CountLines(Log, "R "));
		CHECK(Log.find("r_entries=4103") != std::string::npos, "G: r_entries line");
		CHECK(Log.find("r_dropped=7") != std::string::npos, "G: r_dropped line");
	}

	// Phase H: RequestStop writes a final dump and closes the file;
	// a new session appends to the same log.
	Trace.RequestStop();
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "H: final dump event");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonAutoStop) != 0, "H: reason autostop");
		const std::string Section = LastSection(ReadFile());
		CHECK(Section.find(" final ") != std::string::npos, "H: final marker");
	}
	Trace.LogSwpWrite(2000000ULL, 0x0b, 0x01, 1);
	Trace.LogEnvRead(2000001ULL, 2, 0x3f, 30, 31, 0, false, 2);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "H: new session dump");
		const std::string Log = ReadFile();
		CHECK(CountSections(Log) == 7, "H: sections after new session (got %zu)",
		      CountSections(Log));
	}

	// Phase I: the auto-stop needs BOTH 10 s without MIDI activity
	// AND a quiescent H8.
	Trace.NoteActivity();
	SleepSeconds(10.1);
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(false);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::None, "I: dump while not quiescent");
	}
	{
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "I: auto-stop dump");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonAutoStop) != 0, "I: reason autostop");
		const std::string Section = LastSection(ReadFile());
		CHECK(Section.find(" final ") != std::string::npos, "I: final marker");
	}

	// Phase J: RAM dumps -- a 64 KiB work-RAM image lands as
	// mu50-ramdump_N.bin, with a D summary line (voice 28's
	// +0x78/+0x79/+0x7f and the 32-voice active-flag mask) in the
	// trace log. Slots cap at 8: the 9th submit without a drain is
	// dropped. (NoteActivity first: without it the 10 s auto-stop
	// from phase I would fire and close the file as a final dump.)
	{
		static u8 s_Ram[65536];
		std::memset(s_Ram, 0, sizeof s_Ram);
		s_Ram[0] = 0xa5;
		s_Ram[65535] = 0x5a;
		// Voice 28 record (image offset 0x8ea0): ch=2, pitch=59, flag=1.
		s_Ram[0x8ea0 + 0x78] = 2;
		s_Ram[0x8ea0 + 0x79] = 59;
		s_Ram[0x8ea0 + 0x7f] = 1;
		// Voice 5 flag=1 (image offset 0x7e00 + 5*0x98 + 0x7f).
		s_Ram[0x7e00 + 5 * 0x98 + 0x7f] = 1;
		CHECK(Trace.SubmitRamDump(CMU50Trace::RamDumpNoteOffPre, 1055131980ULL, s_Ram),
		      "J: submit 1");
		for (int i = 0; i < 7; ++i)
			CHECK(Trace.SubmitRamDump(CMU50Trace::RamDumpNoteOn, 1000ULL + i, s_Ram),
			      "J: submit fill");
		CHECK(!Trace.SubmitRamDump(CMU50Trace::RamDumpNoteOn, 9999, s_Ram),
		      "J: 9th dropped");
		CHECK(Trace.GetRamDumpDropped() == 1, "J: dropped counter");
		CHECK(Trace.GetRamDumps() == 8, "J: submitted counter");
		Trace.NoteActivity();
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(true);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "J: dump event");
		CHECK((Outcome.nReasons & CMU50Trace::ReasonRamDump) != 0, "J: reason ramdump");
		CHECK(Trace.GetRamDumpWritten() == 8, "J: written counter");
		for (int i = 0; i < 8; ++i)
		{
			const std::string Bin = ReadBin(BinPath(static_cast<unsigned>(i)));
			CHECK(Bin.size() == 65536, "J: bin size %d (got %zu)", i, Bin.size());
			if (Bin.size() == 65536)
			{
				CHECK(static_cast<u8>(Bin[0]) == 0xa5, "J: bin %d first byte", i);
				CHECK(static_cast<u8>(Bin[65535]) == 0x5a, "J: bin %d last byte", i);
				CHECK(static_cast<u8>(Bin[0x8ea0 + 0x78]) == 2, "J: bin %d v28 ch", i);
				CHECK(static_cast<u8>(Bin[0x8ea0 + 0x79]) == 59, "J: bin %d v28 pitch", i);
				CHECK(static_cast<u8>(Bin[0x8ea0 + 0x7f]) == 1, "J: bin %d v28 flag", i);
				CHECK(static_cast<u8>(Bin[0x7e00 + 5 * 0x98 + 0x7f]) == 1,
				      "J: bin %d voice 5 flag", i);
			}
		}
		const std::string Log = ReadFile();
		CHECK(Log.find("D 0 noteoff-pre cycle=1055131980 v28ch=2 v28pitch=59 v28flag=1 active=0x10000020 file=mu50-ramdump_0.bin\n") != std::string::npos,
		      "J: D line 0");
		CHECK(Log.find("D 7 noteon cycle=1006 v28ch=2 v28pitch=59 v28flag=1 active=0x10000020 file=mu50-ramdump_7.bin\n") != std::string::npos,
		      "J: D line 7");
		CHECK(CountOccurrences(Log, "D ") >= 8, "J: D lines (got %zu)",
		      CountOccurrences(Log, "D "));
	}

	std::fprintf(stderr, g_nFailures == 0 ? "trace_test: PASS\n" : "trace_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

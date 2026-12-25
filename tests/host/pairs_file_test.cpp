// pairs_file_test.cpp -- host test for the MU50 note-on/note-off
// pair log's file output (src/mu50trace.cpp WritePairs + Drain,
// the exact shipping code, compiled against the stub-capture
// shims: write-capable FatFs over stdio, a settable CConfig).
//
// What it proves, without a Pi (no ROMs: the pair entries are
// logged directly, as the synth would log them):
//   * P lines land in mu50-trace.log in the exact text formats
//     (P ON / P OFF / P SILENT), so the Pi log is directly
//     greppable and pairable.
//   * The pair phase runs on every Drain call (not rate-limited)
//     and works with the trace itself off (pairs-only mode).
//   * A second Drain with no new entries writes nothing.
//   * Disabled mode (--disabled) is a complete no-op.
//
// Run: ./build/pairs_file_test [--disabled]  (~1 s)
// Exit 0 on pass, 1 on the first failed check.

// mkdtemp/setenv need _DEFAULT_SOURCE under -std=c++17 (strict ANSI).
#define _DEFAULT_SOURCE 1

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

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

static bool FileExists()
{
	FILE* f = std::fopen(LogPath().c_str(), "rb");
	if (f)
		std::fclose(f);
	return f != nullptr;
}

int main(int argc, char** argv)
{
	const bool bDisabled = argc > 1 && std::strcmp(argv[1], "--disabled") == 0;

	char Tmpl[] = "/tmp/pairs_file_test_XXXXXX";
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
		pConfig->MU50PairsEnabled = false;
		Trace.Initialize();
		CHECK(!Trace.IsPairsEnabled(), "disabled: IsPairsEnabled");
		Trace.LogPair(1000, CMU50Trace::PairOn, 1, 60, 100, 0, 0, 0);
		const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(false);
		CHECK(Outcome.Event == CMU50Trace::TDrainEvent::None, "disabled: drain event");
		CHECK(!FileExists(), "disabled: file created");
		CHECK(Trace.GetPairsLogged() == 0, "disabled: pairs logged");
		std::fprintf(stderr, g_nFailures == 0 ? "pairs_file_test: PASS (disabled)\n"
		                                      : "pairs_file_test: FAIL\n");
		return g_nFailures == 0 ? 0 : 1;
	}

	// Pairs-only mode: the trace itself is off, so the P lines
	// are the only thing in the file.
	pConfig->MU50TraceEnabled = false;
	pConfig->MU50RamDumpEnabled = false;
	pConfig->MU50PairsEnabled = true;
	Trace.Initialize();
	CHECK(Trace.IsPairsEnabled(), "pairs enabled");
	CHECK(!Trace.IsEnabled(), "trace off (pairs-only)");

	// No file before activity.
	CHECK(!FileExists(), "file exists before activity");

	// One ON, one OFF with a release, one OFF with no release
	// (the lost-release case), one SILENT -- the exact values the
	// synth would log.
	Trace.LogPair(1000000, CMU50Trace::PairOn, 1, 60, 100, 0, 0, 0);
	Trace.LogPair(10675026, CMU50Trace::PairOff, 1, 60, 0, 0, 1, 10680000);
	Trace.LogPair(2000000, CMU50Trace::PairOff, 1, 61, 0, -1, 0, 0);
	Trace.LogPair(3000000, CMU50Trace::PairSilent, 1, 60, 0, 0, 0, 0);
	CHECK(Trace.GetPairsLogged() == 4, "pairs logged (got %llu)",
	      static_cast<unsigned long long>(Trace.GetPairsLogged()));
	CHECK(Trace.GetPairsDropped() == 0, "pairs dropped");

	// Drain writes the P lines (not rate-limited: the first Drain
	// writes them immediately).
	const CMU50Trace::TDrainOutcome Outcome = Trace.Drain(false);
	CHECK(Outcome.Event == CMU50Trace::TDrainEvent::Dumped, "drain event");
	CHECK((Outcome.nReasons & CMU50Trace::ReasonPairs) != 0, "drain reason pairs");
	const std::string Text = ReadFile();
	CHECK(Text.find("P ON 1000000 1 60 100 0\n") != std::string::npos,
	      "P ON line missing/wrong:\n%s", Text.c_str());
	CHECK(Text.find("P OFF 10675026 1 60 0 1 10680000\n") != std::string::npos,
	      "P OFF (released) line missing/wrong:\n%s", Text.c_str());
	CHECK(Text.find("P OFF 2000000 1 61 -1 0 0\n") != std::string::npos,
	      "P OFF (lost) line missing/wrong:\n%s", Text.c_str());
	CHECK(Text.find("P SILENT 3000000 0 1 60\n") != std::string::npos,
	      "P SILENT line missing/wrong:\n%s", Text.c_str());

	// A second Drain with no new entries writes nothing.
	const CMU50Trace::TDrainOutcome Outcome2 = Trace.Drain(false);
	CHECK(Outcome2.Event == CMU50Trace::TDrainEvent::None, "second drain event");
	CHECK(ReadFile() == Text, "second drain changed the file");

	// A later entry appends after the earlier lines.
	Trace.LogPair(4000000, CMU50Trace::PairOn, 2, 72, 90, 5, 0, 0);
	const CMU50Trace::TDrainOutcome Outcome3 = Trace.Drain(false);
	CHECK(Outcome3.Event == CMU50Trace::TDrainEvent::Dumped, "third drain event");
	const std::string Text2 = ReadFile();
	CHECK(Text2.find("P ON 4000000 2 72 90 5\n") != std::string::npos,
	      "appended P ON line missing/wrong:\n%s", Text2.c_str());
	CHECK(Text2.size() > Text.size(), "appended file did not grow");

	std::fprintf(stderr, g_nFailures == 0 ? "pairs_file_test: PASS\n" : "pairs_file_test: FAIL\n");
	return g_nFailures == 0 ? 0 : 1;
}

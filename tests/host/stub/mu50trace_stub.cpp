// No-op CMU50Trace for the host engine tier (reg_scan / xg_render /
// meg_offsets): mu50synth.cpp calls the trace unconditionally (the
// runtime IsEnabled() gate is inside the trace), so the engine
// binaries need the symbols to link. The real implementation
// (src/mu50trace.cpp, the exact shipping code) is compiled and
// exercised by trace_test instead; this stub only satisfies the
// link, and IsEnabled() is false, so the trace block in
// CMU50Synth::AdvanceH8 is skipped on host exactly as it is on a
// Pi with [mu50_trace] disabled. If the CMU50Trace interface
// grows, this stub fails to link (missing symbol) -- loud, not
// silent -- until the new method is added here too.
#include "mu50trace.h"

CMU50Trace::CMU50Trace()
	: m_bEnabled(false),
	  m_bRamDumpEnabled(false),
	  m_bPairsEnabled(false)
{
	for (size_t i = 0; i < RamDumpSlots; ++i)
	{
		m_RamDumpSlots[i].pData = nullptr;
		m_RamDumpSlots[i].nState = 0;
	}
}

CMU50Trace& CMU50Trace::Get()
{
	static CMU50Trace Trace;
	return Trace;
}

void CMU50Trace::Initialize() {}
void CMU50Trace::LogSwpWrite(u64, u16, u8, u64) {}
void CMU50Trace::LogEnvRead(u64, u8, u8, u64, u64, u64, bool, u8) {}
void CMU50Trace::LogChunk(size_t) {}
void CMU50Trace::LogSciDepth(size_t) {}
void CMU50Trace::LogSciOverrun() {}
void CMU50Trace::LogStuckVoice(u64, u8, u8, u64, u8) {}
void CMU50Trace::LogPair(u64, u8, u8, u8, u8, s8, u8, u64) {}
void CMU50Trace::LogUartError(int) {}
void CMU50Trace::LogMidiBytes(const u8*, size_t, u8) {}
bool CMU50Trace::SubmitRamDump(u8, u64, const u8*) { return false; }
void CMU50Trace::NoteActivity() {}
void CMU50Trace::RequestDump(u8) {}
void CMU50Trace::RequestStop() {}
CMU50Trace::TDrainOutcome CMU50Trace::Drain(bool)
{
	return { TDrainEvent::None, 0 };
}
u64 CMU50Trace::GetUartOverruns() const { return 0; }
u64 CMU50Trace::GetSciOverruns() const { return 0; }
u64 CMU50Trace::GetEnv0x3fReads() const { return 0; }
u64 CMU50Trace::GetWEntries() const { return 0; }
u64 CMU50Trace::GetRamDumps() const { return 0; }
u64 CMU50Trace::GetRamDumpDropped() const { return 0; }
u64 CMU50Trace::GetRamDumpWritten() const { return 0; }
u64 CMU50Trace::GetPairsLogged() const { return 0; }
u64 CMU50Trace::GetPairsDropped() const { return 0; }
bool CMU50Trace::GetPairEntry(u64, u8&, u64&, u8&, u8&, u8&, s8&, u8&, u64&) { return false; }
bool CMU50Trace::GetRamDumpSummary(u64, u8&, u64&, u8&, u8&, u8&, u32&) { return false; }

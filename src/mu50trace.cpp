
//
// mu50trace.cpp
//
// MU50 Pi-side trace: the evidence for the E1M1 hung-notes
// investigation that the host cannot produce. See mu50trace.h for
// the design, the threading rules, and what settles the hypotheses.
//
// Shape (the diag log's proven pattern, not its code path): the
// audio thread (Core 2) and the MIDI thread (Core 0) only write
// into heap RAM rings / atomic counters -- NEVER any SD I/O, never
// a lock held across I/O. Core 1 (UITask, Drain) pops the rings and
// appends text sections to SD:/mu50-trace.log, f_sync per dump,
// under a FatFs guard lock. Only Drain() touches the file.
//

#include "mu50trace.h"
#include "config.h"
#include "diaglog.h"
#include <circle/serial.h>
#include <circle/timer.h>
#include <cstdio>
#include <cstring>

// LogUartError takes the raw Circle serial error code as Read()
// returns it (a negative SERIAL_ERROR_* value), and switches on
// the -SERIAL_ERROR_* constants from <circle/serial.h> (the real
// one on the kernel build; the host test's stub defines the same
// constants).

CMU50Trace::CMU50Trace()
:	m_bEnabled(false),
	m_bRamDumpEnabled(false),
	m_bPairsEnabled(false),
	m_nRamDumpNext(0),
	m_nRamDumpSubmitted(0),
	m_nRamDumpDropped(0),
	m_nRamDumpWritten(0),
	m_nLastActivityUs(0),
	m_nLastDumpUs(0),
	m_nDumpCount(0),
	m_bFileOpen(false),
	m_bFileBroken(false),
	m_bStopRequested(false),
	m_bSessionActive(false),
	m_nPendingReasons(0),
	m_nUartOverruns(0),
	m_nUartFraming(0),
	m_nUartBreak(0),
	m_nUartParity(0),
	m_nSciOverruns(0),
	m_nSciDepthMax(0),
	m_nMidiBytes(0),
	m_nMidiBytesSerial(0),
	m_nMidiBytesUsb(0),
	m_nMidiBytesRingBuf(0),
	m_nWEntries(0),
	m_nREntries(0),
	m_nRDropped(0),
	m_nStuckReports(0),
	m_nStuckDropped(0),
	m_nChunkTotal(0),
	m_nChunkMin(0),
	m_nChunkMax(0),
	m_nWIn{0, 0},
	m_nWOut{0, 0},
	m_nActiveHalf(0),
	m_pRLog(nullptr),
	m_nRIn(0),
	m_nRDumped(0),
	m_pStuckLog(nullptr),
	m_nStuckIn(0),
	m_nStuckDumped(0),
	m_pPairLog(nullptr),
	m_nPairIn(0),
	m_nPairDumped(0),
	m_nPairDropped(0),
	m_nPairLastSyncUs(0),
	m_pMidiRing(nullptr),
	m_nMidiIn(0),
	m_nMidiDumped(0),
	m_nChunkLastIn(0)
{
	m_pWRing[0] = nullptr;
	m_pWRing[1] = nullptr;
	for (size_t i = 0; i < RamDumpSlots; ++i)
	{
		m_RamDumpSlots[i].pData = nullptr;
		m_RamDumpSlots[i].nCycle = 0;
		m_RamDumpSlots[i].nIndex = 0;
		m_RamDumpSlots[i].nReason = 0;
		m_RamDumpSlots[i].nV28Chan = 0;
		m_RamDumpSlots[i].nV28Pitch = 0;
		m_RamDumpSlots[i].nV28Flag = 0;
		m_RamDumpSlots[i].nFlagMask = 0;
		m_RamDumpSlots[i].nState = 0;
	}
	for (size_t i = 0; i < ChunkBuckets; ++i)
		m_nChunkBuckets[i] = 0;
	for (size_t i = 0; i < SciBuckets; ++i)
		m_nSciBuckets[i] = 0;
	for (size_t i = 0; i < ChunkLastN; ++i)
		m_nChunkLast[i] = 0;
}

CMU50Trace& CMU50Trace::Get()
{
	static CMU50Trace s_Trace;
	return s_Trace;
}

void CMU50Trace::Initialize()
{
	CConfig* pConfig = CConfig::Get();
	// RAM dump first: it is independent of the trace rings (it has
	// its own slots, its own .bin files, and its summary lines go
	// into mu50-trace.log even when the trace itself is off).
	m_bRamDumpEnabled = pConfig->MU50RamDumpEnabled;
	if (m_bRamDumpEnabled)
	{
		bool bOk = true;
		for (size_t i = 0; i < RamDumpSlots; ++i)
		{
			m_RamDumpSlots[i].pData = new u8[RamDumpBytes];
			m_RamDumpSlots[i].nState = 0;
			if (!m_RamDumpSlots[i].pData)
				bOk = false;
		}
		if (!bOk)
		{
			// Out of heap (should not happen: 8 x 64 KiB of a
			// ~470 MiB heap): disable rather than run with
			// partial slots.
			CDiagLog::Get().LogLine("mu50 ramdump allocation failed");
			m_bRamDumpEnabled = false;
		}
		else
		{
			CDiagLog::Get().LogLine("mu50 ramdump enabled slots=%u bytes=%u",
			                        static_cast<unsigned>(RamDumpSlots),
			                        static_cast<unsigned>(RamDumpBytes));
		}
	}
	// Note-on/note-off pair log: independent of the trace rings
	// (its own ring, and its P lines go into mu50-trace.log even
	// when the trace itself is off, like the D lines).
	m_bPairsEnabled = pConfig->MU50PairsEnabled;
	if (m_bPairsEnabled)
	{
		m_pPairLog = new TPairEntry[PairCapacity];
		if (!m_pPairLog)
		{
			// Out of heap (should not happen: ~768 KiB of a
			// ~470 MiB heap): disable rather than run with no ring.
			CDiagLog::Get().LogLine("mu50 pairs allocation failed");
			m_bPairsEnabled = false;
		}
		else
		{
			CDiagLog::Get().LogLine("mu50 pairs enabled entries=%u",
			                        static_cast<unsigned>(PairCapacity));
		}
	}
	if (!pConfig->MU50TraceEnabled)
	{
		// Trace disabled (the default): the rings are not
		// allocated and every Log* method is a no-op. The ramdump
		// (if enabled above) still works: its Drain phase runs
		// independently of the trace sections.
		return;
	}
	m_bEnabled = true;
	m_pWRing[0] = new TTraceW[WEntriesPerHalf];
	m_pWRing[1] = new TTraceW[WEntriesPerHalf];
	m_pRLog = new TTraceR[RLogCapacity];
	m_pStuckLog = new TStuckVoice[StuckCapacity];
	m_pMidiRing = new u8[MidiRingBytes];
	if (!m_pWRing[0] || !m_pWRing[1] || !m_pRLog ||
	    !m_pStuckLog || !m_pMidiRing)
	{
		// Out of heap (should not happen: ~2.2 MiB of a ~470 MiB
		// heap): disable rather than run with a partial ring set.
		CDiagLog::Get().LogLine("mu50 trace allocation failed");
		m_bEnabled = false;
		return;
	}
	CDiagLog::Get().LogLine("mu50 trace enabled wring=%u entries rlog=%u midiring=%u",
	                        static_cast<unsigned>(WEntriesPerHalf),
	                        static_cast<unsigned>(RLogCapacity),
	                        static_cast<unsigned>(MidiRingBytes));
}

void CMU50Trace::LogSwpWrite(u64 nCycle, u16 nAddr, u8 nData, u64 nWSeq)
{
	if (!m_bEnabled)
		return;
	// Mark the session active (once per session; the relaxed load
	// keeps the per-write cost to one branch + one load).
	if (!__atomic_load_n(&m_bSessionActive, __ATOMIC_RELAXED))
		__atomic_store_n(&m_bSessionActive, true, __ATOMIC_RELEASE);
	TTraceW Entry;
	Entry.nCycle = nCycle;
	Entry.nAddr = nAddr;
	Entry.nData = nData;
	Entry.nWSeq = nWSeq;
	// One push under the ring lock (microseconds): the lock also
	// guards the swap, so the producer can never push into the
	// half Drain is reading. Never held across I/O.
	m_RingLock.Acquire();
	const unsigned nHalf = m_nActiveHalf;
	u64 nIn = m_nWIn[nHalf];
	u64 nOut = m_nWOut[nHalf];
	if (nIn - nOut >= WEntriesPerHalf)
		++m_nWOut[nHalf];	// circular: drop the oldest entry
	m_pWRing[nHalf][nIn % WEntriesPerHalf] = Entry;
	m_nWIn[nHalf] = nIn + 1;
	m_RingLock.Release();
	__atomic_add_fetch(&m_nWEntries, 1, __ATOMIC_RELAXED);
}

void CMU50Trace::LogEnvRead(u64 nCycle, u8 nVoice, u8 nValue, u64 nSnapSeq,
                            u64 nKeyOnSeq, u64 nRelSeq, bool bReleased, u8 nSrc)
{
	if (!m_bEnabled)
		return;
	const u64 nIn = m_nRIn;	// audio thread only (plain read is fine)
	if (nIn < RLogCapacity)
	{
		// Payload first, then the RELEASE store of the index: the
		// consumer ACQUIRE-loads the index before reading, so it
		// only ever sees fully-written entries.
		m_pRLog[nIn].nCycle = nCycle;
		m_pRLog[nIn].nVoice = nVoice;
		m_pRLog[nIn].nValue = nValue;
		m_pRLog[nIn].nSnapSeq = nSnapSeq;
		m_pRLog[nIn].nKeyOnSeq = nKeyOnSeq;
		m_pRLog[nIn].nRelSeq = nRelSeq;
		m_pRLog[nIn].bReleased = bReleased ? 1 : 0;
		m_pRLog[nIn].nSrc = nSrc;
		__atomic_store_n(&m_nRIn, nIn + 1, __ATOMIC_RELEASE);
	}
	else
	{
		__atomic_add_fetch(&m_nRDropped, 1, __ATOMIC_RELAXED);
	}
	__atomic_add_fetch(&m_nREntries, 1, __ATOMIC_RELAXED);
	RequestDump(ReasonEnv0x3f);
}

void CMU50Trace::LogChunk(size_t nFrames)
{
	if (!m_bEnabled)
		return;
	static const size_t Edges[ChunkBuckets - 1] =
		{ 64, 128, 192, 256, 384, 512, 768, 1024, 2048 };
	size_t nBucket = ChunkBuckets - 1;
	for (size_t i = 0; i < ChunkBuckets - 1; ++i)
	{
		if (nFrames < Edges[i])
		{
			nBucket = i;
			break;
		}
	}
	__atomic_add_fetch(&m_nChunkBuckets[nBucket], 1, __ATOMIC_RELAXED);
	__atomic_add_fetch(&m_nChunkTotal, 1, __ATOMIC_RELAXED);
	// Min/max are diagnostics only: relaxed atomics (a stale value
	// by one block is irrelevant, and aligned u64 accesses are
	// single-copy on ARM, so no tearing).
	const u64 nOldMin = __atomic_load_n(&m_nChunkMin, __ATOMIC_RELAXED);
	if (m_nChunkTotal == 1 || nFrames < nOldMin)
		__atomic_store_n(&m_nChunkMin, nFrames, __ATOMIC_RELAXED);
	const u64 nOldMax = __atomic_load_n(&m_nChunkMax, __ATOMIC_RELAXED);
	if (nFrames > nOldMax)
		__atomic_store_n(&m_nChunkMax, nFrames, __ATOMIC_RELAXED);
	// Last-256 ring: a single u16 write is atomic; the consumer
	// may read a mix of old/new values around the write position,
	// which is harmless for a diagnostic.
	m_nChunkLast[m_nChunkLastIn % ChunkLastN] = static_cast<u16>(nFrames);
	__atomic_store_n(&m_nChunkLastIn, m_nChunkLastIn + 1, __ATOMIC_RELEASE);
}

void CMU50Trace::LogSciDepth(size_t nDepth)
{
	if (!m_bEnabled)
		return;
	static const size_t Edges[SciBuckets - 1] = { 0, 8, 32, 128, 512, 2048 };
	size_t nBucket = 0;
	if (nDepth == 0)
		nBucket = 0;
	else
	{
		nBucket = SciBuckets - 1;
		for (size_t i = 1; i < SciBuckets - 1; ++i)
		{
			if (nDepth <= Edges[i])
			{
				nBucket = i;
				break;
			}
		}
	}
	__atomic_add_fetch(&m_nSciBuckets[nBucket], 1, __ATOMIC_RELAXED);
	const u64 nOldMax = __atomic_load_n(&m_nSciDepthMax, __ATOMIC_RELAXED);
	if (nDepth > nOldMax)
		__atomic_store_n(&m_nSciDepthMax, nDepth, __ATOMIC_RELAXED);
}

void CMU50Trace::LogSciOverrun()
{
	if (!m_bEnabled)
		return;
	__atomic_add_fetch(&m_nSciOverruns, 1, __ATOMIC_RELAXED);
	RequestDump(ReasonOverrun);
}

void CMU50Trace::LogStuckVoice(u64 nCycle, u8 nVoice, u8 nEnvelope, u64 nReleaseCycle,
                               u8 nReason)
{
	if (!m_bEnabled)
		return;
	const u64 nIn = m_nStuckIn;	// audio thread only (plain read)
	if (nIn < StuckCapacity)
	{
		m_pStuckLog[nIn].nCycle = nCycle;
		m_pStuckLog[nIn].nVoice = nVoice;
		m_pStuckLog[nIn].nEnvelope = nEnvelope;
		m_pStuckLog[nIn].nReleaseCycle = nReleaseCycle;
		m_pStuckLog[nIn].nReason = nReason;
		__atomic_store_n(&m_nStuckIn, nIn + 1, __ATOMIC_RELEASE);
	}
	else
	{
		__atomic_add_fetch(&m_nStuckDropped, 1, __ATOMIC_RELAXED);
	}
	__atomic_add_fetch(&m_nStuckReports, 1, __ATOMIC_RELAXED);
	RequestDump(ReasonStuckVoice);
}

void CMU50Trace::LogPair(u64 nCycle, u8 nKind, u8 nChan, u8 nPitch, u8 nVel,
                         s8 nVoice, u8 bReleaseIssued, u64 nReleaseCycle)
{
	if (!m_bPairsEnabled)
		return;
	// Mark the session active (the Drain auto-stop reads it).
	if (!__atomic_load_n(&m_bSessionActive, __ATOMIC_RELAXED))
		__atomic_store_n(&m_bSessionActive, true, __ATOMIC_RELEASE);
	// Linear append to the cap, then stop + count (like the 0x3f
	// log): a dropped pair line would break the pairing analysis,
	// so the ring is sized for a whole E1M1 (~7,000 lines) with
	// room for denser songs, and an overflow is counted loudly
	// instead of silently overwriting. Audio thread only (plain
	// read of m_nPairIn is fine); payload first, then the RELEASE
	// store of the index, so Drain only ever sees fully-written
	// entries.
	const u64 nIn = m_nPairIn;
	if (nIn < PairCapacity)
	{
		m_pPairLog[nIn].nCycle = nCycle;
		m_pPairLog[nIn].nReleaseCycle = nReleaseCycle;
		m_pPairLog[nIn].nKind = nKind;
		m_pPairLog[nIn].nChan = nChan;
		m_pPairLog[nIn].nPitch = nPitch;
		m_pPairLog[nIn].nVel = nVel;
		m_pPairLog[nIn].nVoice = nVoice;
		m_pPairLog[nIn].bReleaseIssued = bReleaseIssued;
		__atomic_store_n(&m_nPairIn, nIn + 1, __ATOMIC_RELEASE);
	}
	else
	{
		__atomic_add_fetch(&m_nPairDropped, 1, __ATOMIC_RELAXED);
	}
}

void CMU50Trace::LogUartError(int nError)
{
	if (!m_bEnabled)
		return;
	switch (nError)
	{
	case -SERIAL_ERROR_OVERRUN:
		__atomic_add_fetch(&m_nUartOverruns, 1, __ATOMIC_RELAXED);
		RequestDump(ReasonOverrun);
		break;
	case -SERIAL_ERROR_FRAMING:
		__atomic_add_fetch(&m_nUartFraming, 1, __ATOMIC_RELAXED);
		break;
	case -SERIAL_ERROR_BREAK:
		__atomic_add_fetch(&m_nUartBreak, 1, __ATOMIC_RELAXED);
		break;
	case -SERIAL_ERROR_PARITY:
		__atomic_add_fetch(&m_nUartParity, 1, __ATOMIC_RELAXED);
		break;
	default:
		break;
	}
}

void CMU50Trace::LogMidiBytes(const u8* pData, size_t nBytes, u8 nSource)
{
	if (!m_bEnabled || nBytes == 0)
		return;
	if (!__atomic_load_n(&m_bSessionActive, __ATOMIC_RELAXED))
		__atomic_store_n(&m_bSessionActive, true, __ATOMIC_RELEASE);
	switch (nSource)
	{
	case 0:
		__atomic_add_fetch(&m_nMidiBytesSerial, nBytes, __ATOMIC_RELAXED);
		break;
	case 1:
		__atomic_add_fetch(&m_nMidiBytesUsb, nBytes, __ATOMIC_RELAXED);
		break;
	default:
		__atomic_add_fetch(&m_nMidiBytesRingBuf, nBytes, __ATOMIC_RELAXED);
		break;
	}
	// Circular byte ring, single producer (Core 0): write the bytes,
	// then one RELEASE store of the index. The consumer ACQUIRE-loads
	// the index before reading, so it only sees fully-written bytes.
	// The ring holds 32 KiB; the producer laps it in ~64 s at the
	// E1M1 byte rate, while the consumer's copy takes <1 ms, so the
	// producer cannot overwrite the window mid-copy.
	const u64 nIn = m_nMidiIn;	// Core 0 only (plain read is fine)
	for (size_t i = 0; i < nBytes; ++i)
		m_pMidiRing[(nIn + i) % MidiRingBytes] = pData[i];
	__atomic_store_n(&m_nMidiIn, nIn + nBytes, __ATOMIC_RELEASE);
	__atomic_add_fetch(&m_nMidiBytes, nBytes, __ATOMIC_RELAXED);
}

void CMU50Trace::NoteActivity()
{
	// The activity timestamp drives the 10 s auto-stop for the
	// trace AND the ramdump AND the pairs (a pairs-only session
	// still needs its final close), so any feature keeps it fresh.
	if (!m_bEnabled && !m_bRamDumpEnabled && !m_bPairsEnabled)
		return;
	__atomic_store_n(&m_nLastActivityUs, CTimer::Get()->GetClockTicks(), __ATOMIC_RELAXED);
}

void CMU50Trace::RequestDump(u8 nReasons)
{
	if (!m_bEnabled)
		return;
	__atomic_fetch_or(&m_nPendingReasons, nReasons, __ATOMIC_RELAXED);
}

void CMU50Trace::RequestStop()
{
	// Any feature may be the reason a session exists; the
	// stop request finalizes all of them (the trace file and any pending
	// RAM dumps / pair lines).
	if (!m_bEnabled && !m_bRamDumpEnabled && !m_bPairsEnabled)
		return;
	__atomic_store_n(&m_bStopRequested, true, __ATOMIC_RELEASE);
}

// H8 work-RAM dump (H8TRACE §7). Audio thread only; the H8 is idle
// at the AdvanceH8 pre/post-step points, so the 64 KiB copy is a
// consistent snapshot (the SWP thread never touches H8 RAM).
bool CMU50Trace::SubmitRamDump(u8 nReason, u64 nCycle, const u8* pRam)
{
	if (!m_bRamDumpEnabled || !pRam || nReason == 0)
		return false;
	if (__atomic_load_n(&m_nRamDumpSubmitted, __ATOMIC_RELAXED) >= RamDumpCap)
	{
		__atomic_add_fetch(&m_nRamDumpDropped, 1, __ATOMIC_RELAXED);
		return false;
	}
	// Claim a free slot (the lock covers the claim only).
	int nSlot = -1;
	m_RamDumpLock.Acquire();
	for (size_t i = 0; i < RamDumpSlots; ++i)
	{
		if (m_RamDumpSlots[i].nState == 0)
		{
			m_RamDumpSlots[i].nState = 1;
			nSlot = static_cast<int>(i);
			break;
		}
	}
	m_RamDumpLock.Release();
	if (nSlot < 0)
	{
		__atomic_add_fetch(&m_nRamDumpDropped, 1, __ATOMIC_RELAXED);
		return false;
	}
	TRamDumpSlot& Slot = m_RamDumpSlots[nSlot];
	// The copy runs with the slot in state 1 and no lock held
	// (Drain skips state-1 slots); ~10-20 us on the audio thread,
	// only on trigger (a few dozen times per song).
	memcpy(Slot.pData, pRam, RamDumpBytes);
	// Voice-28 record + the 32-voice active-flag mask, read from
	// the image here so the summary line needs no second parse.
	// Voice v's record is at RamDumpTableBase + v * stride.
	const size_t nV28 = RamDumpTableBase + 28 * RamDumpVoiceStride;
	Slot.nV28Chan = Slot.pData[nV28 + RamDumpChanOff];
	Slot.nV28Pitch = Slot.pData[nV28 + RamDumpPitchOff];
	Slot.nV28Flag = Slot.pData[nV28 + RamDumpFlagOff];
	u32 nMask = 0;
	for (size_t v = 0; v < RamDumpVoiceCount; ++v)
	{
		if (Slot.pData[RamDumpTableBase + v * RamDumpVoiceStride + RamDumpFlagOff] != 0)
			nMask |= (1u << v);
	}
	Slot.nFlagMask = nMask;
	Slot.nCycle = nCycle;
	Slot.nReason = nReason;
	Slot.nIndex = __atomic_add_fetch(&m_nRamDumpNext, 1, __ATOMIC_RELAXED) - 1;
	__atomic_add_fetch(&m_nRamDumpSubmitted, 1, __ATOMIC_RELAXED);
	// Mark the session active (the Drain auto-stop reads it) and
	// publish the slot (RELEASE store of the state under the lock:
	// Drain only reads state-2 slots, so it only ever sees a
	// fully-copied image).
	if (!__atomic_load_n(&m_bSessionActive, __ATOMIC_RELAXED))
		__atomic_store_n(&m_bSessionActive, true, __ATOMIC_RELEASE);
	m_RamDumpLock.Acquire();
	Slot.nState = 2;
	m_RamDumpLock.Release();
	// Also request a trace dump when the trace is on: the W ring
	// around the snapshot is the context the RAM image alone lacks
	// (RequestDump is a no-op when the trace is off, and the
	// ramdump phase in Drain does not depend on it).
	RequestDump(ReasonRamDump);
	return true;
}

CMU50Trace::TDrainOutcome CMU50Trace::Drain(bool bQuiescent)
{
	TDrainOutcome Outcome{ TDrainEvent::None, 0 };
	if (!m_bEnabled && !m_bRamDumpEnabled && !m_bPairsEnabled)
		return Outcome;
	const u64 nNowUs = CTimer::Get()->GetClockTicks();
	const bool bActive = __atomic_load_n(&m_bSessionActive, __ATOMIC_ACQUIRE);
	const bool bStopReq = __atomic_load_n(&m_bStopRequested, __ATOMIC_ACQUIRE);
	const u64 nLastAct = __atomic_load_n(&m_nLastActivityUs, __ATOMIC_RELAXED);
	// Final dump + close: stop requested, or 10 s of silence with a
	// quiescent H8, once the session saw activity. The final dump
	// bypasses the 2 s dump cooldown: it is the last evidence.
	const bool bFinal = bActive &&
		(bStopReq || (bQuiescent && (nNowUs - nLastAct >= AutoStopTimeoutUs)));
	// The two features can both write in one call (a RAM dump and a
	// trace section); the outcome merges them, with a failure
	// winning over a dump (the LCD reports the failure).
	bool bDumped = false;
	bool bFailed = false;
	u8 nReasonsOut = 0;
	auto Finish = [&]() -> TDrainOutcome
	{
		if (bFailed)
			Outcome.Event = TDrainEvent::Failed;
		else if (bDumped)
		{
			Outcome.Event = TDrainEvent::Dumped;
			Outcome.nReasons = nReasonsOut;
		}
		return Outcome;
	};
	// RAM dumps first (core 1): Ready slots -> SD:/mu50-ramdump_N.bin
	// + summary line each in mu50-trace.log. Not rate-limited (the
	// slots hold the snapshots until this runs, and dumps are
	// infrequent). Runs even when the trace itself is off.
	if (m_bRamDumpEnabled && !m_bFileBroken)
	{
		const bool bWrote = WriteRamDumps();
		if (bWrote)
		{
			bDumped = true;
			nReasonsOut = static_cast<u8>(nReasonsOut | ReasonRamDump);
		}
		if (m_bFileBroken)
		{
			// WriteRamDumps sets it on an SD error (a dump may
			// still have landed first; the failure wins).
			bFailed = true;
		}
		// No Ready slots is not a failure: nothing to do.
	}
	// Note-on/note-off pair lines (core 1): every undumped entry
	// as P lines into mu50-trace.log. Not rate-limited: it runs
	// on every Drain call, so the ring is continuously drained
	// and a long song cannot fill it. Runs even when the trace
	// itself is off, like the RAM dumps above.
	if (m_bPairsEnabled && !m_bFileBroken)
	{
		const bool bWrote = WritePairs();
		if (bWrote)
		{
			bDumped = true;
			nReasonsOut = static_cast<u8>(nReasonsOut | ReasonPairs);
		}
		if (m_bFileBroken)
		{
			// WritePairs sets it on an SD error (pair lines
			// may still have landed first; the failure wins).
			bFailed = true;
		}
		// No undumped entries is not a failure: nothing to do.
	}
	if (!m_bEnabled)
	{
		// Ramdump-only mode: no trace sections. Finalize (close
		// the trace file the summaries went into) on auto-stop /
		// stop request, and reset for the next session.
		if (bFinal)
		{
			CloseFile();
			__atomic_store_n(&m_bStopRequested, false, __ATOMIC_RELEASE);
			__atomic_store_n(&m_bSessionActive, false, __ATOMIC_RELEASE);
			m_nLastDumpUs = 0;
		}
		return Finish();
	}
	u8 nPending = __atomic_load_n(&m_nPendingReasons, __ATOMIC_RELAXED);
	if (bFinal)
	{
		if (m_bFileBroken)
		{
			// The SD failed earlier this session: nothing more
			// can be written; just reset for the next session.
			__atomic_store_n(&m_bStopRequested, false, __ATOMIC_RELEASE);
			__atomic_store_n(&m_bSessionActive, false, __ATOMIC_RELEASE);
			m_bFileBroken = false;
			m_nLastDumpUs = 0;
			return Finish();
		}
		const u8 nReasons = static_cast<u8>(nPending | ReasonAutoStop);
		// Clear only the bits that were pending when read: a
		// trigger arriving during the dump keeps its bit.
		__atomic_fetch_and(&m_nPendingReasons, static_cast<u8>(~nPending), __ATOMIC_RELAXED);
		if (WriteDump(nReasons, true))
		{
			bDumped = true;
			nReasonsOut = static_cast<u8>(nReasonsOut | nReasons);
		}
		else
		{
			bFailed = true;
			m_bFileBroken = true;
		}
		__atomic_store_n(&m_bStopRequested, false, __ATOMIC_RELEASE);
		__atomic_store_n(&m_bSessionActive, false, __ATOMIC_RELEASE);
		m_nLastDumpUs = 0;
		return Finish();
	}
	if (nPending == 0 || m_bFileBroken)
		return Finish();
	// Rate-limit: one dump per 2 s (the first dump is immediate).
	// The counters and the 0x3f log are cumulative and kept whole,
	// so a delayed dump loses nothing but the W window slides.
	// (The RAM dumps above are not rate-limited: their slots hold
	// the snapshots, so a delayed write loses nothing either.)
	if (m_nDumpCount > 0 && (nNowUs - m_nLastDumpUs < DumpCooldownUs))
		return Finish();
	__atomic_fetch_and(&m_nPendingReasons, static_cast<u8>(~nPending), __ATOMIC_RELAXED);
	if (WriteDump(nPending, false))
	{
		m_nLastDumpUs = nNowUs;
		bDumped = true;
		nReasonsOut = static_cast<u8>(nReasonsOut | nPending);
	}
	else
	{
		bFailed = true;
		m_bFileBroken = true;
	}
	return Finish();
}

bool CMU50Trace::WriteLine(const char* pLine)
{
	UINT nWritten = 0;
	if (f_write(&m_File, pLine, static_cast<UINT>(strlen(pLine)), &nWritten) != FR_OK)
		return false;
	return nWritten == strlen(pLine);
}

bool CMU50Trace::WriteText(const char* pText, size_t nBytes)
{
	UINT nWritten = 0;
	if (f_write(&m_File, pText, static_cast<UINT>(nBytes), &nWritten) != FR_OK)
		return false;
	return nWritten == nBytes;
}

void CMU50Trace::CloseFile()
{
	if (m_bFileOpen)
	{
		f_close(&m_File);
		m_bFileOpen = false;
	}
}

bool CMU50Trace::OpenTraceFile()
{
	if (m_bFileOpen)
		return true;
	if (f_open(&m_File, "SD:/mu50-trace.log", FA_WRITE | FA_OPEN_ALWAYS) != FR_OK)
	{
		CDiagLog::Get().LogLine("mu50 trace open failed");
		return false;
	}
	if (f_lseek(&m_File, f_size(&m_File)) != FR_OK)
	{
		CDiagLog::Get().LogLine("mu50 trace seek failed");
		CloseFile();
		return false;
	}
	m_bFileOpen = true;
	return true;
}

// RAM-dump trigger reason names (the summary line's reason field;
// '+'-joined, same shape as the dump-section header).
static void FormatRamDumpReason(u8 nReason, char* pBuf, size_t nSize)
{
	pBuf[0] = '\0';
	if (nReason & CMU50Trace::RamDumpNoteOn)
		strcat(pBuf, "noteon+");
	if (nReason & CMU50Trace::RamDumpNoteOffPre)
		strcat(pBuf, "noteoff-pre+");
	if (nReason & CMU50Trace::RamDumpNoteOffPost)
		strcat(pBuf, "noteoff-post+");
	if (nReason & CMU50Trace::RamDumpPanic)
		strcat(pBuf, "panic+");
	if (nReason & CMU50Trace::RamDumpPeriodic)
		strcat(pBuf, "periodic+");
	const size_t nLen = strlen(pBuf);
	if (nLen > 0)
		pBuf[nLen - 1] = '\0';	// drop the trailing '+'
	else
	{
		strncpy(pBuf, "none", nSize - 1);
		pBuf[nSize - 1] = '\0';
	}
}

bool CMU50Trace::WriteRamDumps()
{
	// Drain only, core 1. Write every Ready slot, lowest capture
	// index first (the audio thread claims the first Free slot, so
	// Ready slots can arrive out of order; the files are numbered
	// in capture order). Returns true if at least one dump was
	// written. On an SD error the failing slot is dropped, further
	// dumps are skipped this session (m_bFileBroken, reset on the
	// final dump like the trace file), and false is returned only
	// when nothing was written at all -- a partial write still
	// counts as dumped, and the caller also sees m_bFileBroken.
	bool bAny = false;
	for (;;)
	{
		int nSlot = -1;
		u64 nBest = ~0ULL;
		m_RamDumpLock.Acquire();
		for (size_t i = 0; i < RamDumpSlots; ++i)
		{
			if (m_RamDumpSlots[i].nState == 2 && m_RamDumpSlots[i].nIndex < nBest)
			{
				nBest = m_RamDumpSlots[i].nIndex;
				nSlot = static_cast<int>(i);
			}
		}
		m_RamDumpLock.Release();
		if (nSlot < 0)
			break;
		TRamDumpSlot& Slot = m_RamDumpSlots[nSlot];
		if (!WriteRamDumpSlot(Slot))
		{
			// SD error: drop this slot, stop this session.
			m_RamDumpLock.Acquire();
			Slot.nState = 0;
			m_RamDumpLock.Release();
			m_bFileBroken = true;
			break;
		}
		++m_nRamDumpWritten;
		bAny = true;
		// Free the slot (Drain only under the lock; the audio
		// thread only claims state-0 slots, so this cannot race
		// a fill).
		m_RamDumpLock.Acquire();
		Slot.nState = 0;
		m_RamDumpLock.Release();
	}
	return bAny;
}

bool CMU50Trace::WriteRamDumpSlot(TRamDumpSlot& Slot)
{
	// Drain only, core 1. The .bin is a separate file from the
	// trace log (a local FIL, not m_File); the summary line goes
	// into mu50-trace.log via the shared open helper, so both
	// features append to the same file position.
	char sName[32];
	snprintf(sName, sizeof sName, "SD:/mu50-ramdump_%llu.bin",
	         static_cast<unsigned long long>(Slot.nIndex));
	FIL BinFile;
	if (f_open(&BinFile, sName, FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
	{
		CDiagLog::Get().LogLine("mu50 ramdump open failed");
		return false;
	}
	UINT nWritten = 0;
	if (f_write(&BinFile, Slot.pData, RamDumpBytes, &nWritten) != FR_OK ||
	    nWritten != RamDumpBytes)
	{
		f_close(&BinFile);
		CDiagLog::Get().LogLine("mu50 ramdump write failed");
		return false;
	}
	if (f_sync(&BinFile) != FR_OK)
	{
		f_close(&BinFile);
		CDiagLog::Get().LogLine("mu50 ramdump sync failed");
		return false;
	}
	f_close(&BinFile);
	// Summary line (the readable answer: voice 28's record and
	// the 32-voice active-flag mask, so the flag question needs
	// no binary parse). f_sync after the line: each dump is
	// durable even if the Pi loses power before the final close.
	if (!OpenTraceFile())
		return false;
	char sReasons[64];
	FormatRamDumpReason(Slot.nReason, sReasons, sizeof sReasons);
	char sLine[256];
	snprintf(sLine, sizeof sLine,
	         "D %llu %s cycle=%llu v28ch=%u v28pitch=%u v28flag=%u active=0x%08x file=mu50-ramdump_%llu.bin\n",
	         static_cast<unsigned long long>(Slot.nIndex),
	         sReasons,
	         static_cast<unsigned long long>(Slot.nCycle),
	         static_cast<unsigned>(Slot.nV28Chan),
	         static_cast<unsigned>(Slot.nV28Pitch),
	         static_cast<unsigned>(Slot.nV28Flag),
	         static_cast<unsigned>(Slot.nFlagMask),
	         static_cast<unsigned long long>(Slot.nIndex));
	if (!WriteLine(sLine))
	{
		CDiagLog::Get().LogLine("mu50 ramdump summary failed");
		return false;
	}
	if (f_sync(&m_File) != FR_OK)
	{
		CDiagLog::Get().LogLine("mu50 ramdump log sync failed");
		return false;
	}
	return true;
}

bool CMU50Trace::WritePairs()
{
	// Drain only, core 1. Write every undumped pair entry as a P
	// line into mu50-trace.log (appended at the current file
	// position, so P lines interleave with D lines and trace dump
	// sections in Drain order; all are timestamped by H8 cycle,
	// so they correlate). Returns true when at least one line was
	// written. On an SD error it sets m_bFileBroken and returns
	// false (the entries stay undumped but are not retried this
	// session -- the file is broken, and Drain resets on the
	// final dump like the trace file). The f_sync is rate-limited
	// to one per 2 s (the dump cooldown): per-write syncs would
	// cost an SD flush per Drain call at ~24 pair lines/s, while
	// the final dump's f_sync still makes the whole log durable
	// at session end.
	const u64 nIn = __atomic_load_n(&m_nPairIn, __ATOMIC_ACQUIRE);
	if (nIn <= m_nPairDumped)
		return false;
	if (!OpenTraceFile())
	{
		m_bFileBroken = true;
		return false;
	}
	char sChunkBuf[4096];
	size_t nChunkLen = 0;
	char sLine[128];
	for (u64 i = m_nPairDumped; i < nIn; ++i)
	{
		const TPairEntry& P = m_pPairLog[i];
		int nLine = 0;
		switch (P.nKind)
		{
		case PairOn:
			nLine = snprintf(sLine, sizeof sLine, "P ON %llu %u %u %u %d\n",
			                 static_cast<unsigned long long>(P.nCycle),
			                 static_cast<unsigned>(P.nChan),
			                 static_cast<unsigned>(P.nPitch),
			                 static_cast<unsigned>(P.nVel),
			                 static_cast<int>(P.nVoice));
			break;
		case PairOff:
			nLine = snprintf(sLine, sizeof sLine, "P OFF %llu %u %u %d %u %llu\n",
			                 static_cast<unsigned long long>(P.nCycle),
			                 static_cast<unsigned>(P.nChan),
			                 static_cast<unsigned>(P.nPitch),
			                 static_cast<int>(P.nVoice),
			                 static_cast<unsigned>(P.bReleaseIssued),
			                 static_cast<unsigned long long>(P.nReleaseCycle));
			break;
		case PairSilent:
		default:
			nLine = snprintf(sLine, sizeof sLine, "P SILENT %llu %d %u %u\n",
			                 static_cast<unsigned long long>(P.nCycle),
			                 static_cast<int>(P.nVoice),
			                 static_cast<unsigned>(P.nChan),
			                 static_cast<unsigned>(P.nPitch));
			break;
		}
		if (nLine < 0 || nChunkLen + static_cast<size_t>(nLine) >= sizeof sChunkBuf)
		{
			if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
			{
				m_bFileBroken = true;
				return false;
			}
			nChunkLen = 0;
		}
		memcpy(sChunkBuf + nChunkLen, sLine, static_cast<size_t>(nLine));
		nChunkLen += static_cast<size_t>(nLine);
	}
	if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
	{
		m_bFileBroken = true;
		return false;
	}
	m_nPairDumped = nIn;
	const u64 nNowUs = CTimer::Get()->GetClockTicks();
	if (m_nPairLastSyncUs == 0 || nNowUs - m_nPairLastSyncUs >= DumpCooldownUs)
	{
		if (f_sync(&m_File) != FR_OK)
		{
			CDiagLog::Get().LogLine("mu50 pairs sync failed");
			m_bFileBroken = true;
			return false;
		}
		m_nPairLastSyncUs = nNowUs;
	}
	return true;
}

u64 CMU50Trace::GetPairsLogged() const
{
	return __atomic_load_n(&m_nPairIn, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetPairsDropped() const
{
	return __atomic_load_n(&m_nPairDropped, __ATOMIC_RELAXED);
}

bool CMU50Trace::GetPairEntry(u64 nIndex, u8& nKind, u64& nCycle, u8& nChan,
                              u8& nPitch, u8& nVel, s8& nVoice,
                              u8& bReleaseIssued, u64& nReleaseCycle)
{
	if (!m_bPairsEnabled)
		return false;
	// Only entries the audio thread has fully appended (the
	// RELEASE store of m_nPairIn publishes them). Single-threaded
	// use only: the host test reads after Render, never while
	// Drain is writing (the host test never calls Drain).
	if (nIndex >= __atomic_load_n(&m_nPairIn, __ATOMIC_ACQUIRE))
		return false;
	const TPairEntry& P = m_pPairLog[nIndex];
	nKind = P.nKind;
	nCycle = P.nCycle;
	nChan = P.nChan;
	nPitch = P.nPitch;
	nVel = P.nVel;
	nVoice = P.nVoice;
	bReleaseIssued = P.bReleaseIssued;
	nReleaseCycle = P.nReleaseCycle;
	return true;
}

u64 CMU50Trace::GetRamDumps() const
{
	return __atomic_load_n(&m_nRamDumpSubmitted, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetRamDumpDropped() const
{
	return __atomic_load_n(&m_nRamDumpDropped, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetRamDumpWritten() const
{
	return __atomic_load_n(&m_nRamDumpWritten, __ATOMIC_RELAXED);
}

bool CMU50Trace::GetRamDumpSummary(u64 nIndex, u8& nReason, u64& nCycle,
                                   u8& nV28Chan, u8& nV28Pitch, u8& nV28Flag,
                                   u32& nFlagMask)
{
	if (!m_bRamDumpEnabled)
		return false;
	// Only state-2 (ready) slots: their metadata was written
	// before the state transition, so a ready slot is fully
	// submitted. A state-1 (filling) slot's metadata is not set
	// yet; a freed slot's index is stale.
	m_RamDumpLock.Acquire();
	for (size_t i = 0; i < RamDumpSlots; ++i)
	{
		const TRamDumpSlot& Slot = m_RamDumpSlots[i];
		if (Slot.nState == 2 && Slot.nIndex == nIndex)
		{
			nReason = Slot.nReason;
			nCycle = Slot.nCycle;
			nV28Chan = Slot.nV28Chan;
			nV28Pitch = Slot.nV28Pitch;
			nV28Flag = Slot.nV28Flag;
			nFlagMask = Slot.nFlagMask;
			m_RamDumpLock.Release();
			return true;
		}
	}
	m_RamDumpLock.Release();
	return false;
}

bool CMU50Trace::WriteDump(u8 nReasons, bool bFinal)
{
	// Open (append) on the first dump of the boot: FA_OPEN_ALWAYS
	// creates the file, or opens the existing one; f_lseek to the
	// end keeps earlier boots' dumps. The file stays open until the
	// final dump, f_sync per section. (Shared with the RAM-dump
	// writer via OpenTraceFile: both append to the same file.)
	if (!OpenTraceFile())
		return false;
	// Swap the W-ring halves under the ring lock (microseconds):
	// the frozen half's [out, in) window is stable from here on,
	// because the producer is on the other half.
	unsigned nFrozen = 0;
	u64 nWIn = 0;
	u64 nWOut = 0;
	m_RingLock.Acquire();
	nFrozen = m_nActiveHalf;
	m_nActiveHalf = 1 - m_nActiveHalf;
	nWIn = m_nWIn[nFrozen];
	nWOut = m_nWOut[nFrozen];
	m_RingLock.Release();

	char sLine[512];
	// Reason names for the header.
	char sReasons[64];
	sReasons[0] = '\0';
	if (nReasons & ReasonOverrun)
		strcat(sReasons, "overrun+");
	if (nReasons & ReasonEnv0x3f)
		strcat(sReasons, "0x3f+");
	if (nReasons & ReasonStuckVoice)
		strcat(sReasons, "stuck+");
	if (nReasons & ReasonRamDump)
		strcat(sReasons, "ramdump+");
	if (nReasons & ReasonAutoStop)
		strcat(sReasons, "autostop+");
	const size_t nRLen = strlen(sReasons);
	if (nRLen > 0)
		sReasons[nRLen - 1] = '\0';	// drop the trailing '+'
	else
		strcpy(sReasons, "none");
	snprintf(sLine, sizeof sLine,
	         "# --- mu50-trace dump %llu reason=%s t=%llums%s ---\n",
	         static_cast<unsigned long long>(m_nDumpCount + 1),
	         sReasons,
	         static_cast<unsigned long long>(CTimer::Get()->GetClockTicks() / 1000),
	         bFinal ? " final" : "");
	if (!WriteLine(sLine))
		goto fail;
	snprintf(sLine, sizeof sLine,
	         "# counters: uart_overrun=%llu uart_framing=%llu uart_break=%llu uart_parity=%llu sci_overrun=%llu sci_depth_max=%llu midi_bytes=%llu (serial=%llu usb=%llu ringbuf=%llu) w_entries=%llu r_entries=%llu r_dropped=%llu stuck=%llu stuck_dropped=%llu dumps=%llu pairs=%llu pairs_dropped=%llu\n",
	         static_cast<unsigned long long>(__atomic_load_n(&m_nUartOverruns, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nUartFraming, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nUartBreak, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nUartParity, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nSciOverruns, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nSciDepthMax, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nMidiBytes, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nMidiBytesSerial, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nMidiBytesUsb, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nMidiBytesRingBuf, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nWEntries, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nREntries, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nRDropped, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nStuckReports, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nStuckDropped, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(m_nDumpCount),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nPairIn, __ATOMIC_RELAXED)),
	         static_cast<unsigned long long>(__atomic_load_n(&m_nPairDropped, __ATOMIC_RELAXED)));
	if (!WriteLine(sLine))
		goto fail;
	{
		// Chunk histogram: buckets <64, 64-127, 128-191, 192-255,
		// 256-383, 384-511, 512-767, 768-1023, 1024-2047, >=2048.
		const u64 nTotal = __atomic_load_n(&m_nChunkTotal, __ATOMIC_RELAXED);
		snprintf(sLine, sizeof sLine,
		         "# chunks: n=%llu min=%llu max=%llu buckets=%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
		         static_cast<unsigned long long>(nTotal),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkMin, __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkMax, __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[0], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[1], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[2], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[3], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[4], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[5], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[6], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[7], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[8], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nChunkBuckets[9], __ATOMIC_RELAXED)));
		if (!WriteLine(sLine))
			goto fail;
		// Last 256 chunk values, in order (oldest first).
		char sChunkBuf[4096];
		size_t nChunkLen = 0;
		sChunkBuf[0] = '\0';
		const u64 nLastIn = __atomic_load_n(&m_nChunkLastIn, __ATOMIC_ACQUIRE);
		const u64 nLastCount = nLastIn < ChunkLastN ? nLastIn : ChunkLastN;
		nChunkLen += static_cast<size_t>(snprintf(sChunkBuf + nChunkLen,
			sizeof sChunkBuf - nChunkLen, "# chunks last%llu:",
			static_cast<unsigned long long>(nLastCount)));
		for (u64 i = 0; i < nLastCount; ++i)
		{
			const u16 nVal = m_nChunkLast[(nLastIn - nLastCount + i) % ChunkLastN];
			if (nChunkLen > sizeof sChunkBuf - 16)
			{
				// Flush mid-list; the next chunk continues the line.
				if (!WriteText(sChunkBuf, nChunkLen))
					goto fail;
				nChunkLen = 0;
			}
			nChunkLen += static_cast<size_t>(snprintf(sChunkBuf + nChunkLen,
				sizeof sChunkBuf - nChunkLen, " %u", static_cast<unsigned>(nVal)));
		}
		nChunkLen += static_cast<size_t>(snprintf(sChunkBuf + nChunkLen,
			sizeof sChunkBuf - nChunkLen, "\n"));
		if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
			goto fail;
	}
	{
		// SCI depth histogram: buckets 0, 1-8, 9-32, 33-128, 129-512,
		// 513-2048, 2049+.
		snprintf(sLine, sizeof sLine,
		         "# sci depth: max=%llu buckets=%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciDepthMax, __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[0], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[1], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[2], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[3], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[4], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[5], __ATOMIC_RELAXED)),
		         static_cast<unsigned long long>(__atomic_load_n(&m_nSciBuckets[6], __ATOMIC_RELAXED)));
		if (!WriteLine(sLine))
			goto fail;
	}
	{
		// 0x3f reads since the last dump (host format:
		// R cycle voice value snapSeq keyOnSeq relSeq released src).
		const u64 nRIn = __atomic_load_n(&m_nRIn, __ATOMIC_ACQUIRE);
		char sChunkBuf[4096];
		size_t nChunkLen = 0;
		for (u64 i = m_nRDumped; i < nRIn; ++i)
		{
			const TTraceR& R = m_pRLog[i];
			const int nLine = snprintf(sLine, sizeof sLine,
				"R %llu %u %02x %llu %llu %llu %u %u\n",
				static_cast<unsigned long long>(R.nCycle),
				static_cast<unsigned>(R.nVoice),
				static_cast<unsigned>(R.nValue),
				static_cast<unsigned long long>(R.nSnapSeq),
				static_cast<unsigned long long>(R.nKeyOnSeq),
				static_cast<unsigned long long>(R.nRelSeq),
				static_cast<unsigned>(R.bReleased),
				static_cast<unsigned>(R.nSrc));
			if (nLine < 0 || nChunkLen + static_cast<size_t>(nLine) >= sizeof sChunkBuf)
			{
				if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
					goto fail;
				nChunkLen = 0;
			}
			memcpy(sChunkBuf + nChunkLen, sLine, static_cast<size_t>(nLine));
			nChunkLen += static_cast<size_t>(nLine);
		}
		if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
			goto fail;
		m_nRDumped = nRIn;
	}
	{
		// Stuck-voice reports since the last dump:
		// S cycle voice envelope release_cycle reason
		// (reason 0 = audible after release, 1 = audible, never
		// released; release_cycle is 0 for reason 1). The reason
		// is a trailing field: a 4-field reader still parses the
		// first four fields unchanged.
		const u64 nStuckIn = __atomic_load_n(&m_nStuckIn, __ATOMIC_ACQUIRE);
		for (u64 i = m_nStuckDumped; i < nStuckIn; ++i)
		{
			const TStuckVoice& S = m_pStuckLog[i];
			snprintf(sLine, sizeof sLine, "S %llu %u %02x %llu %u\n",
			         static_cast<unsigned long long>(S.nCycle),
			         static_cast<unsigned>(S.nVoice),
			         static_cast<unsigned>(S.nEnvelope),
			         static_cast<unsigned long long>(S.nReleaseCycle),
			         static_cast<unsigned>(S.nReason));
			if (!WriteLine(sLine))
				goto fail;
		}
		m_nStuckDumped = nStuckIn;
	}
	{
		// W writes in the frozen half's window (host format:
		// W cycle addr data wseq), oldest first.
		char sChunkBuf[4096];
		size_t nChunkLen = 0;
		for (u64 i = nWOut; i < nWIn; ++i)
		{
			const TTraceW& W = m_pWRing[nFrozen][i % WEntriesPerHalf];
			const int nLine = snprintf(sLine, sizeof sLine,
				"W %llu %04x %02x %llu\n",
				static_cast<unsigned long long>(W.nCycle),
				static_cast<unsigned>(W.nAddr),
				static_cast<unsigned>(W.nData),
				static_cast<unsigned long long>(W.nWSeq));
			if (nLine < 0 || nChunkLen + static_cast<size_t>(nLine) >= sizeof sChunkBuf)
			{
				if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
					goto fail;
				nChunkLen = 0;
			}
			memcpy(sChunkBuf + nChunkLen, sLine, static_cast<size_t>(nLine));
			nChunkLen += static_cast<size_t>(nLine);
		}
		if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
			goto fail;
		// The frozen half is consumed: mark it empty under the ring
		// lock so the producer resumes it with full capacity.
		m_RingLock.Acquire();
		m_nWOut[nFrozen] = nWIn;
		m_RingLock.Release();
	}
	{
		// Received MIDI bytes since the last dump (hex, 32/line),
		// in arrival order. If the producer lapped the 32 KiB ring
		// since the last dump, only the last 32 KiB survive.
		const u64 nMidiIn = __atomic_load_n(&m_nMidiIn, __ATOMIC_ACQUIRE);
		u64 nStart = m_nMidiDumped;
		if (nMidiIn - nStart > MidiRingBytes)
			nStart = nMidiIn - MidiRingBytes;
		char sChunkBuf[4096];
		size_t nChunkLen = 0;
		size_t nLineBytes = 0;
		for (u64 i = nStart; i < nMidiIn; ++i)
		{
			const u8 nByte = m_pMidiRing[i % MidiRingBytes];
			if (nLineBytes == 0)
			{
				const int nLine = snprintf(sLine, sizeof sLine, "M");
				memcpy(sChunkBuf + nChunkLen, sLine, static_cast<size_t>(nLine));
				nChunkLen += static_cast<size_t>(nLine);
			}
			const int nLine = snprintf(sLine, sizeof sLine, " %02x",
			                           static_cast<unsigned>(nByte));
			if (nChunkLen + static_cast<size_t>(nLine) >= sizeof sChunkBuf - 1)
			{
				if (!WriteText(sChunkBuf, nChunkLen))
					goto fail;
				nChunkLen = 0;
			}
			memcpy(sChunkBuf + nChunkLen, sLine, static_cast<size_t>(nLine));
			nChunkLen += static_cast<size_t>(nLine);
			if (++nLineBytes == 32)
			{
				memcpy(sChunkBuf + nChunkLen, "\n", 1);
				nChunkLen += 1;
				nLineBytes = 0;
			}
		}
		if (nLineBytes > 0)
		{
			memcpy(sChunkBuf + nChunkLen, "\n", 1);
			nChunkLen += 1;
		}
		if (nChunkLen > 0 && !WriteText(sChunkBuf, nChunkLen))
			goto fail;
		m_nMidiDumped = nMidiIn;
	}
	snprintf(sLine, sizeof sLine, "# --- end dump %llu ---\n",
	         static_cast<unsigned long long>(m_nDumpCount + 1));
	if (!WriteLine(sLine))
		goto fail;
	if (f_sync(&m_File) != FR_OK)
	{
		CDiagLog::Get().LogLine("mu50 trace sync failed");
		goto fail;
	}
	++m_nDumpCount;
	if (bFinal)
		CloseFile();
	return true;

fail:
	CDiagLog::Get().LogLine("mu50 trace write failed");
	CloseFile();
	return false;
}

u64 CMU50Trace::GetUartOverruns() const
{
	return __atomic_load_n(&m_nUartOverruns, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetSciOverruns() const
{
	return __atomic_load_n(&m_nSciOverruns, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetEnv0x3fReads() const
{
	return __atomic_load_n(&m_nREntries, __ATOMIC_RELAXED);
}

u64 CMU50Trace::GetWEntries() const
{
	return __atomic_load_n(&m_nWEntries, __ATOMIC_RELAXED);
}

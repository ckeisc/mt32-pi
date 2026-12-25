
//
// mu50trace.h
//
// mt32-pi - A baremetal MIDI synthesizer for Raspberry Pi
// Copyright (C) 2020-2023 Dale Whinham <daleyo@gmail.com>
//
// This file is part of mt32-pi.
//
// mt32-pi is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version.
//
// mt32-pi is distributed in the hope that it will be useful, but WITHOUT ANY
// WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
// FOR A PARTICULAR PURPOSE. See the GNU General Public License for more
// details.
//
// You should have received a copy of the GNU General Public License along with
// mt32-pi. If not, see <http://www.gnu.org/licenses/>.
//

//
// MU50 Pi-side trace: the evidence for the E1M1 hung-notes investigation
// that the host cannot produce.
//
// The host repro came back NO REPRO in every configuration (chunk size,
// worker throttle, snapshot lag), so the hang lives in something the
// host does not replicate. The remaining candidates, in order:
//   1. MIDI byte loss on the Pi's UART path -- a note-off dropped at the
//      UART RX FIFO or the H8 SCI queue during a dense burst, invisible
//      to the diag counters (which cover only mt32-pi's staging queues)
//      and to the host (which has no UART).
//   2. The Pi's actual Render chunk distribution (the host's uniform
//      [128,512] model is a guess).
//   3. The 0x3f envelope-status hole firing more often on the Pi.
//
// This class logs, in RAM, timestamped by H8 cycle + block seq:
//   (a) UART RX error counts (overrun / framing / break / parity --
//       the Circle serial driver reports them, and a lost byte never
//       reaches the diag counters), H8 SCI queue overruns, and the
//       SCI queue depth at each AdvanceH8 (max + histogram); plus the
//       raw MIDI bytes as received, in a small ring, so a lost note-off
//       can be matched to a hanging voice.
//   (b) Every 0x01 envelope-status read returning 0x3f, with voice,
//       snapSeq, keyOnSeq, relSeq, released, and source (overlay vs
//       snapshot) -- the same fields and the same text format as the
//       host trace (mu50synth_trace.cpp), so the Pi log is directly
//       comparable to the host log.
//   (c) The actual Render nFrames values (chunk-size histogram + the
//       last 256 values).
//   (d) The same W-write log as the host trace (cycle, addr, data,
//       wseq) in a ring, dumped on trigger.
//
// A separate feature from the diagnostic log (CDiagLog) AND from the
// output capture (COutputCapture): own rings, own file, own lock, own
// drain. Nothing here touches either of those, and neither touches
// this. It exists only to answer which of the three hypotheses above
// the Pi actually exhibits.
//
// Threading (the diag log's proven shape, not its code path):
//   * Producers (audio thread Core 2, MIDI thread Core 0) only write
//     into heap RAM rings / atomic counters -- NEVER any SD I/O, never
//     a lock held across I/O. The W ring is double-buffered: the
//     producer pushes into one half while Drain reads the frozen
//     half; the only lock is a spinlock held for one push / one swap
//     (microseconds), never across SD I/O. The other logs are
//     single-producer with release/acquire index discipline, so they
//     need no lock at all.
//   * Consumer: Core 1 (CMT32Pi::UITask, alongside CDiagLog::Drain
//     and COutputCapture::Drain) pops the rings and appends text
//     sections to SD:/mu50-trace.log, f_sync per dump, under a FatFs
//     guard lock. Only Drain() touches the file.
//   * A full ring DROPS the oldest entries (W ring, MIDI bytes) or
//     stops appending and counts the overflow (0x3f log, stuck
//     reports) instead of blocking a producer.
//
// Triggers (dump the ring to SD): (i) any UART RX overrun or SCI
// queue overrun; (ii) any 0x3f envelope read; (iii) a voice still
// sounding >5 s after its release write, or >5 s after key-on with
// no release write at all (audible envelope level only -- 0xff is a
// properly silenced voice, not stuck). Dumps are rate-limited to
// one per 2 s (the counters and the 0x3f log are cumulative and kept
// whole, so a delayed dump loses nothing but the W window slides);
// the W ring is swapped on every dump, so each dump covers the
// window since the previous one. Auto-stop: a final dump + file
// close after the song ends + 10 s of silence and a quiescent H8,
// mirroring the capture auto-stop (5 s silence + quiescent).
//
// What settles it: UART overrun > 0 during E1M1 and a lost byte
// matching a hanging voice -> the fix is in the UART/SCI path, not
// the synth. Overruns 0 and 0x3f reads frequent on the Pi -> the
// fix is the overlay equality case. Neither fires -> the hang is in
// the firmware's voice-table logic and the W log around a hang is
// the next evidence.
//
// RAM: two 1 MiB W-ring halves + 4096-entry 0x3f log (~160 KiB) +
// 32 KiB MIDI-bytes ring (heap-allocated at Initialize -- NOT
// static arrays, so they do not count against the kernel image
// size guard). The Pi Zero 2 W heap is ~470 MB. The diag log's
// heap_free_low_kb number is NOT a budget: it is only the
// never-bumped tail of Circle's bump allocator, not total free RAM.
//
// Gated by [mu50_trace] enabled in mt32-pi.cfg; DEFAULT OFF. When
// disabled, Initialize() allocates nothing and every method is a
// no-op, so a normal kernel neither writes trace logs nor pays the
// hooks.
//

#ifndef _mu50trace_h
#define _mu50trace_h

#include <circle/spinlock.h>
#include <circle/types.h>
#include <fatfs/ff.h>

class CMU50Trace
{
public:
	static CMU50Trace& Get();

	// Call once after the config has been loaded and the SD card is
	// mounted (next to COutputCapture::Initialize). Reads the
	// [mu50_trace] flag and allocates the rings. Opens no file;
	// the file is created on the first dump.
	void Initialize();

	bool IsEnabled() const { return m_bEnabled; }

	// Dump trigger reasons (bitmask, OR-accumulate).
	enum TReason : u8
	{
		ReasonOverrun   = 0x01,	// UART RX error or SCI queue overrun
		ReasonEnv0x3f   = 0x02,	// a 0x01 envelope read returned 0x3f
		ReasonStuckVoice = 0x04,	// a voice sounding >5 s after release
		ReasonAutoStop  = 0x08,	// song end + 10 s silence (final dump)
		ReasonRamDump   = 0x10,	// a work-RAM dump was written (see below)
		ReasonPairs     = 0x20	// note-on/note-off pair lines were written
	};

	// Note-on/note-off pair log (RAMDUMP_RESULT §3): a compact
	// per-note lifecycle log so a lost note-off can be traced to
	// its exact step -- the table lookup, the release write, or
	// the decay to silence. The synth (audio thread) tracks each
	// MIDI note and logs three line kinds into a structured ring;
	// Drain (core 1) formats them as P lines into mu50-trace.log:
	//   P ON <cycle> <ch> <pitch> <vel> <voice>
	//     the key-on trigger's cycle and the voice the firmware
	//     allocated (voice -1 = the key-on was never observed).
	//   P OFF <cycle> <ch> <pitch> <voice_found> <release_issued> <release_cycle>
	//     the note-off's drain cycle, the voice the table lookup
	//     would find (scan 0->31, flag=1 AND matching (ch,pitch);
	//     -1 = no voice), 1 when a release W write (reg 0x28 bit
	//     7) for that voice followed within the window (50 ms of
	//     H8 cycles, covering the SCI backlog), and its cycle
	//     (0 when no release). The release_cycle is a trailing
	//     field: a 5-field reader still parses the first five
	//     fields unchanged.
	//   P SILENT <cycle> <voice> <ch> <pitch>
	//     a released voice reached silence (envelope DECAY_DONE
	//     with level >= 0x800). A released voice with no SILENT
	//     line (and still audible) is a release that was not
	//     processed; the stuck detector covers it as reason 0.
	// Gated by [mu50_pairs] enabled in mt32-pi.cfg; DEFAULT OFF,
	// independent of [mu50_trace] (the P lines land in
	// mu50-trace.log when the trace itself is off, like the D
	// lines). When disabled, LogPair is a no-op and nothing is
	// allocated. The ring is linear-append to its cap, then counts
	// the overflow (like the 0x3f log) instead of dropping --
	// a dropped pair line would break the pairing analysis.
	// Pairing after a run: pair ON/OFF by (channel, pitch) in
	// cycle order. An OFF with release_issued=0 is a lost release:
	// voice_found=-1 means the table lookup failed (flag not set
	// or (ch,pitch) not in the table); a voice found but no
	// release means the firmware found it but did not release it.
	enum TPairKind : u8
	{
		PairOn = 0,	// note-on, voice allocated at the key-on trigger
		PairOff = 1,	// note-off, table lookup + release outcome
		PairSilent = 2	// released voice decayed to silence
	};

	bool IsPairsEnabled() const { return m_bPairsEnabled; }

	// Audio thread (CMU50Synth): append one pair-log entry.
	// nKind is TPairKind; nVoice is the allocated voice (ON),
	// the table lookup's voice (OFF, -1 = none), or the voice
	// that went silent (SILENT); bReleaseIssued and nReleaseCycle
	// are meaningful for OFF only (0 otherwise). No-op unless
	// pairs are enabled. Marks the session active (the Drain
	// auto-stop reads it).
	void LogPair(u64 nCycle, u8 nKind, u8 nChan, u8 nPitch, u8 nVel,
	             s8 nVoice, u8 bReleaseIssued, u64 nReleaseCycle);

	// H8 work-RAM dump (H8TRACE §7): snapshots of the firmware's
	// 64 KiB work RAM (H8 0x200000-0x20FFFF) around the (ch-idx 1,
	// pitch 59) B3 note-on / note-off and the song-end panic, so the
	// Pi-side voice-table flag (+0x7f) is directly observable.
	// The synth (audio thread) requests a snapshot at the AdvanceH8
	// pre/post-step points; the trace copies the RAM into a slot
	// and Drain (core 1) writes it to SD:/mu50-ramdump_N.bin plus a
	// one-line summary (voice 28's +0x78/+0x79/+0x7f and the
	// 32-voice active-flag mask) into mu50-trace.log, so the answer
	// is readable without parsing the binary. Gated by
	// [mu50_ramdump] enabled in mt32-pi.cfg; DEFAULT OFF, and
	// independent of [mu50_trace] (the summary still lands in
	// mu50-trace.log when the trace itself is off). When disabled,
	// SubmitRamDump is a no-op and nothing is allocated.
	//
	// Trigger reason bits (the summary line's reason field; a
	// snapshot can carry several, e.g. noteoff-pre + panic):
	enum TRamDumpReason : u8
	{
		RamDumpNoteOn      = 0x01,	// B3 note-on, post-step (flag should be 1)
		RamDumpNoteOffPre  = 0x02,	// B3 note-off, pre-step (flag just before the scan)
		RamDumpNoteOffPost = 0x04,	// B3 note-off, post-step (flag after the scan)
		RamDumpPanic       = 0x08,	// song-end panic / AllSoundOff, post-step
		RamDumpPeriodic    = 0x10	// 5 s timer after the first note-on, post-step
	};

	bool IsRamDumpEnabled() const { return m_bRamDumpEnabled; }

	// Audio thread (CMU50Synth::AdvanceH8, H8 idle): copy the 64 KiB
	// work-RAM image (H8 0x200000 at offset 0) into a free slot.
	// Returns false when disabled, out of slots, or past the dump
	// cap (counted in GetRamDumpDropped); never blocks, never any
	// SD I/O. The slot's voice-28 bytes and flag mask are read from
	// the image here, at submit time.
	bool SubmitRamDump(u8 nReason, u64 nCycle, const u8* pRam);

	// Stuck-voice threshold: 5 s of H8 cycles at the 10 MHz H8
	// clock. The AdvanceH8 scan (mu50synth.cpp) compares a
	// voice's release cycle against this.
	static constexpr u64 StuckThresholdCycles = 50000000ULL;	// 5 s @ 10 MHz

	// --- Audio-thread producers (Core 2, CMU50Synth) ---
	// Log one H8->SWP write (OnH8SwpWrite, inside if (m_pSynth),
	// same placement as the host trace). nWSeq is
	// m_nNextPublishSeq + 1, as in the host log.
	void LogSwpWrite(u64 nCycle, u16 nAddr, u8 nData, u64 nWSeq);
	// Log one envelope-status read returning 0x3f (OnH8SwpRead,
	// OverlayState lambda, slot 1 only). Same fields and order as
	// the host TTraceR. Also requests a dump (ReasonEnv0x3f).
	void LogEnvRead(u64 nCycle, u8 nVoice, u8 nValue, u64 nSnapSeq,
	                u64 nKeyOnSeq, u64 nRelSeq, bool bReleased, u8 nSrc);
	// Render chunk size (CMU50Synth::Render(float) entry).
	void LogChunk(size_t nFrames);
	// H8 SCI queue depth at each AdvanceH8 (Mu50H8::MidiQueueDepth).
	void LogSciDepth(size_t nDepth);
	// A queue_midi_byte call returned false (DrainMidiStage /
	// QueueMIDIMessageBytes): a byte was dropped at the SCI queue.
	// Also requests a dump (ReasonOverrun).
	void LogSciOverrun();
	// Stuck-voice reasons (S-line field 5; 0 = the original meaning).
	enum TStuckReason : u8
	{
		StuckReleased = 0,	// audible 5 s after its release write
		StuckOrphaned = 1	// audible 5 s after key-on, never released
	};

	// A voice is still sounding 5 s after its release write, or 5 s
	// after key-on with no release write at all (AdvanceH8 scan).
	// nReason is TStuckReason; nReleaseCycle is 0 for orphaned.
	// Also requests a dump (ReasonStuckVoice). Audibility is the
	// envelope level bits only ((env & 0x3f) < 0x20, level < 0x800):
	// 0xff (DECAY_DONE + max attenuation) is properly silent, not
	// stuck -- the old scan's `env != 0x3f` test counted every
	// silenced voice (Dec 25 Pi run: stuck=61, the 16 logged S
	// entries all 0xff).
	void LogStuckVoice(u64 nCycle, u8 nVoice, u8 nEnvelope, u64 nReleaseCycle,
	                   u8 nReason);

	// --- Core-0 producers (CMT32Pi) ---
	// The serial Read returned a negative error (ReceiveSerialMIDI):
	// SERIAL_ERROR_OVERRUN / FRAMING / BREAK / PARITY. An overrun
	// also requests a dump (ReasonOverrun); the other errors are
	// counted only (they corrupt bytes, they do not prove a loss).
	void LogUartError(int nError);
	// Raw MIDI bytes as received (UpdateMIDI, after the read, before
	// parsing, MU50-current gated). nSource: 0 = serial UART,
	// 1 = USB serial, 2 = MIDI ring buffer. Also marks the session
	// active (the bytes are the received stream the file is diffed
	// against).
	void LogMidiBytes(const u8* pData, size_t nBytes, u8 nSource);
	// MIDI thread (CMT32Pi::OnShortMessage / OnSysExMessage): report
	// one message routed to the MU50 synth. Refreshes the activity
	// timestamp the 10 s auto-stop timer reads. No SD I/O here.
	void NoteActivity();

	// Request a dump with the given reasons (any thread). Reasons
	// OR-accumulate into the pending mask; Drain() rate-limits the
	// actual dumps to one per 2 s.
	void RequestDump(u8 nReasons);

	// Request a final dump + file close (e.g. synth switch away
	// from MU50). The file is finalized by the next Drain(); no SD
	// I/O here.
	void RequestStop();

	// Core 1 (CMT32Pi::UITask, next to COutputCapture::Drain):
	// write a pending dump section (rate-limited), and the final
	// dump + close on the auto-stop (10 s silence + quiescent H8)
	// or a stop request, when the session saw activity. bQuiescent
	// is the MU50 H8 quiescence (CMU50Synth::SplitQueuesQuiescent).
	// No-op when disabled.
	//
	// Returns what the UI layer should announce (if anything):
	// Dumped (with the dump's reason mask) when a section was
	// written and synced, Failed when a dump aborts on an SD error.
	// The caller (CMT32Pi::UITask) turns these into LCDLog notices;
	// this class never touches the LCD itself.
	enum class TDrainEvent : u8
	{
		None,
		Dumped,
		Failed
	};
	struct TDrainOutcome
	{
		TDrainEvent Event;
		u8 nReasons;	// TReason mask, valid for Dumped only
	};
	TDrainOutcome Drain(bool bQuiescent);

	// Counters (diag-log reporting; __atomic access).
	u64 GetUartOverruns() const;	// PL011 / driver-ring overruns
	u64 GetSciOverruns() const;	// H8 SCI queue (4096 B) overruns
	u64 GetEnv0x3fReads() const;	// 0x3f envelope reads logged
	u64 GetWEntries() const;	// W writes logged (total)
	u64 GetRamDumps() const;	// work-RAM dumps submitted
	u64 GetRamDumpDropped() const;	// dumps dropped (no slot / cap)
	u64 GetRamDumpWritten() const;	// .bin files written to SD
	u64 GetPairsLogged() const;	// pair-log entries appended
	u64 GetPairsDropped() const;	// pair entries past the cap
	// Test/diagnostic readback: a pair-log entry by index
	// (0-based, per boot). Returns false when no such entry was
	// logged. Single-threaded use only: the host test calls it
	// after Render, never while Drain is writing (the host test
	// never calls Drain). The ring is linear-append, so entries
	// stay readable after Drain.
	bool GetPairEntry(u64 nIndex, u8& nKind, u64& nCycle, u8& nChan,
	                  u8& nPitch, u8& nVel, s8& nVoice,
	                  u8& bReleaseIssued, u64& nReleaseCycle);
	// Test/diagnostic readback: a submitted dump's summary fields
	// by dump index (0-based, per boot). Returns false when no such
	// dump was submitted (or the slot was already freed by Drain).
	// The 64 KiB image is not copied out (it stays in the slot
	// until Drain frees it). Single-threaded use only: the host
	// test calls it after Render, never while the audio thread is
	// submitting or Drain is freeing.
	bool GetRamDumpSummary(u64 nIndex, u8& nReason, u64& nCycle,
	                       u8& nV28Chan, u8& nV28Pitch, u8& nV28Flag,
	                       u32& nFlagMask);

private:
	CMU50Trace();

	// One W-write log entry: the host TTraceW, same field order
	// (cycle, addr, data, wseq) so the Pi text dump matches the
	// host format exactly (W %llu %04x %02x %llu).
	struct TTraceW
	{
		u64 nCycle;
		u16 nAddr;
		u8 nData;
		u64 nWSeq;
	};
	// One 0x3f envelope-read entry: the host TTraceR, same field
	// order (cycle, voice, value, snapSeq, keyOnSeq, relSeq,
	// released, src) so the Pi text dump matches the host format
	// (R %llu %u %02x %llu %llu %llu %u %u).
	struct TTraceR
	{
		u64 nCycle;
		u8 nVoice;
		u8 nValue;
		u64 nSnapSeq;
		u64 nKeyOnSeq;
		u64 nRelSeq;
		u8 bReleased;
		u8 nSrc;
	};
	struct TStuckVoice
	{
		u64 nCycle;		// H8 cycle of the scan that fired
		u8 nVoice;
		u8 nEnvelope;		// snapshot envelope byte (audible level)
		u64 nReleaseCycle;	// H8 cycle of the release write (0 = orphaned)
		u8 nReason;		// TStuckReason
	};

	// W ring: two 1 MiB halves, double-buffered. The producer
	// pushes into m_nActiveHalf (entry ring, overwriting the oldest
	// entry when full); Drain swaps the active half under
	// m_RingLock and writes the frozen half's unread entries.
	// m_RingLock is held only for one push / one swap (microseconds),
	// never across SD I/O.
	static constexpr size_t WEntriesPerHalf = (1024 * 1024) / sizeof(TTraceW);
	static constexpr size_t RLogCapacity = 4096;	// 0x3f entries kept whole
	static constexpr size_t StuckCapacity = 16;	// stuck-voice reports
	static constexpr size_t MidiRingBytes = 32 * 1024;
	static constexpr u64 DumpCooldownUs = 2000000ULL;	// 2 s between dumps
	static constexpr u64 AutoStopTimeoutUs = 10000000ULL;	// 10 s silence

	// Chunk histogram buckets (frames): edges {64,128,192,256,384,
	// 512,768,1024,2048} -> 10 buckets; the last-256 ring holds the
	// raw values for the distribution shape.
	static constexpr size_t ChunkBuckets = 10;
	static constexpr size_t ChunkLastN = 256;
	// SCI depth histogram buckets: edges {0,8,32,128,512,2048} ->
	// 7 buckets (0, 1-8, 9-32, 33-128, 129-512, 513-2048, 2049+).
	static constexpr size_t SciBuckets = 7;

	bool WriteDump(u8 nReasons, bool bFinal);	// Drain only
	bool WriteLine(const char* pLine);	// Drain only, f_write + check
	bool WriteText(const char* pText, size_t nBytes);	// Drain only
	void CloseFile();	// Drain only
	// Open (append) mu50-trace.log if not already open, seeking to
	// the end; shared by WriteDump and the RAM-dump writer, so both
	// append to the same file position. Drain only.
	bool OpenTraceFile();	// Drain only
	// Write every Ready RAM-dump slot to SD:/mu50-ramdump_N.bin
	// (N = the dump's per-boot index) plus its summary line into
	// mu50-trace.log, then free the slot. Drain only, core 1.
	// Returns false on an SD error (sets m_bFileBroken; the slot
	// is dropped, not retried). Not rate-limited: the slots hold
	// the snapshots until this runs, and dumps are infrequent.
	bool WriteRamDumps();	// Drain only

	// H8 work-RAM dump slot (H8TRACE §7): a 64 KiB snapshot of the
	// firmware work RAM (H8 0x200000-0x20FFFF, image offset 0) plus
	// the voice-28 record bytes and the 32-voice active-flag mask,
	// read from the image at submit time. State: 0 free, 1 filling
	// (audio thread owns it), 2 ready (Drain owns it). Transitions
	// under m_RamDumpLock; the 64 KiB copy runs with the slot in
	// state 1 and no lock held. Drain writes Ready slots in
	// capture (nIndex) order.
	struct TRamDumpSlot
	{
		u8* pData;
		u64 nCycle;	// H8 cycle at capture
		u64 nIndex;	// dump number (0-based, per boot)
		u8 nReason;	// TRamDumpReason bitmask
		u8 nV28Chan;	// voice 28 +0x78 at capture
		u8 nV28Pitch;	// voice 28 +0x79 at capture
		u8 nV28Flag;	// voice 28 +0x7f at capture
		u32 nFlagMask;	// bit v set when voice v's +0x7f is 1
		u8 nState;
	};
	static constexpr size_t RamDumpSlots = 8;
	static constexpr size_t RamDumpBytes = 65536;	// full work RAM
	static constexpr u64 RamDumpCap = 128;	// max dumps per boot
	// Voice-table layout in the work-RAM image (H8TRACE §1): table
	// base H8 0x207e00 = image offset 0x7e00, stride 152, 32 voices;
	// (channel, pitch) at +0x78/+0x79, active flag at +0x7f.
	// Voice 28's record is at image offset 0x8ea0.
	static constexpr size_t RamDumpTableBase = 0x7e00;
	static constexpr size_t RamDumpVoiceStride = 0x98;
	static constexpr size_t RamDumpVoiceCount = 32;
	static constexpr size_t RamDumpChanOff = 0x78;
	static constexpr size_t RamDumpPitchOff = 0x79;
	static constexpr size_t RamDumpFlagOff = 0x7f;

	// Write one Ready slot (.bin + summary line). Drain only.
	// Returns false on an SD error (the caller frees the slot
	// and sets m_bFileBroken).
	bool WriteRamDumpSlot(TRamDumpSlot& Slot);	// Drain only

	// Note-on/note-off pair-log entry (see LogPair): one struct
	// per P line, appended by the audio thread, formatted by
	// Drain. 24 bytes; the ring holds a whole E1M1 (~7,000 lines)
	// with room for denser songs.
	struct TPairEntry
	{
		u64 nCycle;	// H8 cycle of the event (ON: key-on trigger)
		u64 nReleaseCycle;	// OFF: cycle of the release write (0 = none)
		u8 nKind;	// TPairKind
		u8 nChan;	// MIDI channel index (0-based)
		u8 nPitch;	// MIDI pitch
		u8 nVel;	// ON: velocity; OFF/SILENT: 0
		s8 nVoice;	// ON: allocated voice; OFF: lookup voice (-1 = none)
		u8 bReleaseIssued;	// OFF only: a release write followed
	};
	static constexpr size_t PairCapacity = 32768;	// pair entries kept whole
	// Write every undumped pair entry as P lines into
	// mu50-trace.log. Drain only, core 1. Not rate-limited: it
	// runs on every Drain call, so the ring is continuously
	// drained and a long song cannot fill it. Returns true when
	// at least one line was written. On an SD error it sets
	// m_bFileBroken and returns false.
	bool WritePairs();	// Drain only

	bool m_bEnabled;
	bool m_bRamDumpEnabled;
	bool m_bPairsEnabled;
	TRamDumpSlot m_RamDumpSlots[RamDumpSlots];
	CSpinLock m_RamDumpLock;	// slot claim / state only, never I/O
	u64 m_nRamDumpNext;	// next dump index (audio assigns, monotonic)
	u64 m_nRamDumpSubmitted;	// audio: dumps submitted
	u64 m_nRamDumpDropped;	// audio: dumps dropped (no slot / cap)
	u64 m_nRamDumpWritten;	// Drain only: .bin files written
	FIL m_File;
	CSpinLock m_Lock;	// FatFs guard: only Drain() touches m_File
	// __atomic access everywhere (plain fields + builtins, the
	// mu50synth.h pattern -- no <atomic>, Circle-compatible).
	u64 m_nLastActivityUs;	// Core-0-written (ticks, us)
	u64 m_nLastDumpUs;	// Drain only: last dump time (ticks, us)
	u64 m_nDumpCount;	// Drain only: sections written
	bool m_bFileOpen;	// Drain only: m_File is open
	bool m_bFileBroken;	// Drain only: SD error; skip dumps this session
	bool m_bStopRequested;	// set by RequestStop, Drain only after
	bool m_bSessionActive;	// any W / MIDI byte / counter this session
	u8 m_nPendingReasons;	// OR-accumulated dump triggers
	// Counters (atomic).
	u64 m_nUartOverruns;
	u64 m_nUartFraming;
	u64 m_nUartBreak;
	u64 m_nUartParity;
	u64 m_nSciOverruns;
	u64 m_nSciDepthMax;
	u64 m_nMidiBytes;	// total bytes into the MIDI ring
	u64 m_nMidiBytesSerial;
	u64 m_nMidiBytesUsb;
	u64 m_nMidiBytesRingBuf;
	u64 m_nWEntries;
	u64 m_nREntries;	// 0x3f reads logged
	u64 m_nRDropped;	// 0x3f reads past the cap
	u64 m_nStuckReports;
	u64 m_nStuckDropped;
	u64 m_nChunkTotal;
	u64 m_nChunkMin;
	u64 m_nChunkMax;
	u64 m_nChunkBuckets[ChunkBuckets];
	u64 m_nSciBuckets[SciBuckets];
	// W ring (heap, two halves).
	CSpinLock m_RingLock;	// one push / one swap only, never I/O
	TTraceW* m_pWRing[2];
	u64 m_nWIn[2];		// producer entry index (monotonic, per half)
	u64 m_nWOut[2];		// consumer entry index (monotonic, per half)
	unsigned m_nActiveHalf;	// producer's half (under m_RingLock)
	// 0x3f log (heap, linear append to RLogCapacity, then stop).
	TTraceR* m_pRLog;
	u64 m_nRIn;		// producer append index (monotonic)
	u64 m_nRDumped;		// Drain only: entries already written
	// Stuck-voice reports (heap, linear append to StuckCapacity).
	TStuckVoice* m_pStuckLog;
	u64 m_nStuckIn;		// producer append index (monotonic)
	u64 m_nStuckDumped;	// Drain only: reports already written
	// Note-on/note-off pair log (heap, linear append to
	// PairCapacity, then stop + count). Single producer (audio
	// thread): payload first, then the RELEASE store of the
	// index, like the 0x3f log.
	TPairEntry* m_pPairLog;
	u64 m_nPairIn;		// producer append index (monotonic)
	u64 m_nPairDumped;	// Drain only: entries already written
	u64 m_nPairDropped;	// producer: entries past the cap
	u64 m_nPairLastSyncUs;	// Drain only: last f_sync of pair lines
	// Received-MIDI-bytes ring (heap, circular byte ring).
	u8* m_pMidiRing;
	u64 m_nMidiIn;		// producer byte index (monotonic)
	u64 m_nMidiDumped;	// Drain only: bytes already written
	// Last-256 chunk values (member array: 512 B, no image impact).
	u16 m_nChunkLast[ChunkLastN];
	u64 m_nChunkLastIn;	// producer index (monotonic)
};

#endif


//
// outputcapture.h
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
// MU50 output capture: records what the Pi actually plays (post-limiter
// PCM) to a WAV file on the SD card, for comparison against host renders.
//
// A separate feature from the diagnostic log (CDiagLog): own ring, own
// file, own lock, own drain. Nothing here touches diag logging, and
// nothing in the diag log touches this. It exists to answer, with a
// sample-exact Pi-side recording, whether a voice the host renders
// cleanly drones past its note-off on the Pi (the E1M1 hung-notes
// investigation).
//
// Threading (the diag log's proven shape, not its code path):
//   * Producer: the audio thread (Core 2, CMT32Pi::AudioTask) only
//     memcpys post-limiter frames into a heap RAM ring -- NEVER any
//     SD I/O, never a lock held across I/O. A full ring DROPS frames
//     (counted) instead of blocking the audio path.
//   * Consumer: Core 1 (CMT32Pi::UITask, alongside CDiagLog::Drain)
//     pops frames and writes them to the SD file, f_sync per batch,
//     under a FatFs guard lock. Only Drain() touches the file:
//     f_open, f_write, f_lseek (header patch) and f_close all happen
//     there, so no other core's f_write/f_sync can share FatFs's
//     volume window with it.
//   * Control: the MIDI thread (Core 0) reports note activity; the
//     file open/close decisions are made by Drain() from atomic
//     state, never by the MIDI thread (which must not do SD I/O).
//
// Start/stop (automatic only, no menu UI): the synth cannot know song
// boundaries authoritatively -- it sees a MIDI message stream, and
// the player owns start/stop/loop. So the capture infers them:
//   * START on the first channel note-on after an idle period, while
//     MU50 is the active synth. The file is (re)created at start:
//     SD:/mu50-capture.wav, overwritten each time.
//   * STOP (close + patch the WAV header) after 5 s with no MIDI
//     activity AND the H8 quiescent (no pending W events, blocks or
//     un-consumed frames). A loop restart inside the 5 s window --
//     the player's panic followed by new note-ons -- continues the
//     same file. The H8-quiescent condition keeps a long release
//     tail from being truncated at the 5 s mark.
//   * MIDI activity for the stop timer is channel and system-common
//     messages (status < 0xF8) actually routed to the MU50 synth,
//     plus forwarded SysEx. Real-time messages (0xF8-0xFF: clock,
//     Active Sense) are keep-alives, not musical activity, and do
//     not reset the timer -- a source sending Active Sense must not
//     keep a finished song's file open forever.
//   * Switching away from MU50 requests a stop at once (the tap is
//     also gated on MU50 being current, so no other synth's audio
//     can enter the file).
//
// Format: 16-bit stereo PCM WAV at the configured sample rate
// (48 kHz in the production config), post-limiter, with the same
// stereo orientation the DAC plays (the AudioReversedStereo swap,
// when configured, is applied to the capture too).
//
// RAM: the ring holds ~5 s of stereo s16 (~1 MiB, heap-allocated at
// Initialize -- NOT a static array, so it does not count against the
// kernel image size guard). The Pi Zero 2 W heap is ~470 MB; the
// ring is a small fraction of it. The diag log's heap_free_low_kb
// number is NOT a budget: it is only the never-bumped tail of
// Circle's bump allocator, not total free RAM.
//
// Gated by [output_capture] enabled in mt32-pi.cfg; DEFAULT OFF.
// When disabled, Initialize() allocates nothing and every method is
// a no-op, so a normal kernel neither writes WAVs nor pays the tap.
//

#ifndef _outputcapture_h
#define _outputcapture_h

#include <circle/spinlock.h>
#include <circle/types.h>
#include <fatfs/ff.h>

class COutputCapture
{
public:
	static COutputCapture& Get();

	// Call once after the config has been loaded and the SD card is
	// mounted (next to CDiagLog::Initialize). Reads the
	// [output_capture] flag and the sample rate, allocates the ring.
	// Opens no file; the file is created on the first note-on.
	void Initialize();

	bool IsEnabled() const { return m_bEnabled; }
	bool IsRecording() const;

	// MIDI thread (Core 0, CMT32Pi::OnShortMessage / OnSysExMessage):
	// report one message routed to the MU50 synth. bNoteOn is true
	// for a channel note-on with velocity > 0. A note-on while idle
	// requests a capture start; any message refreshes the activity
	// timestamp that the 5 s stop timer reads. No SD I/O here.
	void NoteActivity(bool bNoteOn);

	// Audio thread (Core 2, CMT32Pi::AudioTask, right after the
	// shared limiter): push nFrames interleaved stereo float frames
	// (post-limiter, exactly what the DAC conversion sees). Converts
	// to s16 in place into the ring; bReversedStereo applies the
	// same channel swap the DAC path uses. No-op unless recording.
	// Returns the frames accepted (0 when not recording); frames
	// that do not fit are dropped (counted), never blocking.
	size_t PushFrames(const float* pFrames, size_t nFrames, bool bReversedStereo);

	// Core 1 (CMT32Pi::UITask, next to CDiagLog::Drain): open the
	// file on a pending start request, write drained frames, and
	// finalize (patch the WAV header, close) on a stop request or
	// on the idle timeout. bQuiescent is the MU50 H8 quiescence
	// (CMU50Synth::SplitQueuesQuiescent); the idle stop requires
	// both 5 s without MIDI activity and a quiescent H8. No-op when
	// disabled.
	//
	// Returns what the UI layer should announce (if anything):
	// Started when the file opens, Saved (with the capture length
	// in whole seconds) only after the file is actually closed and
	// the header patched, Failed when the capture aborts on an SD
	// error. The caller (CMT32Pi::UITask) turns these into LCDLog
	// notices; this class never touches the LCD itself.
	enum class TDrainEvent : u8
	{
		None,
		Started,
		Saved,
		Failed
	};
	struct TDrainOutcome
	{
		TDrainEvent Event;
		u32 nSeconds;	// capture length, valid for Saved only
	};
	TDrainOutcome Drain(bool bQuiescent);

	// Request a stop (e.g. synth switch away from MU50). The file
	// is finalized by the next Drain(); no SD I/O here.
	void RequestStop();

	// Counters (diag-log reporting; __atomic access).
	u64 GetDroppedFrames() const;	// frames dropped: ring full
	u64 GetRecordedFrames() const;	// frames written to the file

private:
	COutputCapture();

	// WAV header (44 bytes, RIFF): built once per capture with the
	// configured sample rate and a zero data size; the sizes are
	// patched on finalize.
	static constexpr size_t WavHeaderSize = 44;
	void BuildWavHeader(u8* pHeader, u32 nDataBytes);
	bool OpenFile();	// Drain only: create + placeholder header
	bool FinalizeFile();	// Drain only: patch sizes, sync, close

	// Ring (byte-granular SPSC, heap storage): the producer writes
	// frame bytes then RELEASE-stores the in-index; the consumer
	// ACQUIRE-loads the in-index before reading. Same discipline
	// as mu50spsc.h, byte-addressed so PushFrames needs no stash
	// for partial chunks. Full = no free bytes; a push that does
	// not fit whole is dropped, never partially written.
	bool RingPush(const u8* pData, size_t nBytes);
	size_t RingPop(u8* pOut, size_t nMaxBytes);

	static constexpr u64 IdleTimeoutUs = 5000000ULL;	// 5 s
	static constexpr size_t FramesPerChunk = 256;		// stash-free unit
	static constexpr size_t RingChunks = 1024;		// ~5.46 s @ 48 kHz
	static constexpr size_t RingBytes = RingChunks * FramesPerChunk * 4;
	static constexpr size_t DrainMaxBytesPerCall = 256 * 1024;

	// Capture states (atomic u32, __atomic access everywhere):
	// Idle -> StartRequested (note-on) -> Recording -> StopRequested
	// (idle timeout / RequestStop) -> Finalizing (Drain owns the
	// close; claimed by CAS so a loop-restart note-on landing in
	// the window cannot re-arm under a closing file) -> Idle
	// (after finalize). NoteActivity re-arms StopRequested ->
	// Recording by CAS (loop restart continues the same file); a
	// note-on landing during Finalizing is missed (the next
	// note-on starts a new capture) -- that window is the ~50 ms
	// of the header patch + close, and a loop restart normally
	// arrives within ~1 s of the panic, long before the 5 s idle
	// timeout, so it cannot hit it in practice.
	enum TState : u32
	{
		StateIdle = 0,
		StateStartRequested,
		StateRecording,
		StateStopRequested,
		StateFinalizing
	};

	bool m_bEnabled;
	unsigned m_nSampleRate;
	FIL m_File;
	CSpinLock m_Lock;	// FatFs guard: only Drain() touches m_File
	// __atomic access everywhere (plain fields + builtins, the
	// mu50synth.h pattern -- no <atomic>, Circle-compatible).
	u32 m_nState;
	u64 m_nLastActivityUs;	// MIDI-thread-written (ticks, us)
	u64 m_nDroppedFrames;
	u64 m_nRecordedFrames;	// frames accepted into the file
	u64 m_nFileDataBytes;	// Drain only: payload bytes written
	bool m_bFileOpen;	// Drain only: m_File is open
	u8* m_pRing;		// heap storage, RingBytes (null if disabled)
	u64 m_nRingIn;		// producer byte index (monotonic)
	u64 m_nRingOut;	// consumer byte index (monotonic)
};

#endif

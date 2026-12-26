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
//   * Pre-roll: the audio thread also keeps the most recent ~0.34 s
//     of audio in a small circular buffer (written on every
//     PushFrames call, even while idle). It is audio-thread-only:
//     Drain never touches it; the audio thread flushes it into the
//     main ring on the first PushFrames call of a capture, so the
//     note attack that arrived while the file was opening is not
//     lost. The flush starts at the mark NoteActivity recorded at
//     the note-on, so a previous capture's tail cannot leak into
//     the new file -- only the audio from the note-on onward is
//     flushed.
//
// Start/stop (automatic only, no menu UI): the synth cannot know song
// boundaries authoritatively -- it sees a MIDI message stream, and
// the player owns start/stop/loop. So the capture infers them:
//   * START on the first channel note-on after an idle period, while
//     MU50 is the active synth. Each recording gets its own numbered
//     file -- SD:/mu50-capture_0.wav, _1.wav, ... -- created with
//     FA_CREATE_NEW, so a new recording never overwrites an earlier
//     one, including across reboots (an existing number is skipped).
//   * STOP (close + patch the WAV header) when the song is over:
//     5 s without MIDI activity AND the captured audio silent for
//     0.5 s AND the H8 quiescent (no pending W events, blocks or
//     un-consumed frames). A held (or hung) note keeps the audio
//     loud, so it keeps the recording going past 5 s instead of
//     being cut off; a hard cap of 60 s after the last MIDI message
//     stops it anyway, so a genuinely stuck note cannot record
//     forever. A loop restart inside the window -- the player's
//     panic followed by new note-ons -- continues the same file.
//   * The header (RIFF/data sizes) is re-patched once a second
//     while recording, so pulling the power leaves a valid playable
//     file up to the last second instead of a zero-length header.
//   * MIDI activity for the stop timer is channel and system-common
//     messages (status < 0xF8) actually routed to the MU50 synth,
//     plus forwarded SysEx. Real-time messages (0xF8-0xFF: clock,
//     Active Sense) are keep-alives, not musical activity, and do
//     not reset the timer -- a source sending Active Sense must not
//     keep a finished song's file open forever.
//   * Switching away from MU50 requests a stop at once (the tap is
//     also gated on MU50 being current, so no other synth's audio
//     can enter the file).
//   * All time comparisons use a wrap-safe signed 32-bit difference
//     (ElapsedUs): CTimer::GetClockTicks is a 32-bit microsecond
//     counter on the Pi and wraps every 71.6 min; a naive unsigned
//     subtraction after the wrap would spuriously stop a recording.
//   * Any SD error (open/write/sync/header patch) closes the file,
//     discards the buffered audio, and disables capture until
//     reboot -- no auto-retry, no new recording -- so a failed
//     card cannot leave a half-open file or leak old audio into
//     the next recording.
//
// Format: 16-bit stereo PCM WAV at the configured sample rate
// (48 kHz in the production config), post-limiter, with the same
// stereo orientation the DAC plays (the AudioReversedStereo swap,
// when configured, is applied to the capture too).
//
// RAM: the ring holds ~5 s of stereo s16 (~1 MiB, heap-allocated at
// Initialize -- NOT a static array, so it does not count against the
// kernel image size guard). The pre-roll holds ~0.34 s (64 KiB).
// The Pi Zero 2 W heap is ~470 MB; the rings are a small fraction
// of it. The diag log's heap_free_low_kb number is NOT a budget:
// it is only the never-bumped tail of Circle's bump allocator, not
// total free RAM.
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
	// [output_capture] flag and the sample rate, allocates the ring
	// and the pre-roll buffer. Opens no file; the file is created
	// on the first note-on.
	void Initialize();

	bool IsEnabled() const;	// configured on AND not failed (see FailCapture)
	bool IsRecording() const;
	bool IsFailed() const;	// an SD error disabled capture until reboot

	// The current capture's SD path (e.g. "SD:/mu50-capture_3.wav"),
	// empty when idle. Drain only writes it; the test and the UI
	// read it after Drain returns.
	const char* GetFileName() const { return m_szFileName; }

	// MIDI thread (Core 0, CMT32Pi::OnShortMessage / OnSysExMessage):
	// report one message routed to the MU50 synth. bNoteOn is true
	// for a channel note-on with velocity > 0. A note-on while idle
	// requests a capture start; any message refreshes the activity
	// timestamp that the stop timer reads. No SD I/O here.
	void NoteActivity(bool bNoteOn);

	// Audio thread (Core 2, CMT32Pi::AudioTask, right after the
	// shared limiter): push nFrames interleaved stereo float frames
	// (post-limiter, exactly what the DAC conversion sees). Converts
	// to s16 in place into the ring; bReversedStereo applies the
	// same channel swap the DAC path uses. Every call also feeds
	// the pre-roll buffer (even while idle), so the note attack
	// that arrives while the file opens is buffered and flushed
	// into the file at the start of the capture; the pre-roll
	// write never drops. While recording, the frames also go to
	// the main ring; a main-ring block that does not fit is
	// dropped (counted), never blocking. Returns the frames
	// accepted (nFrames, except 0 when disabled/failed, or fewer
	// when the main ring fills while recording).
	size_t PushFrames(const float* pFrames, size_t nFrames, bool bReversedStereo);

	// Core 1 (CMT32Pi::UITask, next to CDiagLog::Drain): open the
	// file on a pending start request, write drained frames, and
	// finalize (patch the WAV header, close) on a stop request or
	// on the idle/silence timeout or the 60 s cap. bQuiescent is the
	// MU50 H8 quiescence (CMU50Synth::SplitQueuesQuiescent); the
	// idle stop requires 5 s without MIDI activity AND 0.5 s of
	// silent audio AND a quiescent H8. No-op when disabled.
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

	// Host-test only: reset the capture to its post-Initialize
	// state, simulating a reboot (which re-runs Initialize).
	// Clears the failed flag, returns to Idle, discards ring and
	// pre-roll audio. Only call single-threaded with no capture
	// in progress (the host test); never called on the Pi.
	void ResetForTest();

private:
	COutputCapture();

	// Wrap-safe elapsed time in microseconds. CTimer::GetClockTicks
	// is a 32-bit microsecond counter on the Pi (Circle, CLOCKHZ
	// 1000000) and wraps every 2^32 us = 71.6 min. Casting both
	// ends to u32 and taking the signed 32-bit difference is
	// correct for elapsed times < 2^31 us (~35.8 min), which
	// covers every timeout here (max 60 s). A naive u64
	// subtraction after the wrap yields a huge value and would
	// spuriously stop a recording.
	static int32_t ElapsedUs(u64 nNowUs, u64 nLastUs)
	{
		return static_cast<int32_t>(static_cast<u32>(nNowUs) -
		                            static_cast<u32>(nLastUs));
	}

	// WAV header (44 bytes, RIFF): built once per capture with the
	// configured sample rate and a zero data size; the sizes are
	// patched by PatchHeaderSizes.
	static constexpr size_t WavHeaderSize = 44;
	void BuildWavHeader(u8* pHeader, u32 nDataBytes);
	bool OpenFile();	// Drain only: create (numbered) + placeholder header
	bool PatchHeaderSizes();	// Drain only, m_Lock held: patch RIFF/data sizes
	bool UpdateHeader();	// Drain only: periodic patch + sync + seek to end
	bool FinalizeFile();	// Drain only, m_Lock held: patch sizes, sync, close

	// Drain only, on any SD error: best-effort header patch (so the
	// partial file stays playable), close the file if open, discard
	// the buffered audio, disable capture until reboot (m_nFailed),
	// log once, return to Idle. Must be called with m_Lock free
	// (it acquires the lock for the close).
	void FailCapture(const char* pWhy);

	// Ring (byte-granular SPSC, heap storage): the producer writes
	// frame bytes then RELEASE-stores the in-index; the consumer
	// ACQUIRE-loads the in-index before reading. Same discipline
	// as mu50spsc.h, byte-addressed so PushFrames needs no stash
	// for partial chunks. Full = no free bytes; a push that does
	// not fit whole is dropped, never partially written.
	bool RingPush(const u8* pData, size_t nBytes);
	size_t RingPop(u8* pOut, size_t nMaxBytes);

	// Pre-roll (audio thread only): circular overwrite buffer of
	// the most recent audio. The audio thread writes every
	// PushFrames call into it (even while idle) and, on the first
	// PushFrames call of a capture, flushes its contents into the
	// main ring ahead of the live frames. Drain never touches it,
	// so the flush is race-free.
	void PreRollPush(const u8* pData, size_t nBytes);
	void FlushPreRoll();	// audio thread only: pre-roll -> main ring

	// Peak |s16| of a byte buffer of stereo s16 frames (0 when empty).
	static u32 PeakAbsS16(const u8* pData, size_t nBytes);

	static constexpr u32 IdleTimeoutUs = 5000000;	// 5 s without MIDI
	static constexpr u32 MaxRecordUs = 60000000;	// 60 s hard cap
	static constexpr u32 SilenceWindowUs = 500000;	// 0.5 s of silence
	static constexpr u32 HeaderUpdateIntervalUs = 1000000;	// 1 s
	// "Silent" is a peak below this many s16 LSBs (-60 dBFS).
	// A sounding note is orders of magnitude louder; the release
	// tail has decayed past audibility by the time it drops here.
	static constexpr u32 SilenceThreshold = 32;
	static constexpr size_t FramesPerChunk = 256;		// stash-free unit
	static constexpr size_t RingChunks = 1024;		// ~5.46 s @ 48 kHz
	static constexpr size_t RingBytes = RingChunks * FramesPerChunk * 4;
	static constexpr size_t DrainMaxBytesPerCall = 256 * 1024;
	// Pre-roll: 16384 frames = ~0.34 s @ 48 kHz, 64 KiB. Covers the
	// file-open latency (Drain + f_open, tens of ms on a slow card)
	// with ample margin.
	static constexpr size_t PreRollFrames = 16384;
	static constexpr size_t PreRollBytes = PreRollFrames * 4;
	// File numbering: mu50-capture_0.wav ... _9999.wav; the scan
	// stops here and the capture fails rather than looping forever.
	static constexpr u32 MaxFileNumber = 10000;

	// Capture states (atomic u32, __atomic access everywhere):
	// Idle -> StartRequested (note-on) -> Recording -> StopRequested
	// (idle/silence timeout, 60 s cap, or RequestStop) -> Finalizing
	// (Drain owns the close; claimed by CAS so a loop-restart
	// note-on landing in the window cannot re-arm under a closing
	// file) -> Idle (after finalize). NoteActivity re-arms
	// StopRequested -> Recording by CAS (loop restart continues
	// the same file); a note-on landing during Finalizing is missed
	// (the next note-on starts a new capture) -- that window is the
	// ~50 ms of the header patch + close, and a loop restart
	// normally arrives within ~1 s of the panic, long before the
	// 5 s idle timeout, so it cannot hit it in practice.
	// On any SD error the state goes to Idle via FailCapture and
	// m_nFailed is set, so no new capture starts until reboot.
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
	u32 m_nFailed;		// 1 after an SD error: capture off until reboot
	u64 m_nLastActivityUs;	// MIDI-thread-written (ticks, us)
	u64 m_nLastNonSilentUs;	// Drain only: last loud batch (ticks, us)
	u64 m_nLastHeaderUpdateUs;	// Drain only: last header patch (ticks, us)
	u64 m_nDroppedFrames;
	u64 m_nRecordedFrames;	// frames accepted into the file
	u64 m_nFileDataBytes;	// Drain only: payload bytes written
	bool m_bFileOpen;	// Drain only: m_File is open
	char m_szFileName[32];	// Drain only: current capture's SD path
	u8* m_pRing;		// heap storage, RingBytes (null if disabled)
	u64 m_nRingIn;		// producer byte index (monotonic)
	u64 m_nRingOut;	// consumer byte index (monotonic)
	u8* m_pPreRoll;	// heap storage, PreRollBytes (null if disabled)
	u64 m_nPreRollIn;	// audio-thread producer frame index (monotonic)
	u64 m_nPreRollMark;	// __atomic: pre-roll index at the note-on
	bool m_bPreRollFlushed;	// audio-thread-only: flushed this capture
};

#endif

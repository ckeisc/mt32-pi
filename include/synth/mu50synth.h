//
// mu50synth.h
//
// mt32-pi - A baremetal MIDI synthesizer for Raspberry Pi
// Copyright (C) 2020-2023 Dale Whinham <daleyo@gmail.com>
//
// This file is part of mt32-pi.
//
// mt32-pi is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free Software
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

#ifndef _mu50synth_h
#define _mu50synth_h

#include <circle/types.h>

#include <functional>
#include <memory>
#include <vector>

#include "synth/synthbase.h"
#include "utility.h"
#include "ringbuffer.h"
#include "synth/mu50spsc.h"

// The libmu50 class is only forward-declared here, rather than including
// the libmu50 header: libmu50 requires C++17, while the mt32-pi kernel is
// built as C++14. Only mu50synth.cpp includes the real header, and it is
// compiled as C++17 (see Kernel.mk). This mirrors the EmuSC port's pattern.
namespace libmu50
{
	class Synth;
	class EnvelopeShadow;
}

// Same pattern for the H8 CPU port: only mu50synth.cpp includes the
// real header (also C++17, see Kernel.mk).
namespace mu50h8
{
	class Mu50H8;
}

// MU50 resampler: 44.1 kHz native -> 48 kHz output. Chosen once at
// InitMU50Synth from [mu50] resampler in mt32-pi.cfg (case-insensitive;
// anything unrecognized falls back to cubic). Cannot be changed
// without a reboot.
//
//   cubic   (default) Catmull-Rom cubic interpolation, 4 taps. Cheap
//           (~16x cheaper than kaiser) and always safe on the audio
//           thread. Softens the top end: 16-20 kHz energy share falls
//           from 0.0006 to 0.0004, 12-16 kHz from 0.0033 to 0.0026
//           (measured on the Musithm). Use when CPU headroom matters
//           or when the difference is inaudible.
//   kaiser  64-tap polyphase windowed-sinc FIR, Kaiser beta=10,
//           256 phases, flat to 20 kHz (0.00 dB at 1-19 kHz, 0.9997
//           at 20 kHz). Preserves the high end exactly. Costs ~16x
//           cubic (64 taps vs 4, stereo): ~6.1M MACs/s at 48 kHz.
//           Currently scalar, NOT NEON-vectorized: the interleaved
//           L/R scratch forces stride-2 loads, so GCC emits scalar
//           fmul/scvtf (verified in the built object). Keep an eye on
//           max_us; if it exceeds the 5.33 ms audio budget, fall
//           back to cubic.
//
// Native-render lookahead margin: 33 frames for kaiser, 3 for cubic.
// Mirrors the Nuked's TNukedResampler.
enum class TMU50Resampler
{
	Kaiser,
	Cubic
};

class CMU50Synth : public CSynthBase
{
public:
	CMU50Synth(unsigned nSampleRate, float nGain, TMU50Resampler Resampler);
	virtual ~CMU50Synth() override;

	// CSynthBase
	virtual bool Initialize() override;
	virtual void HandleMIDIShortMessage(u32 nMessage) override;
	virtual void HandleMIDISysExMessage(const u8* pData, size_t nSize) override;
	virtual bool IsActive() override;
	virtual void AllSoundOff() override;
	virtual void SetMasterVolume(u8 nVolume) override;
	void ResetVolumeRamp() override;
	virtual size_t Render(s16* pOutBuffer, size_t nFrames) override;
	virtual size_t Render(float* pOutBuffer, size_t nFrames) override;
	virtual void ReportStatus() const override;
	virtual void UpdateLCD(CLCD& LCD, unsigned int nTicks) override;

	// H8 hook targets, called from the file-local hook functions in
	// mu50synth.cpp. Public only because the file-local hooks cannot
	// call private methods. Writes push cycle-stamped events into
	// the W-event FIFO (waiting on full, never dropping) and update
	// the audio-side shadow; reads use pending-scan newest-wins
	// with the shadow as fallback, and never touch live SWP state
	// (SWP-thread-owned).
	void OnH8SwpWrite(u64 nCycle, u16 nAddr, u8 nData);
	u8 OnH8SwpRead(u16 nAddr);
	// SCI1 RDR read by the firmware (see OnH8Sci1RdrRead).
	void OnH8Sci1RdrRead();

	// Split-mode API (host harness + M4 PCMTask dispatch). The
	// worker thread calls PCMTaskIteration() unconditionally in a
	// loop; gating is inside -- never gate the call on the active
	// flag, or the park ack deadlocks (Nuked wedge rule).
	// Route A hybrid (test): select the MAME 0.277 filter behaviours
	// (sweep + cutoff cap) in the SWP00 core. Call before the SWP
	// thread starts; afterwards the flag is read-only.
	void SetFilter0277(bool b0277);
	bool PCMTaskIteration();
	bool ParkSwp(); // request park, wait for ack; false on timeout
	void UnparkSwp();
	// Test-only atomic snapshots (safe from any thread).
	u64 GetWqFullWaits();
	u64 GetRingDrops();
	u64 GetBlockWaits();
	u64 GetStageDrops();
	// Pair-log pending overflows (audio thread only; the host
	// test reads it after Render). 0 in a clean run.
	u64 GetPairPendingDropped();
	// Note-on/note-off pair-log windows ([mu50_pairs]): the
	// release/key-on window (50 ms @ 10 MHz, covering the worst
	// SCI backlog) and the silence-watch give-up (10 s @ 10 MHz).
	// Public so the host test can check timing against them.
	static constexpr u64 PairWindowCycles = 500000ULL;	// 50 ms @ 10 MHz
	static constexpr u64 PairSilentGiveUpCycles = 100000000ULL;	// 10 s @ 10 MHz
	u64 GetRenderedEnqueued();
	u64 GetConsumed();
	u64 GetUnderrunFrames(); // cumulative silence-inserted pulls
	// M4 switch park/reactivate (mirror Nuked's SplitActivate /
	// SplitDeactivate, called from CMT32Pi::SwitchSynth).
	// Deactivate parks the SWP worker and waits for audio-idle;
	// on timeout it unparks and proceeds (worker stays live but
	// idle-draining -- safe, since the switch already moved
	// m_pCurrentSynth).
	void SplitActivate();
	void SplitDeactivate();
	bool SplitQueuesQuiescent();
	void SetWEventFifoCapForTest(size_t nCap);

private:
	struct TROMPaths
	{
		CString WaveROMPaths[2];
		size_t nWaveROMCount = 0;
		CString FirmwarePaths[8];
		size_t nFirmwareCount = 0;
		bool bValid           = false;
	};

	bool ScanROMs(TROMPaths& OutPaths);
	bool ReadFile(const char* pPath, u8* pBuffer, size_t nSize);

	// Renders libmu50 native-rate (44.1 kHz) frames into pOutBuffer,
	// resampling to the engine's output rate. Lag-2 pipeline (see
	// the .cpp): the SWP thread renders block N while the audio
	// thread advances block N+1. m_Lock is NOT held (audio thread
	// owns H8 + resampler; SWP thread owns registers).
	void RenderResampled(float* pOutBuffer, size_t nFrames);

	// Resample one pulled native block: activity + peak scans, cubic
	// interpolation, prev/leftover carry update. Shared by the
	// split render loop. m_NativeScratch must hold
	// nNativeRender frames on entry. Returns the new fractional
	// carry. Audio-thread only.
	double ResamplePulledBlock(float* pOutBuffer, size_t nOutDone, size_t nBlockOut, double dBlockStart, size_t nNativeRender);
	// Volume scale for the next output frame (m_nGain * applied
	// volume), advancing the ramp by one frame. Called exactly once
	// per output frame, in order, from ResamplePulledBlock.
	float NextVolumeScale();

	// Wait for the oldest pending block's frames, pull them into
	// m_NativeScratch, and resample them. Audio-thread only.
	void ResamplePendingFront(float* pOutBuffer);

	// Clear the resampler history (item D): the FIR history, cubic
	// prev/leftover frames, carry and primed flag carry stale samples
	// from the previous MU50 session across a switch, so the new
	// session would play them under its fade-in. Called from
	// SplitActivate (switch-to-MU50). Mirrors the constructor's
	// zero-init of these fields.
	void ResetResamplerState();

	// Advance the H8 by the emulated cycles for nNativeFrames of
	// audio (10 MHz / 44.1 kHz). No m_Lock; drains the MIDI staging
	// queue first, then steps and publishes the block.
	void AdvanceH8(size_t nNativeFrames);

	// Apply pending W-event FIFO records up to a producer in-index
	// snapshot (block publish bound). SWP-thread only.
	void DrainWEventsUpTo(size_t nSnap);

	// Stale-snapshot guard (review round 2, issue 2): is the producer
	// in-index snapshot nSnap still ahead of the consumer's
	// out-index, i.e. do its writes still wait in the FIFO? The
	// indices are masked (mod kWEventFifoSize), so "ahead" is a
	// forward distance, not a plain comparison: the distance from
	// out-index to nSnap must be <= the pending count. False when
	// the out-index already passed the snapshot -- the idle drain
	// ran after this block was published (its target can pass a
	// later block's snapshot when the queue refills between the
	// failed block pop and the pending-count read), or the ring
	// lapped the snapshot. A drain/segment loop that only stops on
	// an exact index match would then wrap the whole ring and eat
	// later blocks' writes early. Residual corner: if the
	// out-index already passed the snapshot by k entries, the
	// masked distance reads N - k, so the guard reports "ahead"
	// whenever the pending count is >= N - k (buffer size minus
	// the overshoot) -- not only after a full ring lap of pushes.
	// The idle-drain arithmetic bounds that away at the production
	// cap: the drain relieves only to half cap, so the pending
	// count at the check stays below N - k for the overshoots
	// that occur there (max burst 602 < cap 4095), and the bounded
	// loop below caps the damage to the entries actually pending.
	bool FifoSnapAhead(size_t nSnap);

	// Shared per-write segment loop (Finding 2; review item 9):
	// walk a block of nFrames in segments split at each pending
	// write's frame offset (from the block's cycle span
	// [nStartCycle, nStartCycle + nCycles)), applying each write
	// at its offset instead of draining up front, so a
	// damp-then-key-on pair in one block gets samples for the damp
	// to act. nFifoSnap bounds which writes belong to this block:
	// the published block's snapshot. RenderChunk renders one segment of
	// nChunk frames starting at frame nDone and returns false on
	// render failure; it is called once per segment (never per
	// frame).
	// A template parameter (review round 2, item 4), not
	// std::function: the call is inlined, no indirection. Returns
	// the frames rendered (== nFrames on success, < nFrames if a
	// render failed); the caller owns all post-loop work (draining
	// at/past-end writes, silence for a failed render, snapshot
	// publishing).
	// Defined in mu50synth.cpp, not here: the header only
	// forward-declares libmu50::Synth, and the body calls
	// m_pSynth->write_register, which needs the complete type
	// (only mu50synth.cpp includes the real libmu50 header).
	// Both callers live in that TU, so the template is
	// instantiated there.
	template <class RenderChunkFn>
	size_t RenderSegments(size_t nFrames, u64 nStartCycle, u64 nCycles,
	                      size_t nFifoSnap, RenderChunkFn&& RenderChunk);

	// Drain the MIDI staging queue into SCI1 (split mode, audio
	// thread only, called at each AdvanceH8).
	void DrainMidiStage();

	// Take one work-RAM snapshot (audio thread, H8 idle): copy the
	// 64 KiB work RAM into the trace and clear the request. Called
	// from AdvanceH8 pre-step (before the H8 runs) and post-step
	// (after it ran). No-op unless the ramdump is enabled.
	void TakeRamDump(u8 nReason);

	// Note-on/note-off pair log (audio thread only; see the
	// m_Pair* state above). PairNoteOn/PairNoteOff run in
	// DrainMidiStage (H8 idle); PairKeyOn/PairRelease run in
	// OnH8SwpWrite (during the H8 step); PairAdvance runs in
	// AdvanceH8 post-step. All no-op unless pairs are enabled
	// (the callers gate on IsPairsEnabled()).
	void PairNoteOn(u8 nChan, u8 nPitch, u8 nVel, u64 nCycle);
	void PairNoteOff(u8 nChan, u8 nPitch, u64 nCycle);
	void PairKeyOn(u64 nCycle, unsigned nVoice);
	void PairRelease(u64 nCycle, unsigned nVoice);
	void PairAdvance(u64 nNow);
	// EnvelopeShadow helpers (Fix 1, audio thread only):
	// ShadowSampleForCycle maps an H8 cycle to a shadow sample
	// from the publish anchor (m_nShadowSample /
	// m_nShadowAnchorCycle). ShadowEnvelopeStatus advances the
	// shadow voice to the current read moment and returns its
	// envelope status byte (logging a 0x3f read as before).
	u64 ShadowSampleForCycle(u64 nCycle) const;
	u8 ShadowEnvelopeStatus(unsigned nChan);
	// The firmware's note-off scan, replicated on the Pi side
	// (H8TRACE §2): first voice 0->31 with flag=1 AND matching
	// (channel, pitch) in the work-RAM voice table (base 0x207e00,
	// stride 152, channel at +0x78 stored as index+1, pitch at
	// +0x79, flag at +0x7f). Returns the voice, or -1. The H8
	// must be idle (call only from DrainMidiStage, before the
	// step, or from OnH8SwpWrite, inside the step's hook).
	s8 PairScanVoiceTable(const u8* pRam, u8 nChan, u8 nPitch);

	// Queue one short message's bytes into SCI1 RX (Nuked byte-length
	// rules: 2 bytes for 0xC0/0xD0 channel messages, 3 otherwise;
	// 2 for 0xF1/0xF3, 3 for 0xF2, 1 for other system messages).
	// Audio thread only (called from DrainMidiStage).
	void QueueMIDIMessageBytes(u8 nStatus, u8 nData1, u8 nData2);

	libmu50::Synth* m_pSynth;

	// The H8 CPU port running the real MU50 firmware. It holds a
	// pointer to m_FirmwareROM, which is therefore kept alive for
	// the H8's lifetime and never modified after creation.
	mu50h8::Mu50H8* m_pH8;
	std::vector<u8> m_FirmwareROM;

	// H8 advance state (audio thread only)
	double m_dH8CycleCarry; // fractional emulated cycles into the next block
	bool m_bH8Halted;       // sticky: H8 stopped on an illegal opcode

	// Activity tracking for IsActive(), mirroring the Nuked pattern:
	// audible output within the last 0.5 s of native frames, or a
	// held/sustained note, keeps the clock up.
	u64 m_nWrittenNativeFrames;
	u64 m_nLastActiveNativeFrame;
	unsigned m_nHeldNotes;
	bool m_bSustain;
	bool m_bSustainedNotes;

	// Diag window stats: accumulated in Render (audio thread),
	// flushed in UpdateLCD outside the lock (mirrors the Nuked
	// window line).
	u64 m_nDiagWindowStartUs;
	u64 m_nDiagCalls;
	u64 m_nDiagTotalUs;
	u64 m_nDiagMaxUs;
	u64 m_nDiagH8Us;
	u64 m_nDiagSwpUs;
	u64 m_nDiagH8Insns;
	u64 m_nDiagOutputFrames;
	// Per-window MIDI/SWP diagnostic counters, flushed in UpdateLCD
	// alongside the timing stats (see the second diag line): bytes
	// accepted into the SCI1 queue, SCI1 RDR reads by the firmware,
	// SWP00 register writes, and the peak native SWP sample before
	// resampling (proves non-zero SWP output independent of gain).
	u64 m_nDiagMidiQueued;
	u64 m_nDiagSciRead;
	u64 m_nDiagSwpWrites;
	int m_nDiagNativePeak;
	// M3: audio-thread wait spin time inside ResamplePendingFront,
	// windowed like the other diag stats. The window
	// line's audio load is total Render time minus this wait.
	u64 m_nDiagWaitUs;
	// M3: last reported cumulative underrun count, for the window
	// line's per-window underrun delta (the atomic itself is never
	// reset, so host getters stay cumulative).
	u64 m_nDiagLastUnderrunFrames;
	u64 m_nDiagLastSwpRenderUs;

	float m_nGain;
	u8 m_nVolume;

	// Master-volume ramp (same shape as Nuked): SetMasterVolume only
	// stores the target; the applied volume chases it over ~5 ms so
	// a volume change is a smooth ramp, not a gain step at the next
	// Render call. Advanced once per output frame by
	// NextVolumeScale(), so it spans ResamplePulledBlock calls.
	// Audio-thread only; ResetVolumeRamp() is called by SwitchSynth
	// before this synth becomes current, so the audio thread is not
	// rendering it yet.
	static constexpr size_t VolumeRampFrames = 240; // ~5 ms at 48 kHz
	float m_fVolumeApplied;    // currently applied volume, 0.0-1.0
	float m_fVolumeRampTarget; // target the current ramp heads toward
	float m_fVolumeRampStep;   // per-frame step toward the target
	size_t m_nVolumeRampFrames; // frames remaining in the current ramp

	// Cubic Catmull-Rom resampler state (same 4-tap weights as
	// Nuked's cubic resampler; implemented locally so Nuked's files
	// are untouched).
	double m_dResampleRatio; // native frames per output frame
	double m_dResampleCarry; // fractional native position into the next block
	u32 m_nResampleDen;     // output sample rate; the Kaiser phase runs on
	                        // the exact rational 44100/m_nResampleDen, so a
	                        // fixed-point increment cannot drift off a phase
	                        // boundary (see ResamplePulledBlock)
	bool m_bResamplePrimed;  // false until the first block has rendered
	// Three native stereo frames carried across blocks: the frame
	// before the boundary (cubic's prev tap) plus the pair
	// straddling it. Without the prev frame, the first output of
	// each block would lose its fourth tap. Native frames are
	// 18-bit DAC samples (full scale 0x20000) in s32: the libmu50
	// 32-bit render keeps the two low DAC bits the 16-bit render
	// discards, and the float conversion applies the make-up trim
	// to the full 18-bit value.
	static constexpr size_t kNativeScratchFrames = 1024;
	s32 m_PrevSample[2];
	s32 m_LeftoverSample[2][2];
	s32 m_NativeScratch[2 * kNativeScratchFrames];
	float m_FloatScratch[1024];

	// Kaiser FIR resampler state (high-quality option, mirroring
	// the Nuked's Kaiser FIR). The 64-tap polyphase windowed-sinc
	// needs 31 frames of history before the block boundary and 32
	// frames of lookahead past it; the history is carried here
	// (the lookahead comes from the enlarged native-render margin).
	// m_FirHistory holds the 32 native frames immediately before
	// the current block's first effective frame (index 0), so the
	// FIR tap at effective index k<0 reads m_FirHistory[32+k].
	// s32: native frames are 18-bit DAC samples (see above).
	TMU50Resampler m_Resampler;
	s32 m_FirHistory[32][2];

	// W-event FIFO + native sample ring. The FIFO is the SPSC
	// cross-core queue (audio pushes cycle-stamped W records in
	// OnH8SwpWrite, SWP drains them; __atomic indices, 64-byte
	// line split in mu50spsc.h). FIFO indices mirror CRingBuffer's
	// convention (full = (in+1)&mask == out, usable 4095);
	// worst block burst 602 and worst render-chunk burst 2440,
	// both inside capacity. Ring element mirrors Nuked's
	// TSplitSample shape; ring fill never exceeds one block
	// (<= 1024 frames) against 16384 capacity.
	// m_nWEventFifoCap is the usable-entry cap for the full check
	// (default 4095 = the whole ring; the tiny-FIFO stress test
	// lowers it -- indices still wrap through all 4096 slots, so
	// wrap semantics are exercised even at a small cap).
	struct TWEvent
	{
		u64 nCycle;
		u16 nAddr;
		u8 nData;
	};
	static constexpr size_t kWEventFifoSize = 4096;
	mu50spsc::TSpscQueue<TWEvent, kWEventFifoSize> m_WEventFifo;
	size_t m_nWEventFifoCap;
	// Audio-side shadow of last-written SWP values (full 0x000-0x7ff
	// window), updated on every push. Read fallback (see
	// OnH8SwpRead): for side-effect-free control
	// registers the shadow is exact, and it is audio-local, so no
	// live-state race and no tear window between the two bytes of a
	// 16-bit bus read (the hook is per-byte; the seqlock retry the
	// plan suggested is subsumed by this -- there is no live read
	// left to tear). NOTE: register 0x01 is NOT a stored value -- it
	// is the state readback port (state_r). It is computed from the
	// per-block snapshot (m_StateSnapVoice / m_StateSnapCounter) in
	// OnH8SwpRead, never from this shadow; the old M0 measurement
	// ("reads always return the last-written value, 80,657/80,657")
	// predates state_r and does not apply to 0x01.
	u8 m_SwpShadow[2048];
	// Split-mode SWP00 state snapshot (Claude review 2026-11-15): the
	// SWP thread captures the voice/mixer state after each rendered
	// block and publishes it here; the audio thread computes state_r
	// (register 0x01) from it in OnH8SwpRead, using the shadowed state
	// address (m_SwpShadow[1]). One block of lag, no live-state race.
	// Plain POD (this header is C++14 and only forward-declares
	// libmu50; mu50synth.cpp copies from libmu50::StateSnapshot).
	// voice[chan][0]=filter, [1]=envelope, [2]=mixer glo,
	// [3]=mixer panl, [4]=mixer panr. Seqlock: m_nStateSeq is odd
	// while the SWP thread is writing, even when stable, 0 when no
	// snapshot has been published yet. __atomic access everywhere.
	// Fences (Copilot review on PR #12): the writer puts a RELEASE
	// fence after the odd bump so the data stores cannot become
	// visible before the odd seq, and the reader puts an ACQUIRE
	// fence between the copy and the nSeq1 load so the copy cannot
	// be reordered after the check. Without them the seqlock is
	// unsound on ARM's weak ordering. Strictly, the plain data
	// accesses are still a data race in the C++ sense; the fences
	// make the seqlock correct, relaxed byte-wise atomics or a
	// double-buffer would remove the race entirely.
	u8 m_StateSnapVoice[32][5];
	u32 m_StateSnapCounter;
	// Finding 3: publish sequence of the block this snapshot
	// reflects (TPublishedBlock nSeq of the block just rendered).
	// Seqlock-protected like the voice data above: written between
	// the odd/even m_nStateSeq bumps, read with the snapshot.
	// The audio thread compares it with the per-voice key-on /
	// release sequences in m_VoiceOverlay to decide whether the
	// snapshot already includes a key-on (else the overlay wins).
	u64 m_nStateSnapBlockSeq;
	u32 m_nStateSeq;
	// Last-good snapshot copy, audio-side only (Copilot review on
	// PR #12): the last successfully seqlock-read snapshot. If a
	// read cannot get a clean snapshot within its retry bound, it
	// returns state_r from this copy instead of falling back to the
	// echo (which would return the state address -- the bug the
	// snapshot fix removed). m_bLastGoodValid is false until the
	// first clean read. Only the "no snapshot yet" case (m_nStateSeq
	// == 0, boot only) ever uses the echo.
	u8 m_LastGoodVoice[32][5];
	u32 m_LastGoodCounter;
	// Finding 3: publish sequence of the block the last-good copy
	// reflects (m_nStateSnapBlockSeq at the clean read that saved
	// it). The last-good fallback path applies the same overlay
	// logic as the clean-read path, against this sequence.
	u64 m_nLastGoodBlockSeq;
	bool m_bLastGoodValid;
	// Finding 3: per-voice post-key-on overlay (audio-thread only).
	// OnH8SwpWrite records each key-on (control registers
	// 0x08-0x0b) with the publish sequence of the block that will
	// carry it (m_nNextPublishSeq + 1) and the five status bytes
	// the core reports right after keyon(), computed from the
	// SWP shadow (libmu50::KeyOnStatus). Until a snapshot with a
	// block sequence >= nKeyOnSeq arrives, OnH8SwpRead answers
	// from Status instead of the stale snapshot, so the firmware
	// never sees a fresh voice as finished (DECAY_DONE / 0xFF).
	// A decay-speed write with bit 7 set after the key-on marks
	// the voice released (nReleaseSeq / bReleased); the read then
	// reports the envelope byte with the mode forced to DECAY.
	// The overlay value is static for up to two blocks, so a very
	// fast attack completing inside that window is reported as
	// "still attacking" slightly longer than on hardware -- errs
	// on the safe side.
	struct TVoiceOverlay
	{
		u64 nKeyOnSeq = 0; // publish seq of the key-on's block; 0 = none
		u64 nKeyOnCycle = 0; // H8 cycle of the key-on trigger write; 0 = none
		u64 nReleaseSeq = 0; // publish seq of the last release write
		u64 nReleaseCycle = 0; // H8 cycle of the last release write
		bool bReleased = false; // a release write came after the key-on
		bool bStuckReported = false; // the trace already fired for this release
		u8 Status[5] = {}; // filter, envelope, glo, panl, panr
	};
	TVoiceOverlay m_VoiceOverlay[32];
	// EnvelopeShadow (Fix 1): core-2 copy of the 32 voice envelopes
	// (libmu50::EnvelopeShadow, created in the constructor). The
	// audio thread mirrors every firmware envelope write into it
	// (OnH8SwpWrite) and answers the register-0x01 envelope slot
	// from it, advanced to the read moment (OnH8SwpRead), instead
	// of the per-block snapshot + KeyOnStatus overlay above. The
	// overlay is still maintained and still serves the filter /
	// mixer slots. The shadow is audio-thread only; the SWP thread
	// never touches it. Held by unique_ptr because the header is
	// C++14 and only forward-declares libmu50 (the destructor is
	// defined in mu50synth.cpp, where the type is complete).
	std::unique_ptr<libmu50::EnvelopeShadow> m_pEnvelopeShadow;
	// EnvelopeShadow time base (audio thread only): the shadow
	// sample at the last AdvanceH8 publish and the H8 cycle at
	// that publish. ShadowSampleForCycle() maps an H8 cycle to a
	// shadow sample from this anchor: the shadow sample at the
	// anchor plus the H8 cycles since, at 44100 samples per
	// 10,000,000 cycles. Both advance at each publish (the shadow
	// by nNativeFrames, the cycle to the H8 cycle at the publish),
	// so they stay in lockstep; a read inside the current block
	// adds the cycles elapsed since the anchor.
	u64 m_nShadowSample = 0;
	u64 m_nShadowAnchorCycle = 0;
	// Finding 7: which voices have had a glo (0x2e) / pan (0x2f)
	// write since construction, one bit per (voice, reg): bit
	// (chan*2 + (reg == 0x2f)). The shadow seeds glo/pan at 0xff
	// (the MixerBlock's effective reset target, needed by the
	// key-on overlay), but the core's channel_regs reset them to
	// 0 -- so a read of a never-written 0x2e/0x2f must return
	// 0x00, not the shadow's 0xff (see OnH8SwpRead).
	// Audio thread only; set in OnH8SwpWrite, read in OnH8SwpRead.
	u64 m_nGloPanWrittenMask = 0;
	// Finding 3: Route A hybrid flag, audio-side copy for the
	// overlay filter formula (SetFilter0277 forwards it to the
	// core; the overlay needs the same value). Set before the SWP
	// thread starts, then read-only.
	bool m_bFilter0277;
	struct TNativeFrame
	{
		s32 nLeft;
		s32 nRight;
	};
	CRingBuffer<TNativeFrame, 16384> m_NativeRing;
	// Published blocks (SPSC: audio publishes, SWP pops).
	// nFifoSnap is the W-FIFO in-index at publish time: the
	// SWP core drains exactly up to it, so a block's render applies
	// exactly that block's writes even when the audio core has run
	// ahead (index bound, not cycle bound -- exact by construction).
	// nSeq is the block's monotonic publish sequence (M3): the
	// audio thread records the last aborted block's seq in
	// m_nAbortSeq, and the SWP core skips frames of blocks with
	// seq <= abortSeq (park-abort cleanup, see PCMTaskIteration).
	struct TPublishedBlock
	{
		size_t nFifoSnap;
		size_t nFrames;
		u64 nSeq;
		// Finding 2: H8 cycle span of the block's AdvanceH8 --
		// cycles at the start of the advance, and cycles actually
		// advanced (0 when halted). The SWP thread maps each
		// W event's cycle stamp to a frame offset within the block
		// from this span instead of applying all of the block's
		// writes at frame 0.
		u64 nStartCycle;
		u64 nCycles;
	};
	mu50spsc::TSpscQueue<TPublishedBlock, 16> m_PublishedBlocks;
	// MIDI staging: MIDI-thread produces,
	// audio drains at each AdvanceH8. Kind 0 = SysEx byte (nB0),
	// 1 = short message (nB0/nB1/nB2), 2 = AllSoundOff control.
	// Staging (not a spinlock around the H8's SCI queue) is the
	// M2 threading shape: the H8 object stays single-threaded
	// (audio only, zero H8 changes, exact MIDI timing preserved --
	// queue_midi_byte still runs on the audio thread with the same
	// cycles_ value), and MIDI handlers never take m_Lock.
	struct TMidiStage
	{
		u8 nKind;
		u8 nB0;
		u8 nB1;
		u8 nB2;
	};
	mu50spsc::TSpscQueue<TMidiStage, 1024> m_MidiStage;
	// Pi-side RAM-dump triggers (H8TRACE §7): the (ch-idx 1, pitch
	// 59) B3 note-on / note-off and the song-end panic request a
	// snapshot of the H8 work RAM, taken in AdvanceH8. Pre-step:
	// the note-off is queued but the firmware has not read it (the
	// flag just before the scan). Post-step: the firmware has
	// processed the queued bytes (the flag after the scan). Audio
	// thread only; DrainMidiStage sets them, AdvanceH8 consumes
	// them. Bitmask of CMU50Trace::RamDump* reason bits.
	u8 m_nRamDumpPreReason;
	u8 m_nRamDumpPostReason;
	// Periodic fallback: a post-step snapshot every 5 s of wall
	// time after the first note-on, so a missed MIDI trigger still
	// leaves context snapshots. Capped at 32 per boot so a long
	// session cannot crowd out the B3 dumps (the trace cap is 128
	// total).
	u64 m_nRamDumpLastPeriodicUs;
	unsigned m_nRamDumpPeriodicCount;
	bool m_bRamDumpSeenNote;
	// Panic throttle: the player sends CC120/121/123 on all 16
	// channels (48 messages); only the first of a burst requests
	// a snapshot (1 s of H8 cycles between panic requests).
	u64 m_nRamDumpLastPanicCycle;
	// Note-on/note-off pair log (RAMDUMP_RESULT §3; [mu50_pairs]
	// diagnostic, no sound-path change): tracks each MIDI note
	// from note-on (voice allocated at the key-on trigger) through
	// note-off (table lookup + release write) to silence after
	// the release, so a lost note-off can be traced to its exact
	// step. Audio thread only (DrainMidiStage / OnH8SwpWrite /
	// AdvanceH8); the trace (CMU50Trace::LogPair) owns the ring
	// and the SD write, so nothing here touches SD. The gate is
	// a single IsPairsEnabled() branch when pairs are off.
	//   Pending ON (FIFO): a note-on drained but not yet matched
	//   to its key-on trigger W write (addr 0x08-0x0b). Matched
	//   in FIFO order (the firmware processes MIDI in order, so
	//   key-ons follow note-ons in the same order). Aged out
	//   after PairWindowCycles with voice -1 (key-on never
	//   observed).
	//   Pending OFF (compacted list): a note-off drained, with
	//   the voice the table lookup would find (scanned at drain
	//   time, H8 idle: first flag=1 AND matching (ch,pitch),
	//   0->31 -- the firmware's own scan order; -1 = none).
	//   Resolved when a release W write (reg 0x28 bit 7) for
	//   that voice is seen (then the OFF line is emitted with
	//   release_issued=1 and the voice is watched for silence),
	//   or when PairWindowCycles pass with no release (emitted
	//   with release_issued=0). A release for a voice with no
	//   pending OFF (panic, or an OFF already emitted) is not a
	//   pair event and is ignored here.
	//   Awaiting silence (per voice): a voice released via a
	//   matched OFF, watched for the envelope reaching silence
	//   (DECAY_DONE + level >= 0x800). Cleared on the SILENT
	//   line, on re-key (the voice is stolen), or after
	//   PairSilentGiveUpCycles still audible (the stuck detector
	//   covers that case as reason 0).
	//   PairWindowCycles (50 ms @ 10 MHz) covers the worst SCI
	//   backlog (a dense burst of ~60 bytes is ~19 ms at 31250
	//   baud) with margin; a genuinely lost release/key-on never
	//   arrives, so the window only delays the verdict, it does
	//   not change it. (The constants live in the public section
	//   so the host test can check timing against them.)
	static constexpr size_t PairPendingOnCap = 64;
	static constexpr size_t PairPendingOffCap = 64;
	struct TPairPendingOn
	{
		u8 nChan;	// MIDI channel index
		u8 nPitch;
		u8 nVel;
		u64 nCycle;	// H8 cycle at drain
	};
	struct TPairPendingOff
	{
		u8 nChan;
		u8 nPitch;
		s8 nVoiceFound;	// table lookup result (-1 = none)
		u64 nCycle;	// H8 cycle at drain
	};
	struct TPairAwaitingSilence
	{
		bool bActive;
		u8 nChan;
		u8 nPitch;
		u64 nReleaseCycle;
	};
	TPairPendingOn m_PairPendingOn[PairPendingOnCap];
	size_t m_nPairOnIn;	// next write index (monotonic, mod cap)
	size_t m_nPairOnOut;	// next read index (monotonic, mod cap)
	TPairPendingOff m_PairPendingOff[PairPendingOffCap];
	size_t m_nPairOffCount;	// entries in use (compacted, audio only)
	TPairAwaitingSilence m_PairAwaitSilence[32];	// per voice
	u64 m_nPairDropped;	// pending overflows (ON FIFO / OFF list full)
	// Cross-thread counters (M2/M3 diag names): __atomic access
	// everywhere. Plain u64 fields + builtins, no <atomic>, so this
	// header stays Circle-compatible. Ring drops must stay 0 and
	// wq_full_waits must stay 0 at E1M1 load (a full FIFO makes
	// the H8 thread wait -- backpressure, never a drop).
	u64 m_nRingDrops;
	u64 m_nWqFullWaits;
	u64 m_nBlockWaits;
	u64 m_nStageDrops;
	u64 m_nRenderedEnqueued; // SWP: frames successfully enqueued
	u64 m_nConsumed;         // audio: frames dequeued
	u64 m_nPublishedCycles;  // audio: H8 cycles at last publish
	// Audio-only cycle span of the last AdvanceH8 call (Finding 2):
	// H8 cycles at the start of the advance, and cycles actually
	// advanced (0 when halted or when the advance was carry-only).
	// The published block carries the same span (see
	// TPublishedBlock).
	u64 m_nLastAdvanceStartCycle;
	u64 m_nLastAdvanceCycles;
	// M3 split diag + true underruns (__atomic access everywhere):
	// m_nUnderrunFrames counts every ring-empty-at-pull silence
	// insertion (pull shortfall + park-abort silence; drops are
	// enqueue-side only). It is cumulative; UpdateLCD
	// reports the per-window delta on the window line. SWP render
	// time and ring high-water feed the split line's per-core pct
	// and max-lag fields. m_nAbortSeq is the park-abort generation
	// (0 = none); publish seqs are monotonic for the synth's
	// lifetime and are NEVER reset (not even by 0xFF), so a fresh
	// block can never compare <= an old abort.
	u64 m_nUnderrunFrames;
	u64 m_nSwpRenderUs;
	u64 m_nRingHighWater;
	u64 m_nAbortSeq;
	u64 m_nNextPublishSeq;  // audio-only
	u64 m_nLastPublishedSeq; // audio-only: seq of block just published
	bool m_bLastPublishOk; // audio-only: last publish succeeded
	bool m_bSwpActive;       // false = parked (__atomic)
	bool m_bSwpParkAck;      // SWP set (__atomic)
	bool m_bAudioBusy;       // audio in RenderResampled (__atomic)
	// Resampler reset pending (review fix, round 4): set by
	// SplitActivate on core 0 (__atomic RELEASE), performed and
	// cleared by the audio thread at the top of its next Render
	// (__atomic ACQUIRE/RELEASE). SplitActivate runs on core 0
	// after m_pCurrentSynth has been swapped, so resetting the
	// resampler state there directly would race core 2, which
	// can be inside the resampler while its history/carry are
	// zeroed. The audio thread owns the resampler state, so it
	// performs the reset itself.
	bool m_bResamplerResetPending; // (__atomic)
	s32 m_SwpScratch[2 * kNativeScratchFrames]; // SWP-thread only
	// Audio-side pending resample blocks (lag-2 pipeline: at most 2).
	struct TPendingBlock
	{
		size_t nBlockOut;
		double dBlockStart;
		size_t nNativeRender;
		size_t nOutDone;
		u64 nSeq;
		// M3: false when the publish was skipped (queue full while
		// parked): no frames will ever arrive for this block, so
		// the pull silence-fills without waiting.
		bool bPublished;
	};
	TPendingBlock m_Pending[2];
	size_t m_nPendingCount;

	// M3: SWP-side native frame enqueue with park-abort skip.
	// Frames of blocks with seq <= m_nAbortSeq are dropped silently
	// (never counted as enqueued): without this, the tail of a
	// block the audio thread aborted would land in the ring after
	// the audio thread moved on and poison the next block's pull.
	// Returns true if the frame was enqueued.
	bool EnqueueSwpFrame(u64 nSeq, const TNativeFrame& Frame);

	// M3: refresh the ring-fill high-water after a rendered block
	// (SWP-thread only). The max over the window is the split
	// line's max-lag figure.
	void UpdateRingHighWater();
};

#endif

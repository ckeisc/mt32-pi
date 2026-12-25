//
// mu50synth.cpp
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

#include <cstring>
#include <strings.h>
#include <vector>

#include <circle/logger.h>
#include <circle/memory.h>
#include <circle/timer.h>
#include <circle/sched/scheduler.h>
#include <circle/cputhrottle.h>
#include <fatfs/ff.h>

#include "config.h"
#include "diaglog.h"
#include "mu50trace.h"
#include "lcd/ui.h"
#include "synth/mu50synth.h"
#include "synth/mu50h8.h"
#include "synth/fir44k48k.h"
#include "utility.h"

// libmu50 headers are only included here (this file is compiled as C++17;
// see Kernel.mk). Unlike libEmuSC, libmu50 needs no Circle compat shim:
// it uses only standard headers (algorithm, array, cstdint, limits,
// memory, string, tuple, utility, vector), no threads, no mutex, and it
// reports errors via return values rather than exceptions.
#include <libmu50/synth.hpp>
#include <libmu50/keyon_status.hpp>
#include <libmu50/envelope_shadow.hpp>

LOGMODULE("mu50synth");

// MU50 ROMs live in their own directory alongside the MT-32 "roms" and
// "soundfonts" directories, mirroring the EmuSC layout (roms/sc55).
const char* const MU50Disks[] = { "SD", "USB" };
const char MU50ROMDirectory[] = "roms/yamaha";

// ROM files are classified by size, mirroring the verified mu50 set:
// - Wave ROM is 2 x 2 MiB (xq057c0.ic18 + xq058c0.ic19, concatenated in
//   filename order) or a single 4 MiB file; libmu50 requires exactly 4 MiB
// - Firmware ROMs are 512 KiB each (xr174c0.ic7, yamaha_mu50.bin,
//   xq332e0.bin). Initialize() loads the default BIOS (xr174c0.ic7,
//   the M2-verified one) into the H8 ROM window, falling back to the
//   first filename-sorted candidate.
constexpr FSIZE_t WaveROMPartSize = 2 * 1024 * 1024;
constexpr FSIZE_t WaveROMTotalSize = 4 * 1024 * 1024;
constexpr FSIZE_t FirmwareROMSize = 512 * 1024;
constexpr size_t MaxROMFiles      = 16;
constexpr size_t MaxFirmwareFiles = 8;

namespace
{
bool ROMPathComparator(const CString& LHS, const CString& RHS)
{
	return strcasecmp(static_cast<const char*>(LHS), static_cast<const char*>(RHS)) < 0;
}

// Native-frame to float scale (18-bit DAC render path). The SWP00
// DAC is 18-bit (full scale 0x20000 = 131072), but the chip leaves
// 12 dB headroom above one full-scale voice, so real material sits
// far below full scale: Doom E1M1 peaks at 0.31 and Silpheed at 0.37
// of 18-bit full scale. Before the HEAD overhaul the wrapper scaled
// by kMHeadroom = 0.639 and Silpheed peaked at 0.95 of full scale,
// so the post-overhaul level is ~8 dB too quiet
// (20*log10(0.374/0.95) = -8.1 dB). kNativeTrim = 2.5 restores that
// tuned level (Silpheed 0.374 -> 0.94). Material denser than
// Silpheed will exceed 1.0, and the shared lookahead limiter in
// AudioTask holds it without clipping. '[mu50] gain' multiplies
// on top of this trim.
constexpr float kNativeFullScale = 131072.0f; // 18-bit DAC full scale
constexpr float kNativeTrim      = 2.5f;
constexpr float kNativeToFloat   = kNativeTrim / kNativeFullScale;

// H8 CPU clock (10 MHz) per libmu50 native audio frame (44.1 kHz).
constexpr double H8CyclesPerNativeFrame = 10000000.0 / 44100.0;

// Map a cycle-stamped W event to the native frame within its block
// (Finding 2): the firmware issued the write at nCycle, inside the
// block's [nStartCycle, nStartCycle + nCycles) span, so it takes
// effect that many frames into the block instead of at frame 0.
// 0 when the block advanced no cycles (halted / carry-only) or the
// event predates the block; nFrames when at/past the block end
// (the caller drains those after the loop). d * nFrames cannot
// overflow: d < nCycles (~54k max) and nFrames <= 1024.
size_t EventFrameOffset(u64 nCycle, u64 nStartCycle, u64 nCycles, size_t nFrames)
{
	if (nCycles == 0 || nCycle <= nStartCycle)
		return 0;
	const u64 nDelta = nCycle - nStartCycle;
	if (nDelta >= nCycles)
		return nFrames;
	return static_cast<size_t>(nDelta * nFrames / nCycles);
}

// Wake the SWP core from wfe (ARM only). On the host the worker
// thread never sleeps in wfe, so this is a no-op there. The bare
// `sev` asm does not assemble on x86, so it must be guarded --
// without this the file cannot build in the host harnesses
// (mu50spsc.h documents the same ARM/host split).
inline void WakeSwpCore()
{
#if defined(__aarch64__)
	__asm__ volatile ("sev" ::: "memory");
#endif
}

// H8 hook targets: the hook address is the SWP00 window offset
// (0x0000-0x07ff), which is exactly libmu50's register address.
// The write hook's cycle is the 10 MHz H8 cycle domain timestamp
// for the W-event FIFO (M1).
void MU50H8SwpWrite(void* pCtx, mu50h8::u64 nCycle, mu50h8::u16 nAddr, mu50h8::u8 nData)
{
	static_cast<CMU50Synth*>(pCtx)->OnH8SwpWrite(nCycle, nAddr, nData);
}

mu50h8::u8 MU50H8SwpRead(void* pCtx, mu50h8::u16 nAddr)
{
	return static_cast<CMU50Synth*>(pCtx)->OnH8SwpRead(nAddr);
}

// SCI1 RDR read by the firmware (see OnH8Sci1RdrRead).
void MU50H8Sci1RdrRead(void* pCtx)
{
	static_cast<CMU50Synth*>(pCtx)->OnH8Sci1RdrRead();
}

}

CMU50Synth::CMU50Synth(unsigned nSampleRate, float nGain, TMU50Resampler Resampler)
	: CSynthBase(nSampleRate),
	  m_pSynth(nullptr),
	  m_pH8(nullptr),
	  m_FirmwareROM(),
	  m_dH8CycleCarry(0.0),
	  m_bH8Halted(false),
	  m_nWrittenNativeFrames(0),
	  m_nLastActiveNativeFrame(0),
	  m_nHeldNotes(0),
	  m_bSustain(false),
	  m_bSustainedNotes(false),
	  m_nDiagWindowStartUs(0),
	  m_nDiagCalls(0),
	  m_nDiagTotalUs(0),
	  m_nDiagMaxUs(0),
	  m_nDiagH8Us(0),
	  m_nDiagSwpUs(0),
	  m_nDiagH8Insns(0),
	  m_nDiagOutputFrames(0),
	  m_nDiagMidiQueued(0),
	  m_nDiagSciRead(0),
	  m_nDiagSwpWrites(0),
	  m_nDiagNativePeak(0),
	  m_nDiagWaitUs(0),
	  m_nDiagLastUnderrunFrames(0),
	  m_nDiagLastSwpRenderUs(0),
	  m_nGain(nGain),
	  m_nVolume(100),
	  m_fVolumeApplied(1.0f),
	  m_fVolumeRampTarget(1.0f),
	  m_fVolumeRampStep(0.0f),
	  m_nVolumeRampFrames(0),
	  m_dResampleRatio(44100.0 / static_cast<double>(nSampleRate)),
	  m_dResampleCarry(0.0),
	  m_nResampleDen(nSampleRate),
	  m_bResamplePrimed(false),
	  m_PrevSample{},
	  m_LeftoverSample{},
	  m_NativeScratch{},
	  m_FloatScratch{},
	  m_Resampler(Resampler),
	  m_FirHistory{},
	  m_WEventFifo{},
	  m_nWEventFifoCap(kWEventFifoSize - 1),
	  m_SwpShadow{},
	  m_StateSnapVoice{},
	  m_StateSnapCounter(0),
	  m_nStateSnapBlockSeq(0),
	  m_nStateSeq(0),
	  m_LastGoodVoice{},
	  m_LastGoodCounter(0),
	  m_nLastGoodBlockSeq(0),
	  m_bLastGoodValid(false),
	  m_VoiceOverlay{},
	  m_bFilter0277(false),
	  m_NativeRing{},
	  m_PublishedBlocks{},
	  m_MidiStage{},
	  m_nRamDumpPreReason(0),
	  m_nRamDumpPostReason(0),
	  m_nRamDumpLastPeriodicUs(0),
	  m_nRamDumpPeriodicCount(0),
	  m_bRamDumpSeenNote(false),
	  m_nRamDumpLastPanicCycle(0),
	  m_PairPendingOn{},
	  m_nPairOnIn(0),
	  m_nPairOnOut(0),
	  m_PairPendingOff{},
	  m_nPairOffCount(0),
	  m_PairAwaitSilence{},
	  m_nPairDropped(0),
	  m_nRingDrops(0),
	  m_nWqFullWaits(0),
	  m_nBlockWaits(0),
	  m_nStageDrops(0),
	  m_nRenderedEnqueued(0),
	  m_nConsumed(0),
	  m_nPublishedCycles(0),
	  m_nLastAdvanceStartCycle(0),
	  m_nLastAdvanceCycles(0),
	  m_nUnderrunFrames(0),
	  m_nSwpRenderUs(0),
	  m_nRingHighWater(0),
	  m_nAbortSeq(0),
	  m_nNextPublishSeq(0),
	  m_nLastPublishedSeq(0),
	  m_bLastPublishOk(false),
	  m_bSwpActive(true),
	  m_bSwpParkAck(false),
	  m_bAudioBusy(false),
	  m_bResamplerResetPending(false),
	  m_SwpScratch{},
	  m_Pending{},
	  m_nPendingCount(0)
{
	// Finding 3: seed the per-channel shadow with the EFFECTIVE
	// reset values for the registers the key-on overlay reads:
	// phase hi 0x80 (reg 0x08), LPF info 0x27ff (regs 0x20/0x21),
	// glo 0xff (reg 0x2e) and pan 0xff (reg 0x2f). Without this a
	// voice the firmware keys on without first writing a register
	// would get an overlay computed from zeros instead of the
	// reset values (e.g. filter 0xff instead of 0xc0). NOTE: for
	// 0x08/0x20/0x21 these match Synth::Impl::reset's channel_regs
	// seeds, but for 0x2e/0x2f they do NOT -- channel_regs resets
	// glo/pan to 0x00, while the MixerBlock's own m_glo/m_pan
	// reset to 0xff, which is the value the overlay must use
	// (a live core reports status 0xff for a never-written
	// glo/pan). The read path therefore returns 0x00
	// for a never-written 0x2e/0x2f via the written-mask
	// (Finding 7) instead of the shadow's 0xff. Address decoding
	// mirrors Synth::write_register's rchan window:
	// addr = ((reg & 0x3e) << 5) | (reg & 1) | (voice << 1).
	// All other overlay registers reset to 0, matching the shadow.
	for (unsigned nChan = 0; nChan < 32; ++nChan)
	{
		const unsigned nBase = nChan << 1;
		m_SwpShadow[0x100 | nBase] = 0x80; // reg 0x08 phase hi
		m_SwpShadow[0x400 | nBase] = 0x27; // reg 0x20 LPF info hi
		m_SwpShadow[0x401 | nBase] = 0xff; // reg 0x21 LPF info lo
		m_SwpShadow[0x5c0 | nBase] = 0xff; // reg 0x2e glo
		m_SwpShadow[0x5c1 | nBase] = 0xff; // reg 0x2f pan
	}
	// EnvelopeShadow (Fix 1): core-2 copy of the 32 voice envelopes.
	// Created here so it exists before any firmware write or read.
	m_pEnvelopeShadow = std::make_unique<libmu50::EnvelopeShadow>();
}

CMU50Synth::~CMU50Synth()
{
	// The H8 first: its hooks point back at this synth.
	if (m_pH8)
		delete m_pH8;
	if (m_pSynth)
		delete m_pSynth;
}

bool CMU50Synth::ScanROMs(TROMPaths& OutPaths)
{
	CString WaveCandidates[MaxROMFiles];
	CString BigWaveCandidates[MaxROMFiles];
	CString FirmwareCandidates[MaxFirmwareFiles];
	size_t nWaveCount     = 0;
	size_t nBigWaveCount  = 0;
	size_t nFirmwareCount = 0;

	// Loop over each disk; the first disk with a complete set wins
	for (auto pDisk : MU50Disks)
	{
		nWaveCount = nBigWaveCount = nFirmwareCount = 0;

		CString DirectoryPath;
		DirectoryPath.Format("%s:/%s", pDisk, MU50ROMDirectory);

		DIR Dir;
		FILINFO FileInfo;
		FRESULT Result = f_findfirst(&Dir, &FileInfo, DirectoryPath, "*");

		while (Result == FR_OK && *FileInfo.fname)
		{
			// Ensure not directory, hidden, or system file
			if (!(FileInfo.fattrib & (AM_DIR | AM_HID | AM_SYS)))
			{
				CString ROMPath;
				ROMPath.Format("%s/%s", static_cast<const char*>(DirectoryPath), FileInfo.fname);

				const FSIZE_t nSize = FileInfo.fsize;
				if (nSize == WaveROMPartSize && nWaveCount < MaxROMFiles)
					WaveCandidates[nWaveCount++] = ROMPath;
				else if (nSize == WaveROMTotalSize && nBigWaveCount < MaxROMFiles)
					BigWaveCandidates[nBigWaveCount++] = ROMPath;
				else if (nSize == FirmwareROMSize && nFirmwareCount < MaxFirmwareFiles)
					FirmwareCandidates[nFirmwareCount++] = ROMPath;
			}

			Result = f_findnext(&Dir, &FileInfo);
		}

		f_closedir(&Dir);

		if (nWaveCount == 2 || nBigWaveCount > 0)
			break;
	}

	// Firmware files are enumerated for BIOS selection in Initialize()
	for (size_t i = 0; i < nFirmwareCount; ++i)
	{
		LOGNOTE("MU50 firmware candidate: %s",
		        static_cast<const char*>(FirmwareCandidates[i]));
		OutPaths.FirmwarePaths[i] = FirmwareCandidates[i];
	}
	OutPaths.nFirmwareCount = nFirmwareCount;

	if (nWaveCount == 2)
	{
		// Deterministic order: the 2 MiB parts must be concatenated in
		// filename order (xq057c0.ic18, then xq058c0.ic19)
		Utility::QSort(WaveCandidates, ROMPathComparator, 0, nWaveCount - 1);
		OutPaths.WaveROMPaths[0] = WaveCandidates[0];
		OutPaths.WaveROMPaths[1] = WaveCandidates[1];
		OutPaths.nWaveROMCount   = 2;
	}
	else if (nBigWaveCount > 0)
	{
		if (nBigWaveCount > 1)
			Utility::QSort(BigWaveCandidates, ROMPathComparator, 0, nBigWaveCount - 1);
		OutPaths.WaveROMPaths[0] = BigWaveCandidates[0];
		OutPaths.nWaveROMCount   = 1;
	}
	else
	{
		LOGWARN("Incomplete MU50 wave ROM set in %s (2 MiB parts: %u, 4 MiB files: %u)",
		        MU50ROMDirectory, static_cast<unsigned>(nWaveCount),
		        static_cast<unsigned>(nBigWaveCount));
		return false;
	}

	OutPaths.bValid = true;

	LOGNOTE("MU50 wave ROM set: %u file(s), firmware candidates: %u",
	        static_cast<unsigned>(OutPaths.nWaveROMCount),
	        static_cast<unsigned>(nFirmwareCount));

	return true;
}

bool CMU50Synth::ReadFile(const char* pPath, u8* pBuffer, size_t nSize)
{
	FIL File;
	if (f_open(&File, pPath, FA_READ) != FR_OK)
		return false;

	size_t nTotalRead = 0;
	while (nTotalRead < nSize)
	{
		UINT nRead = 0;
		// Read in bounded chunks; f_read's UINT count is 32-bit, but
		// keep each call small for the FatFs buffer
		const UINT nWant = static_cast<UINT>(Utility::Min(nSize - nTotalRead, static_cast<size_t>(65536)));
		if (f_read(&File, pBuffer + nTotalRead, nWant, &nRead) != FR_OK || nRead == 0)
		{
			f_close(&File);
			return false;
		}
		nTotalRead += nRead;
	}

	f_close(&File);
	return nTotalRead == nSize;
}

bool CMU50Synth::Initialize()
{
	TROMPaths ROMPaths;
	if (!ScanROMs(ROMPaths))
		return false;

	// Concatenate the wave ROM parts into the exactly-4 MiB buffer
	// libmu50 requires (it copies the buffer on load, so this vector
	// is freed again below)
	std::vector<u8> WaveROM;
	WaveROM.reserve(WaveROMTotalSize);
	for (size_t i = 0; i < ROMPaths.nWaveROMCount; ++i)
	{
		const size_t nPartSize = (ROMPaths.nWaveROMCount == 1)
			? WaveROMTotalSize
			: WaveROMPartSize;
		const size_t nOldSize = WaveROM.size();
		WaveROM.resize(nOldSize + nPartSize);
		if (!ReadFile(static_cast<const char*>(ROMPaths.WaveROMPaths[i]),
		              WaveROM.data() + nOldSize, nPartSize))
		{
			LOGWARN("MU50 wave ROM read failed: %s",
			        static_cast<const char*>(ROMPaths.WaveROMPaths[i]));
			return false;
		}
	}

	if (WaveROM.size() != WaveROMTotalSize)
	{
		LOGWARN("MU50 wave ROM size mismatch: %u bytes", static_cast<unsigned>(WaveROM.size()));
		return false;
	}

	// The core always renders at its native 44.1 kHz; the engine
	// resamples to the output rate in RenderResampled()
	libmu50::Config LibConfig;
	LibConfig.sample_rate = 44100;
	m_pSynth = new libmu50::Synth(LibConfig);

	const libmu50::Status LoadStatus = m_pSynth->load_wave_rom(WaveROM);
	if (!LoadStatus)
	{
		LOGWARN("libmu50 wave ROM load failed: %s", LoadStatus.message.c_str());
		delete m_pSynth;
		m_pSynth = nullptr;
		return false;
	}

	LOGNOTE("libmu50 %s initialized: wave ROM loaded", libmu50::version());

	// Front end: the real Yamaha firmware on the H8 CPU port. Prefer
	// xr174c0.ic7 (default BIOS 0, the M2-verified one); otherwise the
	// first filename-sorted candidate. The firmware buffer is kept as
	// a member: Mu50H8 holds a pointer to it for its lifetime, so it
	// is filled before H8 creation and never modified after. Firmware
	// must sit on the same disk as the wave set: ScanROMs stops at
	// the first disk with a complete wave set.
	if (ROMPaths.nFirmwareCount == 0)
	{
		LOGWARN("MU50 firmware ROM missing in %s (engine unavailable)", MU50ROMDirectory);
		delete m_pSynth;
		m_pSynth = nullptr;
		return false;
	}
	Utility::QSort(ROMPaths.FirmwarePaths, ROMPathComparator, 0, ROMPaths.nFirmwareCount - 1);
	CString FirmwarePath;
	bool bFirmwareFound = false;
	for (size_t i = 0; i < ROMPaths.nFirmwareCount; ++i)
	{
		const char* pFullPath = static_cast<const char*>(ROMPaths.FirmwarePaths[i]);
		const char* pSlash    = strrchr(pFullPath, '/');
		const char* pBase     = pSlash ? pSlash + 1 : pFullPath;
		if (strcasecmp(pBase, "xr174c0.ic7") == 0)
		{
			FirmwarePath   = ROMPaths.FirmwarePaths[i];
			bFirmwareFound = true;
			break;
		}
	}
	if (!bFirmwareFound)
	{
		LOGWARN("MU50 default BIOS xr174c0.ic7 not found, using fallback: %s",
		        static_cast<const char*>(ROMPaths.FirmwarePaths[0]));
		FirmwarePath = ROMPaths.FirmwarePaths[0];
	}
	m_FirmwareROM.resize(FirmwareROMSize);
	if (!ReadFile(static_cast<const char*>(FirmwarePath),
	              m_FirmwareROM.data(), FirmwareROMSize))
	{
		LOGWARN("MU50 firmware ROM read failed: %s",
		        static_cast<const char*>(FirmwarePath));
		m_FirmwareROM.clear();
		delete m_pSynth;
		m_pSynth = nullptr;
		return false;
	}

	mu50h8::Hooks H8Hooks;
	H8Hooks.ctx       = this;
	H8Hooks.swp_write = MU50H8SwpWrite;
	H8Hooks.swp_read  = MU50H8SwpRead;
	H8Hooks.sci1_rdr_read = MU50H8Sci1RdrRead;
	H8Hooks.midi_tx   = nullptr; // firmware MIDI out is unused by the engine
	H8Hooks.log       = nullptr; // null in the engine (harness prints it)
	m_pH8 = new mu50h8::Mu50H8(m_FirmwareROM.data(), H8Hooks);
	m_pH8->reset();
	// EnvelopeShadow (Fix 1): reset the core-2 envelope copy and
	// its time base with the H8 (both start at cycle/sample 0).
	if (m_pEnvelopeShadow)
		m_pEnvelopeShadow->reset();
	m_nShadowSample = 0;
	m_nShadowAnchorCycle = 0;

	LOGNOTE("MU50 H8 front end initialized: firmware %s",
	        static_cast<const char*>(FirmwarePath));
	// Fix markers (binary-visible in kernel8.img and in the boot
	// log): EnvelopeShadow answers register-0x01 envelope reads
	// from a core-2 copy, and the SCI RDR read re-raises RXI while
	// bytes remain in the receive buffer.
	LOGNOTE("MU50 fixes: EnvelopeShadow envelope status, SCI RXI re-raise");

	CDiagLog::Get().LogLine("init synth=mu50 wave=ok firmware=%s h8=ok heap_free_low_kb=%u",
	                        static_cast<const char*>(FirmwarePath),
	                        static_cast<unsigned>(CMemorySystem::Get()->GetHeapFreeSpace(HEAP_LOW) / 1024));

	// Apply any master volume set before initialization completed
	SetMasterVolume(m_nVolume);

	return true;
}

void CMU50Synth::OnH8SwpWrite(u64 nCycle, u16 nAddr, u8 nData)
{
	// Called from AdvanceH8 (audio thread). Push the event into the
	// W-event FIFO in firmware order; the shadow always tracks the
	// last-written value (split-mode read fallback). Firmware writes
	// that the register core rejects are ignored at drain time
	// (should not happen once the wave ROM is loaded).
	// A full FIFO makes the H8 thread WAIT (backpressure,
	// counted once per episode) -- W events are synthesis
	// events, never dropped (unlike Nuked's latch stores).
	// The wait count is the wq_full_waits counter and must
	// stay 0 at E1M1 load (worst block burst 602 < 4095
	// usable).
	if (m_pSynth)
	{
		const TWEvent Event{ nCycle, nAddr, nData };
		// Pi-side trace (HOSTREPRO §5): every H8->SWP write, in
		// firmware order, same fields as the host trace. No-op
		// unless [mu50_trace] is enabled.
		CMU50Trace::Get().LogSwpWrite(nCycle, nAddr, nData, m_nNextPublishSeq + 1);
		// Pre-write shadow value (for the overlay target
		// comparisons below: the shadow is updated next, so the
		// old value must be captured here).
		u8 nOldShadow = 0;
		if (nAddr < sizeof(m_SwpShadow))
		{
			nOldShadow = m_SwpShadow[nAddr];
			m_SwpShadow[nAddr] = nData;
		}
		// The state-address write (reg 0x01) is NOT applied
		// here: the core is SWP-thread-owned, and the read
		// observes the address via the shadow (see
		// OnH8SwpRead). The segment loop applies the write
		// itself at its frame offset.
		// Finding 3: track key-ons / releases for the 0x01
		// overlay (audio thread only). The overlay gives a
		// 0x01 read the post-key-on voice state while the
		// key-on write is still queued for the segment loop:
		// the read compares the write sequence against the
		// snapshot sequence (see OnH8SwpRead). nWriteSeq is
		// the publish sequence of the block this write will
		// drain into: the block published at the end of the
		// AdvanceH8 running now.
		{
			const u64 nWriteSeq = m_nNextPublishSeq + 1;
			if (nAddr >= 0x08 && nAddr <= 0x0b)
			{
				// Key-on trigger (Synth::write_register):
				// address 0x0b = voices 0-7, 0x0a = 8-15,
				// 0x09 = 16-23, 0x08 = 24-31; each set bit
				// keys on one voice. NOTE: this is NOT
				// registers 0x20-0x2b -- those are per-voice
				// filter/envelope parameters, read below
				// from the shadow.
				const unsigned nGroup = 0x0b - nAddr;
				for (unsigned nBit = 0; nBit < 8; ++nBit)
				{
					if (!(nData & (1u << nBit)))
						continue;
					const unsigned nChan = nGroup * 8 + nBit;
					auto ChanReg = [&](u8 nReg) -> u8 {
						// rchan window decode, mirroring
						// Synth::write_register.
						const u16 nShadowAddr = static_cast<u16>(((nReg & 0x3e) << 5) | (nReg & 1) | (nChan << 1));
						return m_SwpShadow[nShadowAddr];
					};
					libmu50::KeyOnRegs Regs;
					Regs.attack_speed = ChanReg(0x26);
					Regs.attack_level = ChanReg(0x27);
					Regs.decay_speed = ChanReg(0x28);
					Regs.lpf_info = static_cast<u16>(ChanReg(0x21) | (ChanReg(0x20) << 8));
					Regs.lpf_speed = ChanReg(0x22);
					Regs.glo = ChanReg(0x2e);
					Regs.pan = ChanReg(0x2f);
					Regs.filter_0277 = m_bFilter0277;
					TVoiceOverlay& Overlay = m_VoiceOverlay[nChan];
					libmu50::KeyOnStatus(Regs, Overlay.Status);
					Overlay.nKeyOnSeq = nWriteSeq;
					Overlay.nKeyOnCycle = nCycle;
					Overlay.nReleaseSeq = 0;
					Overlay.nReleaseCycle = 0;
					Overlay.bReleased = false;
					Overlay.bStuckReported = false;
					// Note-on/note-off pair log: this trigger is
					// the voice allocation for the oldest
					// unmatched note-on (FIFO order). Also clears
					// any silence watch on the voice (it is
					// sounding again).
					if (CMU50Trace::Get().IsPairsEnabled())
						PairKeyOn(nCycle, nChan);
					// EnvelopeShadow (Fix 1): mirror the key-on
					// into the core-2 envelope copy at this
					// write's shadow sample, so a 0x01 envelope
					// read right after the key-on answers from
					// the copy instead of the stale snapshot.
					if (m_pEnvelopeShadow)
						m_pEnvelopeShadow->keyon(static_cast<int>(nChan),
						                         static_cast<u32>(ShadowSampleForCycle(nCycle)));
				}
			}
			else if (nAddr < 0x800)
			{
				// Per-channel window (rchan decode).
				const u8 nReg = static_cast<u8>(((nAddr >> 5) & 0x3e) | (nAddr & 1));
				const unsigned nChan = (nAddr >> 1) & 0x1f;
				TVoiceOverlay& Overlay = m_VoiceOverlay[nChan];
				// EnvelopeShadow (Fix 1): mirror envelope-register
				// writes into the core-2 copy at this write's
				// shadow sample. Only the four envelope registers
				// matter here; the other per-voice writes do not
				// touch the envelope.
				if (m_pEnvelopeShadow)
				{
					const u32 nShadowSample = static_cast<u32>(ShadowSampleForCycle(nCycle));
					switch (nReg)
					{
					case 0x26: m_pEnvelopeShadow->attack_speed_w(static_cast<int>(nChan), nData, nShadowSample); break;
					case 0x27: m_pEnvelopeShadow->attack_level_w(static_cast<int>(nChan), nData, nShadowSample); break;
					case 0x28: m_pEnvelopeShadow->decay_speed_w(static_cast<int>(nChan), nData, nShadowSample); break;
					case 0x29: m_pEnvelopeShadow->decay_level_w(static_cast<int>(nChan), nData, nShadowSample); break;
					default: break;
					}
				}
				if (nReg == 0x28 && (nData & 0x80))
				{
					// A decay speed write (reg 0x28) with bit
					// 7 set forces the envelope mode to DECAY
					// (EnvelopeBlock::decay_speed_w) -- the
					// release. Record it so a read before the
					// snapshot catches up reports DECAY, not
					// the snapshot's pre-release mode. The
					// release cycle is the trace's stuck-voice
					// clock: a voice still sounding 5 s after
					// this write is a hang.
					Overlay.nReleaseSeq = nWriteSeq;
					Overlay.nReleaseCycle = nCycle;
					Overlay.bReleased = true;
					// Note-on/note-off pair log: a release write
					// for this voice. Matches the oldest pending
					// note-off for it (or a -1 lookup whose
					// (ch,pitch) this voice holds) and watches
					// the voice for silence.
					if (CMU50Trace::Get().IsPairsEnabled())
						PairRelease(nCycle, nChan);
				}
				// A write to a register whose status byte the
				// overlay reports clears that byte's done bit
				// -- but only when the write actually moves the
				// target the core tracks. The core sets a NEW
				// target on the write and reports not-done until
				// the ramp/sweep reaches it (MixerBlock glo_w /
				// pan_w, FilterBlock info_w), so the overlay
				// must not keep reporting the old target as done
				// -- the firmware would otherwise see a fade as
				// finished while the voice is still ramping and
				// could steal the voice early. The level bits
				// are untouched: the write itself does not change
				// the current level. Comparing the new target
				// against the old target (from the pre-write
				// shadow value) is exact whenever the done bit
				// is set -- then the current level equals the
				// old target (keyon() sets current = target,
				// and nothing moves it while the target is
				// unchanged), so the new done state is exactly
				// (new target == old target); when the done bit
				// is already clear the clear is a no-op. A
				// blind clear would over-clear: e.g. pan
				// 0x40->0x60 moves panl (0x100->0x180) but
				// leaves panr at 0x000, so panr must stay done.
				// Clearing is harmless when the overlay is not
				// consulted: a never-keyed voice has a zero
				// Status[], and a snapshot-covered voice only
				// uses Status[1], which this never touches.
				switch (nReg)
				{
				case 0x20: // LPF info (high byte)
				case 0x21: // LPF info (low byte)
				{
					// Filter target (FilterBlock::info_w):
					// level = info & 0x7ff, capped at 0x7c0
					// under the 0277 hybrid when the resonance
					// bits are below 4; target = level | 0x800
					// (or 0 when level is 0). The write changes
					// one byte of the 16-bit pair; the other
					// byte comes from the shadow (unchanged by
					// this write).
					const auto FilterTarget = [&](u16 nInfo) -> u16 {
						u16 nLevel = static_cast<u16>(nInfo & 0x7ff);
						if (m_bFilter0277 && (nInfo >> 11) < 4 && nLevel > 0x7c0)
							nLevel = 0x7c0;
						return nLevel ? static_cast<u16>(nLevel | 0x800) : 0;
					};
					const u16 nAddr20 = static_cast<u16>(0x400 | (nChan << 1));
					const u16 nAddr21 = static_cast<u16>(0x401 | (nChan << 1));
					const u16 nNewInfo = static_cast<u16>(
						((nReg == 0x20 ? nData : m_SwpShadow[nAddr20]) << 8) |
						(nReg == 0x21 ? nData : m_SwpShadow[nAddr21]));
					const u16 nOldInfo = static_cast<u16>(
						((nReg == 0x20 ? nOldShadow : m_SwpShadow[nAddr20]) << 8) |
						(nReg == 0x21 ? nOldShadow : m_SwpShadow[nAddr21]));
					if (FilterTarget(nNewInfo) != FilterTarget(nOldInfo))
						Overlay.Status[0] &= 0x3f; // filter
					break;
				}
				case 0x2e: // glo (master level)
					// glo_w: target = data << 4 (injective),
					// so the target moves iff the value does.
					if (nData != nOldShadow)
						Overlay.Status[2] &= 0x3f;
					// Finding 7: record that this voice's glo
					// has been written (see m_nGloPanWrittenMask).
					m_nGloPanWrittenMask |= (1ULL << (nChan * 2));
					break;
				case 0x2f: // pan
				{
					// Pan targets (MixerBlock::pan_w): the two
					// sides derive from different bits of the
					// pan byte, so each side clears only when
					// ITS target moves.
					const auto PanTargetL = [](u8 nPan) -> u16 {
						const u16 nT = static_cast<u16>((nPan << 2) & 0x3c0);
						return nT == 0x3c0 ? 0xfff : nT;
					};
					const auto PanTargetR = [](u8 nPan) -> u16 {
						const u16 nT = static_cast<u16>((nPan << 6) & 0x3c0);
						return nT == 0x3c0 ? 0xfff : nT;
					};
					if (PanTargetL(nData) != PanTargetL(nOldShadow))
						Overlay.Status[3] &= 0x3f; // panl
					if (PanTargetR(nData) != PanTargetR(nOldShadow))
						Overlay.Status[4] &= 0x3f; // panr
					// Finding 7: record that this voice's pan
					// has been written.
					m_nGloPanWrittenMask |= (1ULL << (nChan * 2 + 1));
					break;
				}
				default:
					break;
				}
			}
		}
		// Cap-gated backpressure (cap <= 4095 usable; the
		// TryPush full check below is the backstop). Single
		// producer: pending cannot grow between the wait exit
		// and the push, so the push must succeed.
		if (m_WEventFifo.PendingForProducer() >= m_nWEventFifoCap)
		{
			__atomic_add_fetch(&m_nWqFullWaits, 1, __ATOMIC_RELAXED);
			while (m_WEventFifo.PendingForProducer() >= m_nWEventFifoCap)
			{
				// Wake the SWP core: it may be asleep in
				// wfe (PCMTask sleeps after 64 idle spins)
				// with no block published, so no publish
				// sev is coming -- without this the wait
				// could outlast the consumer's sleep. On
				// the host this is a no-op (see
				// WakeSwpCore).
				WakeSwpCore();
				mu50spsc::CpuRelax();
			}
		}
		m_WEventFifo.TryPush(Event);
		++m_nDiagSwpWrites;
	}
}

bool CMU50Synth::FifoSnapAhead(size_t nSnap)
{
	// Forward distance from the out-index to the snapshot, masked
	// (indices wrap mod kWEventFifoSize); the snapshot is ahead iff
	// that distance is within the pending count. See the header
	// comment for the exactness bound (buffer size minus the
	// overshoot, not a full ring lap).
	const size_t nDist = (nSnap - m_WEventFifo.OutIndex()) &
	                     decltype(m_WEventFifo)::Mask;
	return nDist <= m_WEventFifo.PendingForConsumer();
}

void CMU50Synth::DrainWEventsUpTo(size_t nSnap)
{
	// Applies pending events in firmware order up to the producer
	// in-index snapshot nSnap. The SWP thread passes the
	// published block's snapshot (drain exactly that block's writes).
	// SWP-thread only (including the idle drain in
	// PCMTaskIteration, same thread), never concurrent.
	// Stale-snapshot guard (review round 2, issue 2): if the
	// out-index already passed nSnap (the idle drain ran after this
	// block was published), return immediately -- the old loop only
	// stopped on an exact index match, so it wrapped the whole ring
	// and emptied the queue, landing later writes early. The loop
	// is also bounded by the entry distance, so it can never
	// over-drain even if the producer laps the ring mid-drain.
	if (!FifoSnapAhead(nSnap))
		return;
	size_t nRemaining = (nSnap - m_WEventFifo.OutIndex()) &
	                    decltype(m_WEventFifo)::Mask;
	while (nRemaining-- > 0)
	{
		TWEvent Event;
		if (!m_WEventFifo.TryPeek(Event))
			break; // cannot happen: snap is behind in-index
		if (m_pSynth)
			m_pSynth->write_register(Event.nAddr, Event.nData);
		m_WEventFifo.Pop();
	}
}

u8 CMU50Synth::OnH8SwpRead(u16 nAddr)
{
	// The SWP thread owns live register state, so the audio
	// thread must never read it. Register 0x01 is the state readback
	// port (not a stored value): compute state_r from the latest
	// published per-block snapshot, using the shadowed state address
	// (m_SwpShadow[1] == control_regs[1]) -- except the envelope
	// slot, which answers from the EnvelopeShadow (Fix 1) instead
	// of the snapshot, so a voice keyed on a moment ago reads as
	// sounding rather than as the snapshot's pre-key-on 0x3F.
	// Seqlock read: retry if the SWP thread is mid-write or the
	// snapshot changed under us; fall back to the echo (shadow) if
	// no snapshot exists yet. For every other address the
	// pending-scan newest-wins first (reads are cold, single-address
	// 0x001, always read-your-own-write); the audio-side shadow
	// covers the case where the newest write was already drained
	// (shadow == last written == live for side-effect-free control
	// registers, and the firmware never reads any other address).
	// A failed read returns 0, matching the harness stub behavior.
	if (nAddr == 0x01)
	{
		// EnvelopeShadow (Fix 1): the envelope slot (state address
		// >> 5 == 2) answers from the core-2 envelope copy,
		// advanced to the exact moment of this read. The copy tracks
		// the firmware's own writes, so it needs no snapshot and
		// bypasses the seqlock below entirely. Filter, mixer glo /
		// pan and the sample counter keep the snapshot + overlay
		// path. m_pH8 is null only before Initialize (no firmware
		// reads then); fall through to the snapshot path if so.
		const u8 nStateAddr = m_SwpShadow[1];
		const int nChan = nStateAddr & 0x1f;
		if (m_pH8 && (nStateAddr >> 5) == 2)
			return ShadowEnvelopeStatus(static_cast<unsigned>(nChan));
		// Finding 3: apply the key-on overlay to one state_r
		// byte. nSnapSeq is the publish sequence the snapshot
		// reflects; nSlot is the voice-status slot (0 filter,
		// 1 envelope, 2 glo, 3 panl, 4 panr). If the snapshot
		// predates the voice's key-on, the overlay's
		// post-key-on bytes win (a release after the key-on
		// forces the envelope mode to DECAY). Otherwise a
		// release newer than the snapshot still forces the
		// envelope byte to DECAY, keeping the snapshot's
		// level bits. The sample-counter case never reaches
		// here (it has no per-voice state to overlay).
		// Pi-side trace (HOSTREPRO §5): the last-good fallback
		// path reports src +3, as in the host trace.
		bool bTraceLastGood = false;
		auto OverlayState = [&](int nChan, int nSlot, u8 nSnapValue, u64 nSnapSeq) -> u8 {
			const TVoiceOverlay& Overlay = m_VoiceOverlay[nChan];
			u8 nRet; int nSrc;
			if (Overlay.nKeyOnSeq > nSnapSeq)
			{
				if (nSlot == 1 && Overlay.bReleased) { nRet = libmu50::DecayEnvelopeStatus(Overlay.Status[1]); nSrc = 1; }
				else { nRet = Overlay.Status[nSlot]; nSrc = 1; }
			}
			else if (nSlot == 1 && Overlay.bReleased && Overlay.nReleaseSeq > nSnapSeq)
			{
				nRet = libmu50::DecayEnvelopeStatus(nSnapValue); nSrc = 2;
			}
			else
			{
				nRet = nSnapValue; nSrc = 0;
			}
			// src 0=snapshot, 1=overlay-keyon, 2=overlay-release; +3 on the last-good path.
			if (nSlot == 1 && nRet == 0x3f)
				CMU50Trace::Get().LogEnvRead(m_pH8->cycles(), static_cast<u8>(nChan), nRet, nSnapSeq,
				                             Overlay.nKeyOnSeq, Overlay.nReleaseSeq,
				                             Overlay.bReleased,
				                             static_cast<u8>(nSrc + (bTraceLastGood ? 3 : 0)));
			return nRet;
		};
		// Seqlock read (Copilot review on PR #12): spin while the SWP
		// thread is mid-write (odd seq) -- the writer's critical
		// section is only ~160 bytes, so it finishes quickly. Never
		// fall back to the echo on a torn read: the echo returns the
		// state address, which is exactly the bug this fix removes.
		// Only the "no snapshot yet" case (seq == 0, boot only) uses
		// the echo. If the retry bound is hit, return state_r from
		// the last-good copy instead.
		for (int nTry = 0; nTry < 10; ++nTry)
		{
			const u32 nSeq0 = __atomic_load_n(&m_nStateSeq, __ATOMIC_ACQUIRE);
			if (nSeq0 == 0)
				break; // no snapshot yet (boot only): fall through to echo
			if ((nSeq0 & 1) != 0)
			{
				// SWP mid-write: relax (yield) so the writer's copy
				// can finish before the next try. Without this the 10
				// tries finish in nanoseconds and a collision goes
				// straight to the last-good copy without ever waiting
				// (Copilot follow-up on PR #12). That fallback is
				// still correct, but the spin should actually spin.
				mu50spsc::CpuRelax();
				continue;
			}
			u8 Voice[32][5];
			for (int c = 0; c < 32; ++c)
				for (int s = 0; s < 5; ++s)
					Voice[c][s] = m_StateSnapVoice[c][s];
			const u32 nCounter = m_StateSnapCounter;
			const u64 nBlockSeq = m_nStateSnapBlockSeq;
			// ACQUIRE fence: the copy above must not be reordered
			// after the nSeq1 load. An acquire load on nSeq1 keeps
			// later accesses from moving above it, but not earlier
			// ones from moving below it, so without this fence the
			// copy could be performed after the check. (Copilot
			// review on PR #12; matters on ARM.)
			__atomic_thread_fence(__ATOMIC_ACQUIRE);
			const u32 nSeq1 = __atomic_load_n(&m_nStateSeq, __ATOMIC_ACQUIRE);
			if (nSeq0 != nSeq1)
			{
				mu50spsc::CpuRelax();
				continue; // torn read: retry
			}
			// Clean read: save as last-good, then compute state_r.
			for (int c = 0; c < 32; ++c)
				for (int s = 0; s < 5; ++s)
					m_LastGoodVoice[c][s] = Voice[c][s];
			m_LastGoodCounter = nCounter;
			m_nLastGoodBlockSeq = nBlockSeq;
			m_bLastGoodValid = true;
			switch (nStateAddr >> 5)
			{
			case 0: return OverlayState(nChan, 0, Voice[nChan][0], nBlockSeq); // filter_status
			case 1: return static_cast<u8>(0xc0 | (nCounter >> 13)); // sample counter
			case 2: return OverlayState(nChan, 1, Voice[nChan][1], nBlockSeq); // envelope_status
			case 3: return OverlayState(nChan, 2, Voice[nChan][2], nBlockSeq); // mixer_status_glo
			case 4: return OverlayState(nChan, 3, Voice[nChan][3], nBlockSeq); // mixer_status_panl
			case 5: return OverlayState(nChan, 4, Voice[nChan][4], nBlockSeq); // mixer_status_panr
			default: return 0;
			}
		}
		// Retry bound hit: return state_r from the last-good copy
		bTraceLastGood = true;
		// rather than the echo. (If there is no last-good copy, no
		// snapshot was ever published, so fall through to the echo
		// below -- boot only.)
		if (m_bLastGoodValid)
		{
			switch (nStateAddr >> 5)
			{
			case 0: return OverlayState(nChan, 0, m_LastGoodVoice[nChan][0], m_nLastGoodBlockSeq);
			case 1: return static_cast<u8>(0xc0 | (m_LastGoodCounter >> 13));
			case 2: return OverlayState(nChan, 1, m_LastGoodVoice[nChan][1], m_nLastGoodBlockSeq);
			case 3: return OverlayState(nChan, 2, m_LastGoodVoice[nChan][2], m_nLastGoodBlockSeq);
			case 4: return OverlayState(nChan, 3, m_LastGoodVoice[nChan][3], m_nLastGoodBlockSeq);
			case 5: return OverlayState(nChan, 4, m_LastGoodVoice[nChan][4], m_nLastGoodBlockSeq);
			default: return 0;
			}
		}
	}
	TWEvent Event;
	if (m_WEventFifo.FindNewest([nAddr](const TWEvent& E) { return E.nAddr == nAddr; }, Event))
		return Event.nData;
	if (nAddr < sizeof(m_SwpShadow))
	{
		// Finding 7: the shadow seeds glo (0x2e) and pan (0x2f)
		// at 0xff -- the MixerBlock's effective reset target,
		// which the key-on overlay needs -- but the core's
		// channel_regs reset those two registers to 0, so a
		// read before the first write must return 0x00, not
		// 0xff. The written-mask records which (voice, reg)
		// pairs have actually been written; never-written
		// 0x2e/0x2f read as the channel_regs reset (0x00).
		// (0x2e/0x2f are the only shadow seeds that differ
		// from channel_regs reset; 0x08/0x20/0x21 match.)
		if (nAddr >= 0x400 && nAddr < 0x800)
		{
			const u8 nReg = static_cast<u8>(((nAddr >> 5) & 0x3e) | (nAddr & 1));
			if (nReg == 0x2e || nReg == 0x2f)
			{
				const unsigned nChan = (nAddr >> 1) & 0x1f;
				const u64 nBit = 1ULL << (nChan * 2 + (nReg == 0x2f ? 1 : 0));
				if ((m_nGloPanWrittenMask & nBit) == 0)
					return 0x00;
			}
		}
		return m_SwpShadow[nAddr];
	}
	return 0;
}

void CMU50Synth::OnH8Sci1RdrRead()
{
	// Called from the H8's sci_read (inside AdvanceH8 during
	// Render, audio thread). Counts SCI1 RDR reads, normally one
	// per MIDI byte the firmware consumes.
	++m_nDiagSciRead;
}

void CMU50Synth::DrainMidiStage()
{
	// Audio thread only, called at each AdvanceH8.
	// Bytes staged by the MIDI thread land in SCI1 exactly as if
	// the MIDI handler had queued them directly: cycles_ is
	// unchanged since the last advance, so the line-driver edge
	// times (cycles_+320) are identical to direct-queue timing.
	// Note tracking and the MIDI monitor move to the drain too, so
	// all note state stays on the audio thread.
	TMidiStage Stage;
	while (m_MidiStage.TryPop(Stage))
	{
		if (Stage.nKind == 0)
		{
			if (m_pH8->queue_midi_byte(Stage.nB0))
				++m_nDiagMidiQueued;
			else
				// Pi-side trace: a byte dropped at the H8 SCI queue
				// (4096 B ring full) -- the key counter for the UART
				// byte-loss hypothesis. No-op unless enabled.
				CMU50Trace::Get().LogSciOverrun();
		}
		else if (Stage.nKind == 1)
		{
			const u8 nStatus = Stage.nB0;
			const u8 nData1  = Stage.nB1;
			const u8 nData2  = Stage.nB2;
			if (nStatus < 0xF0)
			{
				const u8 nType = nStatus & 0xF0;
				if (nType == 0x90 && nData2 > 0)
					++m_nHeldNotes;
				else if (nType == 0x80 || (nType == 0x90 && nData2 == 0))
				{
					if (m_bSustain && m_nHeldNotes > 0)
					{
						--m_nHeldNotes;
						m_bSustainedNotes = true;
					}
					else if (m_nHeldNotes > 0)
						--m_nHeldNotes;
				}
				else if (nType == 0xB0 && nData1 == 64)
				{
					m_bSustain = nData2 >= 64;
					if (!m_bSustain)
						m_bSustainedNotes = false;
				}
				// Pi-side RAM dump (H8TRACE §7): the (ch-idx 1,
				// pitch 59) B3 note-on / note-off and the panic
				// request a work-RAM snapshot. The snapshot itself
				// is taken in AdvanceH8 (pre/post step), so the
				// RAM is read while the H8 is idle. Audio thread
				// only; the trace gate keeps this to one branch
				// when the ramdump is off.
				if (CMU50Trace::Get().IsRamDumpEnabled())
				{
					const u8 nChan = nStatus & 0x0F;
					// Any note-on arms the periodic fallback (5 s
					// after the first note of the song), so a
					// missed B3 trigger still leaves context
					// snapshots -- the fallback must not depend
					// on the B3 trigger it backs up.
					if (nType == 0x90 && nData2 > 0)
						m_bRamDumpSeenNote = true;
					if (nType == 0x90 && nData2 > 0 && nChan == 1 && nData1 == 59)
					{
						// Note-on: post-step (the firmware sets
						// the flag ~220 cycles after the key-on
						// trigger, inside this block).
						m_nRamDumpPostReason = static_cast<u8>(m_nRamDumpPostReason |
						                                       CMU50Trace::RamDumpNoteOn);
					}
					else if ((nType == 0x80 || (nType == 0x90 && nData2 == 0)) &&
					         nChan == 1 && nData1 == 59)
					{
						// Note-off: pre-step (flag just before
						// the scan) AND post-step (flag after
						// the scan cleared it, if it did).
						m_nRamDumpPreReason = static_cast<u8>(m_nRamDumpPreReason |
						                                      CMU50Trace::RamDumpNoteOffPre);
						m_nRamDumpPostReason = static_cast<u8>(m_nRamDumpPostReason |
						                                       CMU50Trace::RamDumpNoteOffPost);
					}
					else if (nType == 0xB0 && (nData1 == 120 || nData1 == 121 || nData1 == 123))
					{
						// Panic: post-step only, throttled to
						// one per second of H8 cycles (the
						// player sends it on all 16 channels).
						// m_nRamDumpLastPanicCycle == 0 means
						// "no panic yet" (the H8 has run the
						// boot by the time any MIDI is drained,
						// so cycles() is never 0 here).
						const u64 nNow = m_pH8 ? m_pH8->cycles() : 0;
						if (m_nRamDumpLastPanicCycle == 0 ||
						    nNow - m_nRamDumpLastPanicCycle >= 10000000ULL)
						{
							m_nRamDumpLastPanicCycle = nNow;
							m_nRamDumpPostReason = static_cast<u8>(m_nRamDumpPostReason |
							                                       CMU50Trace::RamDumpPanic);
						}
					}
				}
				// Pi-side note-on/note-off pair log ([mu50_pairs]):
				// track each note's lifecycle. The gate keeps
				// this to one branch when pairs are off. The
				// note-on's voice is filled in when the key-on
				// trigger W write follows (PairKeyOn); the
				// note-off's table lookup runs here, while the
				// H8 is idle and the table is stable.
				if (CMU50Trace::Get().IsPairsEnabled())
				{
					const u8 nPairChan = nStatus & 0x0F;
					const u64 nPairCycle = m_pH8 ? m_pH8->cycles() : 0;
					if (nType == 0x90 && nData2 > 0)
						PairNoteOn(nPairChan, nData1, nData2, nPairCycle);
					else if (nType == 0x80 || (nType == 0x90 && nData2 == 0))
						PairNoteOff(nPairChan, nData1, nPairCycle);
				}
			}
			QueueMIDIMessageBytes(nStatus, nData1, nData2);
			CSynthBase::HandleMIDIShortMessage(
				static_cast<u32>(nStatus) | (static_cast<u32>(nData1) << 8) |
				(static_cast<u32>(nData2) << 16));
		}
		else if (Stage.nKind == 2)
		{
			// AllSoundOff: CC 120 + CC 123 on every channel.
			// Pi-side RAM dump: the panic equivalent -- a
			// post-step snapshot, same 1 s throttle as the
			// player's CC panic (see the kind-1 branch).
			if (CMU50Trace::Get().IsRamDumpEnabled())
			{
				const u64 nNow = m_pH8 ? m_pH8->cycles() : 0;
				if (m_nRamDumpLastPanicCycle == 0 ||
				    nNow - m_nRamDumpLastPanicCycle >= 10000000ULL)
				{
					m_nRamDumpLastPanicCycle = nNow;
					m_nRamDumpPostReason = static_cast<u8>(m_nRamDumpPostReason |
					                                       CMU50Trace::RamDumpPanic);
				}
			}
			for (u8 nChannel = 0; nChannel < 16; ++nChannel)
			{
				QueueMIDIMessageBytes(static_cast<u8>(0xB0 | nChannel), 120, 0);
				QueueMIDIMessageBytes(static_cast<u8>(0xB0 | nChannel), 123, 0);
			}
			m_nHeldNotes      = 0;
			m_bSustain        = false;
			m_bSustainedNotes = false;
			CSynthBase::AllSoundOff();
		}
	}
}

void CMU50Synth::TakeRamDump(u8 nReason)
{
	// Audio thread only, H8 idle (called from AdvanceH8 pre/post
	// step). The 64 KiB copy is the consistent snapshot; the trace
	// owns the slot and the Drain (core 1) owns the SD write.
	// No-op unless the ramdump is enabled (SubmitRamDump gates
	// on it) or the H8 is gone.
	if (!m_pH8 || nReason == 0)
		return;
	CMU50Trace::Get().SubmitRamDump(nReason, m_pH8->cycles(), m_pH8->GetWorkRAM());
}

// Note-on/note-off pair log ([mu50_pairs], diagnostic only).
// Audio thread only; every method is a no-op unless pairs are
// enabled (the callers gate on IsPairsEnabled(), and LogPair
// gates again). The voice-table layout is H8TRACE §1 (base
// 0x207e00, stride 152, channel at +0x78 stored as index+1,
// pitch at +0x79, flag at +0x7f); the image offset is the H8
// address minus 0x200000 (GetWorkRAM() returns ram_[]).

s8 CMU50Synth::PairScanVoiceTable(const u8* pRam, u8 nChan, u8 nPitch)
{
	// The firmware's note-off scan, replicated (H8TRACE §2):
	// voices 0->31, flag first, then channel, then pitch; stop
	// at the first voice whose flag is set AND whose (channel,
	// pitch) matches. The caller must hold the H8 idle (the RAM
	// is stable) -- DrainMidiStage (before the step) or
	// OnH8SwpWrite (inside the step's hook).
	if (!pRam)
		return -1;
	const size_t nBase = 0x7e00;	// 0x207e00 - 0x200000
	for (unsigned v = 0; v < 32; ++v)
	{
		const u8* pRec = pRam + nBase + v * 0x98;
		if (pRec[0x7f] == 0)
			continue;
		if (pRec[0x78] != static_cast<u8>(nChan + 1))
			continue;
		if (pRec[0x79] != nPitch)
			continue;
		return static_cast<s8>(v);
	}
	return -1;
}

void CMU50Synth::PairNoteOn(u8 nChan, u8 nPitch, u8 nVel, u64 nCycle)
{
	// Queue the note-on; the voice is filled in when the key-on
	// trigger W write follows (PairKeyOn, FIFO order). A full
	// FIFO drops the oldest pending ON (counted): a burst of
	// more than 64 note-ons in one window is not expected
	// (E1M1's densest block is ~20), and the drop keeps the
	// queue moving instead of wedging the audio thread.
	if (m_nPairOnIn - m_nPairOnOut >= PairPendingOnCap)
	{
		++m_nPairOnOut;	// drop the oldest
		++m_nPairDropped;
	}
	TPairPendingOn& Slot = m_PairPendingOn[m_nPairOnIn % PairPendingOnCap];
	Slot.nChan = nChan;
	Slot.nPitch = nPitch;
	Slot.nVel = nVel;
	Slot.nCycle = nCycle;
	++m_nPairOnIn;
}

void CMU50Synth::PairNoteOff(u8 nChan, u8 nPitch, u64 nCycle)
{
	// The table lookup runs here, while the H8 is idle (the note
	// was queued but not yet read): this is the voice the
	// firmware's scan will find, unless an earlier message in
	// this block changes the table first (the scan order is the
	// same, so the common case is exact). A full list drops the
	// entry (counted) rather than wedging.
	if (m_nPairOffCount >= PairPendingOffCap)
	{
		++m_nPairDropped;
		return;
	}
	TPairPendingOff& Slot = m_PairPendingOff[m_nPairOffCount];
	Slot.nChan = nChan;
	Slot.nPitch = nPitch;
	Slot.nVoiceFound = m_pH8 ? PairScanVoiceTable(m_pH8->GetWorkRAM(), nChan, nPitch) : -1;
	Slot.nCycle = nCycle;
	++m_nPairOffCount;
}

// EnvelopeShadow helpers (Fix 1, audio thread only).
u64 CMU50Synth::ShadowSampleForCycle(u64 nCycle) const
{
	// Shadow sample at the last AdvanceH8 publish, plus the H8
	// cycles since that publish at 44100 samples per 10,000,000
	// cycles. The anchor only moves at a publish, and a read or
	// write inside the current block is always at or after the
	// anchor cycle, so the delta is never negative (the clamp is
	// a guard for a reset H8). Integer math: the delta is at most
	// ~two blocks (~60k cycles), so delta * 44100 fits in u64.
	if (nCycle <= m_nShadowAnchorCycle)
		return m_nShadowSample;
	return m_nShadowSample + (nCycle - m_nShadowAnchorCycle) * 44100ULL / 10000000ULL;
}

u8 CMU50Synth::ShadowEnvelopeStatus(unsigned nChan)
{
	// Advance this voice's envelope copy to the exact moment of
	// the read, then answer from the copy. Keeps the 0x3f
	// diagnostic (LogEnvRead) the overlay path had: a 0x3f here
	// means the copy itself reports "already silent" for a voice
	// the firmware just keyed on, which would be a shadow bug,
	// not a snapshot lag. src 4 = envelope shadow (0 = snapshot,
	// 1 = overlay key-on, 2 = overlay release, +3 = last-good).
	const u64 nCycle = m_pH8 ? m_pH8->cycles() : 0;
	const u8 nRet = m_pEnvelopeShadow ?
		m_pEnvelopeShadow->envelope_status(static_cast<int>(nChan),
		                                   static_cast<u32>(ShadowSampleForCycle(nCycle))) : 0;
	if (nRet == 0x3f)
	{
		const TVoiceOverlay& Overlay = m_VoiceOverlay[nChan];
		CMU50Trace::Get().LogEnvRead(nCycle, static_cast<u8>(nChan), nRet,
		                             m_nStateSnapBlockSeq,
		                             Overlay.nKeyOnSeq, Overlay.nReleaseSeq,
		                             Overlay.bReleased, 4);
	}
	return nRet;
}

void CMU50Synth::PairKeyOn(u64 nCycle, unsigned nVoice)
{
	// A key-on trigger bit for this voice: it is the allocation
	// for the oldest unmatched note-on (the firmware processes
	// MIDI in order). Clear any silence watch on the voice (it
	// is sounding again). With no pending ON, the key-on has no
	// matching note-on (drained before pairs were enabled, or a
	// pending overflow) -- log it as an unmatched key-on
	// (ch/pitch 255) so it is visible, not silently dropped.
	m_PairAwaitSilence[nVoice].bActive = false;
	if (m_nPairOnIn == m_nPairOnOut)
	{
		CMU50Trace::Get().LogPair(nCycle, CMU50Trace::PairOn, 255, 255, 0,
		                          static_cast<s8>(nVoice), 0, 0);
		return;
	}
	const TPairPendingOn& On = m_PairPendingOn[m_nPairOnOut % PairPendingOnCap];
	CMU50Trace::Get().LogPair(nCycle, CMU50Trace::PairOn, On.nChan, On.nPitch,
	                          On.nVel, static_cast<s8>(nVoice), 0, 0);
	++m_nPairOnOut;
}

void CMU50Synth::PairRelease(u64 nCycle, unsigned nVoice)
{
	// A release W write (reg 0x28 bit 7) for this voice: match
	// the oldest pending note-off for it. A -1 lookup also
	// matches when this voice's table record holds the OFF's
	// (ch,pitch) -- the drain-time scan can miss a voice whose
	// flag was set by an earlier message in the same block, and
	// the (ch,pitch) persists after release (only the flag is
	// cleared), so the record identifies the voice. A release
	// with no pending OFF (panic, or an OFF already emitted) is
	// not a pair event and is ignored. The matched OFF is
	// emitted with release_issued=1, and the voice is watched
	// for silence.
	for (size_t i = 0; i < m_nPairOffCount; ++i)
	{
		TPairPendingOff& Off = m_PairPendingOff[i];
		bool bMatch = (Off.nVoiceFound == static_cast<s8>(nVoice));
		if (!bMatch && Off.nVoiceFound == -1 && m_pH8)
		{
			const u8* pRam = m_pH8->GetWorkRAM();
			const u8* pRec = pRam + 0x7e00 + nVoice * 0x98;
			bMatch = (pRec[0x78] == static_cast<u8>(Off.nChan + 1) &&
			          pRec[0x79] == Off.nPitch);
		}
		if (!bMatch)
			continue;
		CMU50Trace::Get().LogPair(Off.nCycle, CMU50Trace::PairOff, Off.nChan,
		                          Off.nPitch, 0, Off.nVoiceFound, 1, nCycle);
		TPairAwaitingSilence& Watch = m_PairAwaitSilence[nVoice];
		Watch.bActive = true;
		Watch.nChan = Off.nChan;
		Watch.nPitch = Off.nPitch;
		Watch.nReleaseCycle = nCycle;
		// Compact the list (audio thread only; <= 64 entries).
		for (size_t j = i + 1; j < m_nPairOffCount; ++j)
			m_PairPendingOff[j - 1] = m_PairPendingOff[j];
		--m_nPairOffCount;
		return;
	}
}

void CMU50Synth::PairAdvance(u64 nNow)
{
	// Post-step, once per block. (a) Emit OFF lines for pending
	// note-offs whose release window passed with no release
	// (release_issued=0). (b) Age out pending note-ons whose
	// key-on never arrived (voice -1). (c) Scan released voices
	// for silence. The window is PairWindowCycles (50 ms); the
	// give-up is PairSilentGiveUpCycles (10 s).
	for (size_t i = 0; i < m_nPairOffCount;)
	{
		const TPairPendingOff& Off = m_PairPendingOff[i];
		if (nNow < Off.nCycle || nNow - Off.nCycle <= PairWindowCycles)
		{
			++i;
			continue;
		}
		CMU50Trace::Get().LogPair(Off.nCycle, CMU50Trace::PairOff, Off.nChan,
		                          Off.nPitch, 0, Off.nVoiceFound, 0, 0);
		for (size_t j = i + 1; j < m_nPairOffCount; ++j)
			m_PairPendingOff[j - 1] = m_PairPendingOff[j];
		--m_nPairOffCount;
	}
	while (m_nPairOnIn > m_nPairOnOut)
	{
		const TPairPendingOn& On = m_PairPendingOn[m_nPairOnOut % PairPendingOnCap];
		if (nNow < On.nCycle || nNow - On.nCycle <= PairWindowCycles)
			break;
		CMU50Trace::Get().LogPair(On.nCycle, CMU50Trace::PairOn, On.nChan,
		                          On.nPitch, On.nVel, -1, 0, 0);
		++m_nPairOnOut;
	}
	// Silence scan: the envelope byte is the SWP snapshot's slot
	// 1, read raw (single byte, single-copy atomic on ARM; one
	// block stale at most -- the stuck scan reads it the same
	// way). Silence is DECAY_DONE (mode bits 0xc0) with level >=
	// 0x800 (level bits >= 0x20): the terminal 0xff state, not
	// the attack-start 0x3f (mode ATTACK, about to sound).
	for (unsigned v = 0; v < 32; ++v)
	{
		TPairAwaitingSilence& Watch = m_PairAwaitSilence[v];
		if (!Watch.bActive)
			continue;
		const u8 nEnv = m_StateSnapVoice[v][1];
		if ((nEnv & 0xc0) == 0xc0 && (nEnv & 0x3f) >= 0x20)
		{
			CMU50Trace::Get().LogPair(nNow, CMU50Trace::PairSilent,
			                          Watch.nChan, Watch.nPitch, 0,
			                          static_cast<s8>(v), 0, 0);
			Watch.bActive = false;
		}
		else if (nNow < Watch.nReleaseCycle ||
		         nNow - Watch.nReleaseCycle > PairSilentGiveUpCycles)
		{
			// Still audible 10 s after the release: give up
			// the watch (the stuck detector covers it as
			// reason 0). Clearing also keeps a stale watch
			// from firing a spurious SILENT in a later song
			// for the old (ch,pitch).
			Watch.bActive = false;
		}
	}
}

void CMU50Synth::AdvanceH8(size_t nNativeFrames)
{
	// Staged MIDI lands before any stepping, even when halted or
	// when this block is empty -- MIDI handlers stage regardless
	// of halt state. Always drained: staging (not direct queueing
	// under m_Lock) removes the race where midi_line_tick() read
	// the SCI queue on the audio thread without the lock while the
	// MIDI handlers queued under it, corrupting the queue during
	// SysEx bursts.
	DrainMidiStage();

	// Pi-side RAM dump, pre-step (H8TRACE §7): a (ch-idx 1, pitch
	// 59) note-off was queued above but the firmware has not read
	// it yet -- the flag state just before the note-off scan. The
	// H8 is idle here (DrainMidiStage only queued bytes), so the
	// copy is a consistent snapshot.
	if (m_nRamDumpPreReason != 0)
	{
		TakeRamDump(m_nRamDumpPreReason);
		m_nRamDumpPreReason = 0;
	}

	if (!m_pH8 || nNativeFrames == 0)
	{
		m_nLastAdvanceStartCycle = 0;
		m_nLastAdvanceCycles      = 0;
		// No step happened, so there is no distinct post-step
		// state: drop the post request rather than duplicating
		// the pre-step snapshot.
		m_nRamDumpPostReason = 0;
		return;
	}

	// Finding 2: record the block's cycle span so W events can be
	// mapped to frame offsets; the published block carries the
	// same span (see TPublishedBlock). nCycles is the cycles actually
	// advanced -- 0 when halted (run_until never runs) or when the
	// advance was carry-only (nAdvance == 0).
	const u64 nStartCycle = m_pH8->cycles();
	if (!m_bH8Halted)
	{
		m_dH8CycleCarry += static_cast<double>(nNativeFrames) * H8CyclesPerNativeFrame;
		const u64 nAdvance = static_cast<u64>(m_dH8CycleCarry);
		m_dH8CycleCarry -= static_cast<double>(nAdvance);
		if (nAdvance > 0)
		{
			const bool bDiag      = CDiagLog::Get().IsEnabled();
			const u64 nStartUs    = bDiag ? CTimer::Get()->GetClockTicks() : 0;
			const u64 nStartInsns = m_pH8->instr_count();
			if (!m_pH8->run_until(m_pH8->cycles() + nAdvance))
			{
				// Sticky: a halted CPU stays halted until a system
				// reset (0xFF) revives it. Should not happen: M2
				// ran 23.7M instructions through boot with no halt.
				m_bH8Halted = true;
				LOGWARN("MU50 H8 halted at pc=0x%08x (illegal opcode); firmware stopped",
				        m_pH8->illegal_pc());
			}
			if (bDiag)
			{
				m_nDiagH8Us += CTimer::Get()->GetClockTicks() - nStartUs;
				m_nDiagH8Insns += m_pH8->instr_count() - nStartInsns;
			}
		}
	}
	m_nLastAdvanceStartCycle = nStartCycle;
	m_nLastAdvanceCycles     = m_pH8->cycles() - nStartCycle;
	// Publish the block (RELEASE) even when halted -- the SWP
	// thread still renders every block after a halt
	// (decay/silence), or the audio thread would wait forever.
	// The snapshot bound makes the SWP drain exact even when the
	// audio core has run ahead: only writes pushed before this
	// publish are applied to this block's render. A full block
	// queue waits (counted); with 16 slots and the SWP core
	// faster than the H8, it never fills in steady state.
	const u64 nSeq = ++m_nNextPublishSeq;
	const TPublishedBlock Block{ m_WEventFifo.InIndex(), nNativeFrames, nSeq,
	                             m_nLastAdvanceStartCycle, m_nLastAdvanceCycles };
	m_bLastPublishOk = true;
	if (!m_PublishedBlocks.TryPush(Block))
	{
		__atomic_add_fetch(&m_nBlockWaits, 1, __ATOMIC_RELAXED);
		while (!m_PublishedBlocks.TryPush(Block))
		{
			// M3: parked mid-publish (sustained parked
			// rendering, e.g. the starve test): skip the
			// publish rather than wedging. The block's W
			// events stay queued (SWP drains them later, so
			// SWP state stays correct); the pull sees
			// bPublished=false and silence-fills without
			// waiting. Never skip for any other reason: a
			// skipped publish while SWP is live would lose
			// the block's audio.
			if (!__atomic_load_n(&m_bSwpActive, __ATOMIC_ACQUIRE))
			{
				m_bLastPublishOk = false;
				break;
			}
			mu50spsc::CpuRelax();
		}
	}
	m_nLastPublishedSeq = nSeq;
	// Wake core 3 if it is sleeping in wfe (it idles there
	// instead of Yield, which belongs to core 0). Only when
	// the block was actually published; a skipped publish
	// (parked SWP) has no block to render.
	if (m_bLastPublishOk)
		WakeSwpCore();
	// EnvelopeShadow (Fix 1): bring all 32 envelope copies up to
	// the end of this block and re-anchor the H8-cycle -> shadow
	// sample map at this publish. The real chip renders this many
	// samples for the block whether or not the publish was skipped
	// (a skipped publish still renders silence), so the shadow
	// advances by nNativeFrames either way; the anchor cycle is
	// the H8 cycle at the publish.
	m_nShadowSample += nNativeFrames;
	if (m_pEnvelopeShadow)
		m_pEnvelopeShadow->advance_all(static_cast<u32>(m_nShadowSample));
	m_nShadowAnchorCycle = m_pH8->cycles();
	__atomic_store_n(&m_nPublishedCycles, m_pH8->cycles(), __ATOMIC_RELEASE);
	// Pi-side RAM dump, post-step (H8TRACE §7): the firmware has
	// processed the bytes queued above (a B3 note-on's flag-set,
	// a B3 note-off's scan, or the panic), so the snapshot is the
	// flag state after. The periodic fallback (5 s after the first
	// note-on) is decided here too, so a periodic request set in
	// this block is taken in this block.
	if (CMU50Trace::Get().IsRamDumpEnabled() && m_bRamDumpSeenNote &&
	    m_nRamDumpPeriodicCount < 32)
	{
		const u64 nNowUs = CTimer::Get()->GetClockTicks();
		if (m_nRamDumpLastPeriodicUs == 0)
			m_nRamDumpLastPeriodicUs = nNowUs;
		else if (nNowUs - m_nRamDumpLastPeriodicUs >= 5000000ULL)
		{
			m_nRamDumpLastPeriodicUs = nNowUs;
			++m_nRamDumpPeriodicCount;
			m_nRamDumpPostReason = static_cast<u8>(m_nRamDumpPostReason |
			                                       CMU50Trace::RamDumpPeriodic);
		}
	}
	if (m_nRamDumpPostReason != 0)
	{
		TakeRamDump(m_nRamDumpPostReason);
		m_nRamDumpPostReason = 0;
	}
	// Pi-side trace (HOSTREPRO §5): the H8 SCI queue depth at each
	// AdvanceH8, and the stuck-voice scan -- a voice still sounding
	// 5 s after its release write is a hang. Audio thread only; the
	// whole block is skipped unless the trace is enabled.
	if (CMU50Trace::Get().IsEnabled() && m_pH8)
	{
		CMU50Trace::Get().LogSciDepth(m_pH8->MidiQueueDepth());
		if (!m_bH8Halted)
		{
			const u64 nNow = m_pH8->cycles();
			for (int nChan = 0; nChan < 32; ++nChan)
			{
				TVoiceOverlay& Overlay = m_VoiceOverlay[nChan];
				if (Overlay.bStuckReported || Overlay.nKeyOnSeq == 0)
					continue;
				// Snapshot envelope byte (slot 1), raw read: a
				// single byte is single-copy atomic on ARM; it may
				// be one block stale, which is irrelevant against
				// a 5 s threshold. The byte is (mode << 6) |
				// (level >> 6), level an attenuation (0 = loudest,
				// 0xfff = silent): 0x3f is the attack-start state
				// (mode ATTACK, level at max -- silent for now,
				// about to sound) and 0xff is a voice properly
				// decayed to silence (mode DECAY_DONE, level at
				// max). Only the level bits say whether the voice
				// is audible: level < 0x800 (bits < 0x20) is
				// sounding. The old `nEnv != 0x3f` test flagged
				// every properly silenced voice as stuck (the
				// Dec 25 Pi run's stuck=61 was mostly 0xff).
				const u8 nEnv = m_StateSnapVoice[nChan][1];
				if ((nEnv & 0x3f) >= 0x20)
					continue;
				if (Overlay.bReleased)
				{
					// Released: still sounding 5 s after the
					// release write is a hang.
					if (nNow < Overlay.nReleaseCycle)
						continue;
					if (nNow - Overlay.nReleaseCycle < CMU50Trace::StuckThresholdCycles)
						continue;
					Overlay.bStuckReported = true;
					CMU50Trace::Get().LogStuckVoice(nNow, static_cast<u8>(nChan),
					                                  nEnv, Overlay.nReleaseCycle,
					                                  CMU50Trace::StuckReleased);
				}
				else
				{
					// Never released: keyed on 5 s ago and still
					// audible -- the release never arrived (a
					// note-off lost before the firmware, or the
					// firmware never issued the release write).
					// The old detector missed these entirely (it
					// skipped !bReleased). E1M1's longest note
					// is 0.80 s, so 5 s has a wide margin
					// against a legitimately held note.
					if (nNow < Overlay.nKeyOnCycle)
						continue;
					if (nNow - Overlay.nKeyOnCycle < CMU50Trace::StuckThresholdCycles)
						continue;
					Overlay.bStuckReported = true;
					CMU50Trace::Get().LogStuckVoice(nNow, static_cast<u8>(nChan),
					                                  nEnv, 0,
					                                  CMU50Trace::StuckOrphaned);
				}
			}
		}
	}
	// Note-on/note-off pair log: expire pending ONs/OFFs whose
	// window passed and scan for released voices that decayed to
	// silence. Audio thread only; gated by the pairs flag (the
	// stuck-voice scan above is gated by the trace flag instead --
	// the two are independent).
	if (CMU50Trace::Get().IsPairsEnabled() && m_pH8)
		PairAdvance(m_pH8->cycles());
}

void CMU50Synth::QueueMIDIMessageBytes(u8 nStatus, u8 nData1, u8 nData2)
{
	// Byte-length rules mirror Nuked: the emulated UART parses the
	// stream like the real hardware, so an extra data byte would
	// corrupt the following message.
	u8 Bytes[3] = { nStatus, nData1, nData2 };
	size_t nBytes;
	if (nStatus < 0xF0)
		nBytes = ((nStatus & 0xE0) == 0xC0) ? 2 : 3;
	else if (nStatus == 0xF1 || nStatus == 0xF3)
		nBytes = 2;
	else if (nStatus == 0xF2)
		nBytes = 3;
	else
		nBytes = 1;

	for (size_t i = 0; i < nBytes; ++i)
		if (m_pH8->queue_midi_byte(Bytes[i]))
			++m_nDiagMidiQueued;
		else
			// Pi-side trace: a byte dropped at the H8 SCI queue.
			CMU50Trace::Get().LogSciOverrun();
}

// Front end: the real Yamaha firmware on the H8 CPU port. Channel and
// system messages are queued byte-by-byte into SCI1 RX; the firmware's
// own MIDI parser consumes them, exactly as on hardware. The H8 line
// driver sends queued bytes at 31250 baud whenever the line is idle,
// and the SCI only samples them once the firmware enables RX, so MIDI
// sent while the firmware is still booting is dropped, as on hardware.
// Note: the H8 MIDI queue is 4096 bytes and drops on overrun, so a
// single SysEx longer than that truncates (short control SysExes,
// including XG/GM resets, are unaffected). The SCI receiver has a
// 256-byte RX FIFO behind the RDR, so a dense SysEx burst is not
// lost to RDR overrun while the firmware drains it.
void CMU50Synth::HandleMIDIShortMessage(u32 nMessage)
{
	const u8 nStatus = nMessage & 0xFF;
	const u8 nData1  = (nMessage >> 8) & 0xFF;
	const u8 nData2  = (nMessage >> 16) & 0xFF;

	if (!m_pH8)
		return;

	// System Reset (0xFF): forward the byte to the firmware parser
	// like any other message, instead of rebooting the H8 host-side.
	// The firmware owns the reset semantics — the MIDI spec defines
	// System Reset as a parameter reset (voices off, controllers
	// reset), not a reboot — and a host-side m_pH8->reset() here
	// silences the synth for ~8 s on every stray 0xFF: DOSMID sends
	// the illegal CC110=255 value raw, so every Descent 2 song
	// opened with an ~8 s hole. Clear the held-note tracking to
	// match the firmware's voices-off, then fall through: the
	// message is staged for the audio thread (see below).
	if (nStatus == 0xFF)
	{
		m_nHeldNotes = 0;
		m_bSustain = false;
		m_bSustainedNotes = false;
	}

	// Always stage the message; the audio thread drains it at the
	// next AdvanceH8 (note tracking + monitor update happen there).
	// No m_Lock: the MIDI thread never touches H8 state.
	// (Direct queueing under m_Lock used to race the audio
	// thread's unlocked queue read during SysEx bursts.)
	const TMidiStage Stage{ 1, nStatus, nData1, nData2 };
	if (!m_MidiStage.TryPush(Stage))
		__atomic_add_fetch(&m_nStageDrops, 1, __ATOMIC_RELAXED);
}

void CMU50Synth::HandleMIDISysExMessage(const u8* pData, size_t nSize)
{
	if (!m_pH8 || !pData || nSize == 0)
		return;

	// The firmware expects the complete message including the leading
	// 0xF0 and trailing 0xF7, and parses the stream itself.
	// Always stage byte by byte; the audio thread drains them in
	// order. No m_Lock (see HandleMIDIShortMessage).
	for (size_t i = 0; i < nSize; ++i)
	{
		const TMidiStage Stage{ 0, pData[i], 0, 0 };
		if (!m_MidiStage.TryPush(Stage))
			__atomic_add_fetch(&m_nStageDrops, 1, __ATOMIC_RELAXED);
	}
}

bool CMU50Synth::IsActive()
{
	if (!m_pH8 || !m_pSynth)
		return false;

	// Nuked pattern: audible output within the last 0.5 s of native
	// frames, or a note held / held by the sustain pedal. Counters
	// are read without the lock, as in Nuked (benign races).
	return (m_nWrittenNativeFrames - m_nLastActiveNativeFrame) < (44100 / 2)
	    || m_nHeldNotes > 0 || m_bSustainedNotes;
}

void CMU50Synth::AllSoundOff()
{
	if (m_pH8)
	{
		// Always stage the control entry; the drain queues CC 120
		// (All Sound Off) and CC 123 (All Notes Off) on every
		// channel, clears note tracking, and resets the monitor,
		// all on the audio thread. No m_Lock (see
		// HandleMIDIShortMessage). The H8 and register core
		// are NOT reset here: the firmware owns the voice state.
		const TMidiStage Stage{ 2, 0, 0, 0 };
		if (!m_MidiStage.TryPush(Stage))
			__atomic_add_fetch(&m_nStageDrops, 1, __ATOMIC_RELAXED);
	}

	// Sounding-note tracking (see IsActive): an All Sound Off
	// clears every held/sustained note. With an H8 the drain does
	// this (audio thread); doing it here would race the drain.
	// (Without an H8 there is no drain, so clear directly.)
	if (!m_pH8)
	{
		m_nHeldNotes      = 0;
		m_bSustain        = false;
		m_bSustainedNotes = false;
	}

	// Reset MIDI monitor. With an H8 the drain does this.
	if (!m_pH8)
		CSynthBase::AllSoundOff();
}

void CMU50Synth::SetMasterVolume(u8 nVolume)
{
	m_nVolume = nVolume;
	// libmu50 has no volume API: volume is applied as a scale factor
	// in RenderResampled(), together with the per-engine gain.
	// Only the target is stored here; ResamplePulledBlock ramps the
	// applied volume toward it (see NextVolumeScale()).
}

float CMU50Synth::NextVolumeScale()
{
	const float fScale = m_nGain * m_fVolumeApplied;
	if (m_nVolumeRampFrames > 0)
	{
		m_fVolumeApplied += m_fVolumeRampStep;
		if (--m_nVolumeRampFrames == 0)
			m_fVolumeApplied = m_fVolumeRampTarget;
	}
	return fScale;
}

void CMU50Synth::ResetVolumeRamp()
{
	// Fade-in on synth switch: start from silence so the next
	// Render ramps up to the target instead of starting at full
	// volume mid-signal. Called by SwitchSynth before this synth
	// becomes current, so the audio thread is not rendering it yet.
	// (The audio thread does not hold m_Lock during Render, but
	// the park in SplitDeactivate + the not-yet-current state make
	// this safe.)
	m_fVolumeApplied = 0.0f;
	m_fVolumeRampTarget = -1.0f;
	m_nVolumeRampFrames = 0;
}

// Resample one pulled native block (see the header). Shared by
// the split render loop (RenderResampled + ResamplePendingFront),
// so the math cannot drift apart.
double CMU50Synth::ResamplePulledBlock(float* pOutBuffer, size_t nOutDone,
                                       size_t nBlockOut, double dBlockStart,
                                       size_t nNativeRender)
{
	const double dRatio = m_dResampleRatio;
	// Volume ramp: if the target moved (SetMasterVolume, or a
	// ResetVolumeRamp() fade-in from a synth switch), (re)start a
	// linear ramp from the currently applied volume over
	// VolumeRampFrames. NextVolumeScale() advances it once per
	// output frame below.
	const float fVolumeTarget = static_cast<float>(m_nVolume) / 100.0f;
	if (fVolumeTarget != m_fVolumeRampTarget)
	{
		m_fVolumeRampTarget = fVolumeTarget;
		m_nVolumeRampFrames = VolumeRampFrames;
		m_fVolumeRampStep = (fVolumeTarget - m_fVolumeApplied) / static_cast<float>(VolumeRampFrames);
	}
	// Activity for IsActive(): any non-zero native sample in this
	// block marks the block's end as the last active frame. The
	// threshold is one 16-bit LSB on the 18-bit scale: rounding
	// residue of 1-3 DAC LSBs must not keep the synth "active"
	// forever and block power save.
	for (size_t i = 0; i < nNativeRender * 2; ++i)
	{
		const s32 nSample = m_NativeScratch[i];
		if (nSample > 4 || nSample < -4)
		{
			m_nLastActiveNativeFrame = m_nWrittenNativeFrames + nNativeRender;
			break;
		}
	}
	// Window peak of the native SWP output, before resampling
	// and before gain: proves whether the SWP renders non-zero
	// audio independent of the resampler and volume scale.
	// Observe-only: this scan reads m_NativeScratch and changes
	// no audio state.
	for (size_t i = 0; i < nNativeRender * 2; ++i)
	{
		int nSample = m_NativeScratch[i];
		if (nSample < 0)
			nSample = -nSample;
		if (nSample > m_nDiagNativePeak)
			m_nDiagNativePeak = nSample;
	}
	m_nWrittenNativeFrames += nNativeRender;

	// Effective native frame k: primed blocks start with the two
	// carried frames, then the freshly rendered scratch frames;
	// the first block has no carried frames
	auto NativeFrame = [&](size_t nIndex) -> const s32*
	{
		if (m_bResamplePrimed)
		{
			if (nIndex < 2)
				return m_LeftoverSample[nIndex];
			return &m_NativeScratch[(nIndex - 2) * 2];
		}
		return &m_NativeScratch[nIndex * 2];
	};

	// Cubic's prev tap: the frame before nIndex. Primed blocks
	// take it from the carried prev frame; the first block has
	// no previous frame, so it duplicates frame 0 (Nuked's prime
	// behavior — at t = 0 the output is exactly frame 0 anyway).
	auto PrevFrame = [&](size_t nIndex) -> const s32*
	{
		if (nIndex == 0)
			return m_bResamplePrimed ? m_PrevSample : NativeFrame(0);
		return NativeFrame(nIndex - 1);
	};

	if (m_Resampler == TMU50Resampler::Kaiser)
	{
		// 64-tap polyphase windowed-sinc FIR (kFir44k48kQ15, flat to
		// 20 kHz). Tap 0 is the frame 31 before the interpolation
		// point, tap 63 is 32 after it. Negative indices read the
		// carried history (m_FirHistory); the enlarged native-render
		// margin supplies the lookahead.
		//
		// GCC-only optimization (no NEON intrinsics): the build is
		// -O2 with no -ffast-math, and GCC does not auto-vectorize
		// this loop at -O2 (verified: the float form emits scalar
		// fmul/scvtf, 0 vector ops). So the loop is written for
		// cheap scalar code instead of relying on the vectorizer:
		//   - Exact rational phase (see below): the phase advances by
		//     exactly 44100/m_nResampleDen native frames per output,
		//     kept as an integer numerator with a carry -- no
		//     per-output double dPos/dFrac and no accumulating
		//     rounding error.
		//   - Integer FIR: Q15 coefficients (kFir44k48kQ15) and
		//     int64 accumulation. This drops the per-tap s32->float
		//     conversion and float multiply-add; each tap is one
		//     smull/madd + add. int64 is required: max |sum| is
		//     1.18e10 (sum|coeff_q15| = 90116 times the 18-bit
		//     full scale 131072), over the int32 limit.
		//   - One float multiply per output: the native-to-float
		//     scale and the gain are folded into fOutScale =
		//     fScale * kNativeToFloat / 32768 (the Q15 table
		//     carries one factor of 32768, the output scale the
		//     other, and kNativeToFloat carries the 18-bit scale
		//     plus the 2.5x make-up trim). Q15 quantization error
		//     is < 1 LSB per tap; per-phase DC gain stays within
		//     2e-4 of 1.0.
		auto FirFrame = [&](long nIdx) -> const s32*
		{
			if (nIdx < 0)
				return m_FirHistory[32 + nIdx];
			return NativeFrame(static_cast<size_t>(nIdx));
		};
		// Fast path: when all 64 taps lie in the scratch (the common
		// case -- only the first outputs of a block touch the carried
		// history), run a plain pointer loop. The per-tap lambda was
		// ~600 us/callback (diag-38 max_us over the 5.33 ms budget)
		// and made the FIR sound broken.
		const long nScratchBase = m_bResamplePrimed ? 2 : 0;
		// Exact rational phase: the native rate is 44100 and the output
		// rate is m_nResampleDen, so the phase advances by exactly
		// 44100/m_nResampleDen native frames per output. The fractional
		// position is kept as an integer numerator over m_nResampleDen
		// (0..den-1) with a carry into the native index -- no rounding
		// error accumulates, so the phase index always matches the
		// double form. (A fixed-point increment was tried first: the
		// rounded increment drifted 1 unit per 5 outputs and put the
		// phase 1 step low on ~20% of outputs, a 0.2% RMS output
		// difference. A u32 fraction with 32 bits has the same drift
		// whenever the exact position lands on a phase boundary,
		// which 44100/48000 does regularly.) The numerator 44100 is
		// below the denominator (44.1k -> 48k), so one subtract per
		// output suffices for the carry. nPhase is one integer
		// division per output (~4 us per block, negligible).
		const u32 nNum = 44100, nDen = m_nResampleDen;
		size_t nIndex = static_cast<size_t>(dBlockStart);
		u32 nFracNum = static_cast<u32>((dBlockStart - static_cast<double>(nIndex)) * static_cast<double>(nDen) + 0.5);
		if (nFracNum >= nDen)
			nFracNum = nDen - 1;
		for (size_t i = 0; i < nBlockOut; ++i)
		{
			const unsigned nPhase = static_cast<unsigned>((static_cast<u64>(nFracNum) * 256) / nDen);
			const int16_t* pCoeff = kFir44k48kQ15[nPhase];
			const long nBase = static_cast<long>(nIndex) - 31;
			int64_t nLeft = 0, nRight = 0;
			if (nBase >= nScratchBase)
			{
				const s32* pS = &m_NativeScratch[(static_cast<size_t>(nBase - nScratchBase)) * 2];
				for (size_t t = 0; t < 64; ++t)
				{
					nLeft  += static_cast<int64_t>(pCoeff[t]) * pS[t * 2];
					nRight += static_cast<int64_t>(pCoeff[t]) * pS[t * 2 + 1];
				}
			}
			else
			{
				for (size_t t = 0; t < 64; ++t)
				{
					const s32* pF = FirFrame(nBase + static_cast<long>(t));
					nLeft  += static_cast<int64_t>(pCoeff[t]) * pF[0];
					nRight += static_cast<int64_t>(pCoeff[t]) * pF[1];
				}
			}
			// Per-frame volume scale (advances the ramp); the Q15
			// output scale folds in the native-to-float scale
			// (18-bit full scale + 2.5x trim, see kNativeToFloat).
			const float fOutScale = NextVolumeScale() * (kNativeToFloat / 32768.0f);
			pOutBuffer[(nOutDone + i) * 2]     = static_cast<float>(nLeft) * fOutScale;
			pOutBuffer[(nOutDone + i) * 2 + 1] = static_cast<float>(nRight) * fOutScale;
			nFracNum += nNum;
			if (nFracNum >= nDen)
			{
				nFracNum -= nDen;
				++nIndex;
			}
		}
	}
	else
	{
		for (size_t i = 0; i < nBlockOut; ++i)
		{
			const double dPos = dBlockStart + static_cast<double>(i) * dRatio;
			const size_t nIndex = static_cast<size_t>(dPos);
			const double dFrac  = dPos - static_cast<double>(nIndex);
			const s32* pFrameM1 = PrevFrame(nIndex);
			const s32* pFrame0 = NativeFrame(nIndex);
			const s32* pFrame1 = NativeFrame(nIndex + 1);
			const s32* pFrame2 = NativeFrame(nIndex + 2);
			// Catmull-Rom weights (identical to Nuked's cubic)
			const float t = static_cast<float>(dFrac);
			const float t2 = t * t;
			const float t3 = t2 * t;
			const float w0 = -0.5f * t + t2 - 0.5f * t3;
			const float w1 = 1.0f - 2.5f * t2 + 1.5f * t3;
			const float w2 = 0.5f * t + 2.0f * t2 - 1.5f * t3;
			const float w3 = -0.5f * t2 + 0.5f * t3;
			// 18-bit native frames to float, with the 2.5x make-up
			// trim (see kNativeToFloat).
			const float fLeft  = (w0 * pFrameM1[0] + w1 * pFrame0[0] + w2 * pFrame1[0] + w3 * pFrame2[0]) * kNativeToFloat;
			const float fRight = (w0 * pFrameM1[1] + w1 * pFrame0[1] + w2 * pFrame1[1] + w3 * pFrame2[1]) * kNativeToFloat;
			const float fScale = NextVolumeScale();
			pOutBuffer[(nOutDone + i) * 2]     = fLeft * fScale;
			pOutBuffer[(nOutDone + i) * 2 + 1] = fRight * fScale;
		}
	}

	// Carry three frames into the next block: the frame before
	// the boundary (cubic's prev tap) plus the pair straddling
	// it. The prev frame is read first: for small nConsumed it
	// comes from the current leftover pair, which the lines
	// below overwrite.
	const double dEndPos = dBlockStart + static_cast<double>(nBlockOut) * dRatio;
	const size_t nConsumed = static_cast<size_t>(dEndPos);
	const s32* pPrev = NativeFrame(nConsumed > 0 ? nConsumed - 1 : 0);
	const s32 nPrev0 = pPrev[0];
	const s32 nPrev1 = pPrev[1];
	const s32* pLeftover0 = NativeFrame(nConsumed);
	const s32* pLeftover1 = NativeFrame(nConsumed + 1);
	m_PrevSample[0] = nPrev0;
	m_PrevSample[1] = nPrev1;
	m_LeftoverSample[0][0] = pLeftover0[0];
	m_LeftoverSample[0][1] = pLeftover0[1];
	m_LeftoverSample[1][0] = pLeftover1[0];
	m_LeftoverSample[1][1] = pLeftover1[1];
	m_bResamplePrimed = true;
	// Kaiser FIR history: carry the 32 frames before the next
	// block's boundary (effective index nConsumed) so the FIR's
	// negative taps read real audio. Missing frames (first block)
	// stay silence.
	if (m_Resampler == TMU50Resampler::Kaiser)
	{
		for (size_t j = 0; j < 32; ++j)
		{
			long nIdx = static_cast<long>(nConsumed) - 32 + static_cast<long>(j);
			if (nIdx >= 0)
			{
				const s32* pF = NativeFrame(static_cast<size_t>(nIdx));
				m_FirHistory[j][0] = pF[0];
				m_FirHistory[j][1] = pF[1];
			}
			else
			{
				m_FirHistory[j][0] = 0;
				m_FirHistory[j][1] = 0;
			}
		}
	}
	return dEndPos - static_cast<double>(nConsumed);

}

template <class RenderChunkFn>
size_t CMU50Synth::RenderSegments(size_t nFrames, u64 nStartCycle, u64 nCycles,
                                  size_t nFifoSnap, RenderChunkFn&& RenderChunk)
{
	// Stale-snapshot guard (review round 2, issue 2): the same
	// hazard as DrainWEventsUpTo -- if the out-index already passed
	// this block's snapshot (the idle drain ran after it was
	// published), the per-iteration OutIndex() != nFifoSnap check
	// below would wrap the whole ring and treat later blocks'
	// writes as this block's. Clamp the snapshot to the current
	// out-index so the block renders with no writes (they were
	// already applied, early, by the idle drain). A snapshot that
	// is still ahead is untouched: consumption only moves the
	// out-index toward it, so the entry check stays valid.
	if (!FifoSnapAhead(nFifoSnap))
		nFifoSnap = m_WEventFifo.OutIndex();
	size_t nDone = 0;
	while (nDone < nFrames)
	{
		// Next event belonging to this block, if any.
		TWEvent Event{};
		bool bHasEvent = false;
		size_t nOff = nFrames;
		if (m_WEventFifo.OutIndex() != nFifoSnap &&
		    m_WEventFifo.TryPeek(Event))
		{
			bHasEvent = true;
			nOff = EventFrameOffset(Event.nCycle, nStartCycle,
			                        nCycles, nFrames);
		}
		if (bHasEvent && nOff <= nDone)
		{
			// Event at (or before) the current frame: apply
			// now, with no zero-length segment (also covers an
			// out-of-order stamp).
			if (m_pSynth)
				m_pSynth->write_register(Event.nAddr, Event.nData);
			m_WEventFifo.Pop();
			continue;
		}
		const size_t nTarget = bHasEvent ? nOff : nFrames;
		const size_t nChunk = Utility::Min(nTarget - nDone,
		                                   Utility::Min(nFrames - nDone, kNativeScratchFrames));
		if (!RenderChunk(nDone, nChunk))
			return nDone;
		nDone += nChunk;
		if (bHasEvent && nDone == nOff)
		{
			if (m_pSynth)
				m_pSynth->write_register(Event.nAddr, Event.nData);
			m_WEventFifo.Pop();
		}
	}
	return nDone;
}

void CMU50Synth::RenderResampled(float* pOutBuffer, size_t nFrames)
{
	// Audio thread, no m_Lock. Lag-2 pipeline: each iteration
	// computes the next block from VIRTUAL resampler state
	// (dCarry/bPrimedVirt -- the real carry member is only written
	// back at the end, and the primed member only by
	// ResamplePulledBlock in resample order), advances the H8 and
	// publishes, then resamples the oldest pending block once two
	// are pending. The SWP thread therefore renders block N while
	// the audio thread advances block N+1: true overlap. At call
	// return every block is resampled and the ring is drained.
	__atomic_store_n(&m_bAudioBusy, true, __ATOMIC_RELEASE);
	const double dRatio = m_dResampleRatio;
	double dCarry = m_dResampleCarry;
	bool bPrimedVirt = m_bResamplePrimed;
	size_t nOutDone = 0;
	m_nPendingCount = 0;
	while (nOutDone < nFrames)
	{
		// Kaiser FIR needs 30 more native frames than the cubic
		// (32 lookahead taps vs the cubic's 2); the margin is
		// resampler-dependent so the cubic path is unchanged.
		const size_t nMargin = (m_Resampler == TMU50Resampler::Kaiser) ? 33 : 3;
		const size_t nMaxBlockOut = static_cast<size_t>((kNativeScratchFrames - nMargin) / dRatio);
		const size_t nBlockOut = Utility::Min(nFrames - nOutDone,
		                                      Utility::Max(static_cast<size_t>(1), nMaxBlockOut));
		double dBlockStart;
		size_t nNativeRender;
		if (bPrimedVirt)
		{
			dBlockStart   = dCarry;
			nNativeRender = static_cast<size_t>(dBlockStart + nBlockOut * dRatio) + 1 + (nMargin - 3);
		}
		else
		{
			dBlockStart   = 0.0;
			nNativeRender = static_cast<size_t>(nBlockOut * dRatio) + nMargin;
		}
		// Advance + publish (drains staging, steps H8, publishes).
		AdvanceH8(nNativeRender);
		m_Pending[m_nPendingCount].nBlockOut     = nBlockOut;
		m_Pending[m_nPendingCount].dBlockStart   = dBlockStart;
		m_Pending[m_nPendingCount].nNativeRender = nNativeRender;
		m_Pending[m_nPendingCount].nOutDone      = nOutDone;
		m_Pending[m_nPendingCount].nSeq          = m_nLastPublishedSeq;
		m_Pending[m_nPendingCount].bPublished   = m_bLastPublishOk;
		++m_nPendingCount;
		// Advance the virtual state analytically (identical formula
		// to ResamplePulledBlock's carry update).
		const double dEndPos = dBlockStart + static_cast<double>(nBlockOut) * dRatio;
		dCarry = dEndPos - static_cast<double>(static_cast<size_t>(dEndPos));
		bPrimedVirt = true;
		nOutDone += nBlockOut;
		if (m_nPendingCount == 2)
			ResamplePendingFront(pOutBuffer);
	}
	while (m_nPendingCount > 0)
		ResamplePendingFront(pOutBuffer);
	m_dResampleCarry = dCarry;
	__atomic_store_n(&m_bAudioBusy, false, __ATOMIC_RELEASE);
}

void CMU50Synth::ResamplePendingFront(float* pOutBuffer)
{
	const TPendingBlock Entry = m_Pending[0];
	// Wait for the SWP thread to enqueue this block's frames.
	// Enqueued counts only successfully enqueued frames, and
	// consumed is stable on this thread during the wait, so the
	// difference cannot overstate the ring fill: the wait succeeds
	// only when the frames are really there. Drops (counted at
	// enqueue) would fail the gate, not hang the wait -- and the
	// consumed count below tracks actual dequeues, so a short pull
	// cannot wedge the next block's wait either.
	// M3: the wait also breaks when the SWP worker parks mid-wait
	// (switch-away race, or 0xFF park before its audio-idle wait):
	// without this, a parked SWP would wedge the audio thread
	// forever. The abort records Entry.nSeq, so the SWP core skips
	// this block's remaining frames on unpark (see
	// EnqueueSwpFrame); the pull below then fills silence for the
	// missing frames and counts them as underruns -- a true
	// ring-empty-at-pull event, and the M3 forced-starvation test
	// exercises exactly this path (park, then Render).
	const bool bDiag = CDiagLog::Get().IsEnabled();
	size_t nGot = 0;
	if (!Entry.bPublished)
	{
		// Never published (publish skipped while parked): no
		// frames will ever arrive for this block, so waiting
		// would wedge. Fill silence + count, no wait. (No abort
		// record needed: the block was never queued, so the SWP
		// core has nothing to skip.)
		for (size_t i = 0; i < Entry.nNativeRender; ++i)
		{
			__atomic_add_fetch(&m_nUnderrunFrames, 1, __ATOMIC_RELAXED);
			m_NativeScratch[i * 2]     = 0;
			m_NativeScratch[i * 2 + 1] = 0;
		}
	}
	else
	{
		const u64 nWaitStartUs = bDiag ? CTimer::Get()->GetClockTicks() : 0;
		while (__atomic_load_n(&m_nRenderedEnqueued, __ATOMIC_ACQUIRE) -
		       __atomic_load_n(&m_nConsumed, __ATOMIC_ACQUIRE) < Entry.nNativeRender)
		{
			if (!__atomic_load_n(&m_bSwpActive, __ATOMIC_ACQUIRE))
			{
				__atomic_store_n(&m_nAbortSeq, Entry.nSeq, __ATOMIC_RELEASE);
				break;
			}
			mu50spsc::CpuRelax();
		}
		if (bDiag)
			m_nDiagWaitUs += CTimer::Get()->GetClockTicks() - nWaitStartUs;
		for (size_t i = 0; i < Entry.nNativeRender; ++i)
		{
			TNativeFrame Frame;
			if (m_NativeRing.Dequeue(Frame))
			{
				m_NativeScratch[i * 2]     = Frame.nLeft;
				m_NativeScratch[i * 2 + 1] = Frame.nRight;
				++nGot;
			}
			else
			{
				// Ring-empty at pull (park-abort shortfall, or the
				// defensive case the wait above was meant to exclude):
				// silence + count. This retires the hardcoded
				// underrun_frames=0 -- every silence insertion here
				// is a counted, real underrun.
				__atomic_add_fetch(&m_nUnderrunFrames, 1, __ATOMIC_RELAXED);
				m_NativeScratch[i * 2]     = 0;
				m_NativeScratch[i * 2 + 1] = 0;
			}
		}
	}
	__atomic_add_fetch(&m_nConsumed, nGot, __ATOMIC_RELAXED);
	// Resample in order (helper updates the frame carry state).
	// Its carry return is discarded: the loop's virtual carry was
	// already advanced analytically with the identical formula.
	ResamplePulledBlock(pOutBuffer, Entry.nOutDone, Entry.nBlockOut,
	                    Entry.dBlockStart, Entry.nNativeRender);
	m_Pending[0] = m_Pending[1];
	--m_nPendingCount;
}

void CMU50Synth::SetFilter0277(bool b0277)
{
	// Contract: call before the SWP thread starts; afterwards the
	// flag is read-only (thread-creation happens-before covers it).
	// Finding 3: keep the audio-side copy for the key-on overlay
	// filter formula, which must match the core's mode.
	m_bFilter0277 = b0277;
	if (m_pSynth)
		m_pSynth->set_filter_0277(b0277);
}

bool CMU50Synth::PCMTaskIteration()
{
	// Unconditional-call discipline: the worker loop calls this
	// every iteration; gating is inside. If the call itself were
	// gated on m_bSwpActive, the park ack below would never run
	// and ParkSwp would deadlock (the Nuked wedge).
	if (!m_pSynth)
		return false;
	if (!__atomic_load_n(&m_bSwpActive, __ATOMIC_ACQUIRE))
	{
		__atomic_store_n(&m_bSwpParkAck, true, __ATOMIC_RELEASE);
		// Parked: no Yield() here (it belongs to core 0; see
		// the Nuked PCMTaskIteration). The PCMTask loop idles
		// with wfe/sev instead; this iteration just reports
		// that it did no work.
		return false;
	}
	TPublishedBlock Block;
	if (!m_PublishedBlocks.TryPop(Block))
	{
		// Idle drain, restricted to real backpressure (Finding 2):
		// no published block, but the audio thread may be mid-block
		// with a full W FIFO (tiny-FIFO stress, or a pathological
		// block burst over 4095 writes). Draining here throws away
		// the drained writes' cycle stamps, so it is bounded two
		// ways. First, it only runs when the FIFO is actually
		// full (pending >= cap): the producer waits only at the
		// cap, so below it no drain is needed for liveness and
		// draining would only throw away timing. Second, it
		// drains only down to the half-cap level ("relieves at
		// half"): draining everything would also eat the current
		// (unpublished) block's later writes, landing them at
		// frame 0 instead of their stamped offsets -- and once
		// the out-index passes a later block's snapshot, that
		// block's post-render drain eats its writes early too.
		// The oldest writes are the ones the producer needs room
		// for, and their offsets are the smallest, so the timing
		// error is bounded to the head of the block. The producer
		// wakes this core with sev while it waits (see
		// OnH8SwpWrite), so the drain cannot be missed because
		// the worker is asleep in wfe.
		const size_t nPending = m_WEventFifo.PendingForConsumer();
		if (nPending >= m_nWEventFifoCap)
		{
			const size_t nDrain = nPending - m_nWEventFifoCap / 2;
			const size_t nSnap = (m_WEventFifo.OutIndex() + nDrain) &
			                     decltype(m_WEventFifo)::Mask;
			DrainWEventsUpTo(nSnap);
		}
		// No Yield() here (it belongs to core 0). The PCMTask
		// loop does the spin-then-wfe backoff; this iteration
		// just reports that it did no work.
		return false;
	}
	// Finding 2: shared segment loop (see RenderSegments) -- walk
	// the block in segments split at each write's frame offset
	// (from the block's cycle span) instead of draining the whole
	// block up front: two writes the firmware issued up to 5 ms
	// apart no longer land with zero samples between them, so a
	// damp-then-key-on pair in one block gets samples for the damp
	// to act. Writes stamped at/past the block end drain after
	// the loop.
	const u64 nSwpStartUs = CTimer::Get()->GetClockTicks();
	const size_t nDone = RenderSegments(
		Block.nFrames, Block.nStartCycle, Block.nCycles, Block.nFifoSnap,
		[this, &Block](size_t nSegDone, size_t nSegChunk) -> bool {
			(void) nSegDone; // renders into m_SwpScratch[0]
			const libmu50::Status RenderStatus =
				m_pSynth->render(&m_SwpScratch[0], nSegChunk);
			if (!RenderStatus)
				return false;
			for (size_t i = 0; i < nSegChunk; ++i)
			{
				const TNativeFrame Frame{ m_SwpScratch[i * 2], m_SwpScratch[i * 2 + 1] };
				EnqueueSwpFrame(Block.nSeq, Frame);
			}
			return true;
		});
	if (nDone < Block.nFrames)
	{
		// Should not happen after a successful Initialize();
		// fail safe: enqueue silence for the remainder.
		for (size_t i = nDone; i < Block.nFrames; ++i)
		{
			const TNativeFrame Frame{ 0, 0 };
			EnqueueSwpFrame(Block.nSeq, Frame);
		}
		// Drain this block's remaining events so SWP state
		// stays consistent (the old drain-all-up-front had
		// already applied them by this point).
		DrainWEventsUpTo(Block.nFifoSnap);
		__atomic_add_fetch(&m_nSwpRenderUs, CTimer::Get()->GetClockTicks() - nSwpStartUs, __ATOMIC_RELAXED);
		UpdateRingHighWater();
		return true;
	}
	// Writes stamped at or past the block end (offset == nFrames).
	DrainWEventsUpTo(Block.nFifoSnap);
	// Publish the SWP00 state snapshot for the split-mode 0x01 readback
	// (Claude review 2026-11-15): the state at the end of this block.
	// Seqlock write: odd seq = writing, even = stable. The audio thread
	// computes state_r from this snapshot in OnH8SwpRead.
	{
		libmu50::Synth::StateSnapshot Snap;
		m_pSynth->snapshot_state(Snap);
		__atomic_add_fetch(&m_nStateSeq, 1, __ATOMIC_RELAXED); // -> odd
		// RELEASE fence: the plain data stores below must not become
		// visible before the odd sequence number. On ARM (weak
		// ordering) a RELAXED bump alone does not order them, so a
		// reader could see the new seq with stale data. (Copilot
		// review on PR #12.)
		__atomic_thread_fence(__ATOMIC_RELEASE);
		for (int c = 0; c < 32; ++c)
			for (int s = 0; s < 5; ++s)
				m_StateSnapVoice[c][s] = Snap.voice[c][s];
		m_StateSnapCounter = Snap.sample_counter;
		// Finding 3: stamp the snapshot with the block it
		// reflects, so the 0x01 read can tell whether it
		// already includes a key-on (overlay comparison).
		m_nStateSnapBlockSeq = Block.nSeq;
		__atomic_add_fetch(&m_nStateSeq, 1, __ATOMIC_RELEASE); // -> even
	}
	__atomic_add_fetch(&m_nSwpRenderUs, CTimer::Get()->GetClockTicks() - nSwpStartUs, __ATOMIC_RELAXED);
	UpdateRingHighWater();
	return true;
}

bool CMU50Synth::EnqueueSwpFrame(u64 nSeq, const TNativeFrame& Frame)
{
	// Skip frames of blocks the audio thread aborted (parked
	// mid-wait): the audio thread already consumed silence for
	// them, so enqueuing their tail now would poison the next
	// block's pull (the counters are the sync mechanism, and a
	// skipped frame is never counted as enqueued).
	if (nSeq <= __atomic_load_n(&m_nAbortSeq, __ATOMIC_ACQUIRE))
		return false;
	if (m_NativeRing.Enqueue(Frame))
	{
		__atomic_add_fetch(&m_nRenderedEnqueued, 1, __ATOMIC_RELAXED);
		return true;
	}
	__atomic_add_fetch(&m_nRingDrops, 1, __ATOMIC_RELAXED);
	return false;
}

void CMU50Synth::UpdateRingHighWater()
{
	// SWP-thread only (single writer): sample the ring fill after
	// each rendered block; the max over the window is the split
	// line's max-lag figure. A concurrent UpdateLCD reset just
	// starts a fresh window (diag-grade).
	const u64 nFill = __atomic_load_n(&m_nRenderedEnqueued, __ATOMIC_ACQUIRE) -
	                  __atomic_load_n(&m_nConsumed, __ATOMIC_ACQUIRE);
	if (nFill > __atomic_load_n(&m_nRingHighWater, __ATOMIC_ACQUIRE))
		__atomic_store_n(&m_nRingHighWater, nFill, __ATOMIC_RELAXED);
}

bool CMU50Synth::ParkSwp()
{
	__atomic_store_n(&m_bSwpParkAck, false, __ATOMIC_RELEASE);
	__atomic_store_n(&m_bSwpActive, false, __ATOMIC_RELEASE);
	// Wake core 3 if it is sleeping in wfe: it must run one
	// PCMTaskIteration to take the parked branch and ack. Without
	// this sev, a sleeping core 3 never wakes -- the worker loop
	// idles in wfe when there is no work, it does not call
	// PCMTaskIteration continuously -- and the spin below runs to
	// its bound (same gap as Nuked StopSplitPCM; Claude review
	// 2026-11-16 round 3).
	WakeSwpCore();
	// The worker loop calls PCMTaskIteration on wake, so the ack
	// arrives within microseconds of the sev; the bound below is
	// a wedge guard, not a timing assumption. Park must be
	// called while the worker thread is running -- parking a joined
	// thread can never ack, and correctly times out.
	for (unsigned nSpins = 0; nSpins < 10000000U; ++nSpins)
	{
		if (__atomic_load_n(&m_bSwpParkAck, __ATOMIC_ACQUIRE))
			return true;
		// Re-send sev periodically: core 3 may have re-entered
		// wfe after the first sev (or read a stale flag).
		if ((nSpins & 1023U) == 0)
			WakeSwpCore();
		mu50spsc::CpuRelax();
	}
	return false;
}

void CMU50Synth::UnparkSwp()
{
	__atomic_store_n(&m_bSwpActive, true, __ATOMIC_RELEASE);
	// Wake core 3 if it is sleeping in wfe (it idles there
	// instead of Yield, which belongs to core 0).
	WakeSwpCore();
}

u64 CMU50Synth::GetWqFullWaits()
{
	return __atomic_load_n(&m_nWqFullWaits, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetRingDrops()
{
	return __atomic_load_n(&m_nRingDrops, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetBlockWaits()
{
	return __atomic_load_n(&m_nBlockWaits, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetStageDrops()
{
	return __atomic_load_n(&m_nStageDrops, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetPairPendingDropped()
{
	// Audio thread only (read after Render, never concurrent
	// with the audio thread in the host test).
	return m_nPairDropped;
}

u64 CMU50Synth::GetRenderedEnqueued()
{
	return __atomic_load_n(&m_nRenderedEnqueued, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetConsumed()
{
	return __atomic_load_n(&m_nConsumed, __ATOMIC_ACQUIRE);
}

u64 CMU50Synth::GetUnderrunFrames()
{
	return __atomic_load_n(&m_nUnderrunFrames, __ATOMIC_ACQUIRE);
}

void CMU50Synth::ResetResamplerState()
{
	// Zero every carried resampler field: the FIR history (32 native
	// stereo frames before the block boundary), the cubic prev /
	// leftover frames straddling it, the fractional carry, and the
	// primed flag (so the first block re-primes from silence rather
	// than interpolating from stale taps). m_Resampler itself is
	// stateless across blocks (its phase is recomputed from
	// m_dResampleCarry), so it needs no reset.
	memset(m_FirHistory, 0, sizeof(m_FirHistory));
	m_bResamplePrimed = false;
	m_dResampleCarry = 0.0;
	m_PrevSample[0] = 0;
	m_PrevSample[1] = 0;
	m_LeftoverSample[0][0] = 0;
	m_LeftoverSample[0][1] = 0;
	m_LeftoverSample[1][0] = 0;
	m_LeftoverSample[1][1] = 0;
}

void CMU50Synth::SplitActivate()
{
	if (!m_pSynth)
		return;
	// Review fix (round 4): do NOT reset the resampler state
	// here. SplitActivate runs on core 0 after m_pCurrentSynth
	// has been swapped, and ResetResamplerState() takes no lock,
	// so core 2 can be inside the resampler while its history
	// and carry are zeroed. Flag it instead; the audio thread
	// performs the reset at the top of its next Render, where it
	// owns the resampler state (see Render).
	__atomic_store_n(&m_bResamplerResetPending, true, __ATOMIC_RELEASE);
	UnparkSwp();
}

void CMU50Synth::SplitDeactivate()
{
	if (!m_pSynth)
		return;
	// Called on switch-from-MU50 (core 0, after m_pCurrentSynth
	// already moved: no NEW MU50 Render can start after this
	// call, only a pre-switch load can still be in flight). Park
	// first, then wait for the audio thread to leave Render: an
	// in-flight Render completes promptly because the park-abort
	// in ResamplePendingFront breaks its wait with silence
	// instead of wedging on a parked SWP core. On timeout, unpark
	// and proceed -- the worker stays live but idle-draining
	// (harmless: no MU50 blocks are published while another synth
	// plays), and the in-flight Render completes normally.
	if (!ParkSwp())
	{
		LOGWARN("MU50 split deactivate: SWP park timeout");
		return;
	}
	unsigned nSpins = 0;
	while (__atomic_load_n(&m_bAudioBusy, __ATOMIC_ACQUIRE) && nSpins < 10000000U)
	{
		mu50spsc::CpuRelax();
		++nSpins;
	}
	if (__atomic_load_n(&m_bAudioBusy, __ATOMIC_ACQUIRE))
	{
		LOGWARN("MU50 split deactivate: audio busy timeout, leaving SWP live");
		UnparkSwp();
	}
}

bool CMU50Synth::SplitQueuesQuiescent()
{
	return m_WEventFifo.EmptyForConsumer() &&
	       m_PublishedBlocks.EmptyForConsumer() &&
	       __atomic_load_n(&m_nRenderedEnqueued, __ATOMIC_ACQUIRE) ==
	           __atomic_load_n(&m_nConsumed, __ATOMIC_ACQUIRE);
}

void CMU50Synth::SetWEventFifoCapForTest(size_t nCap)
{
	m_nWEventFifoCap = nCap > 0 ? Utility::Min(nCap, kWEventFifoSize - 1) : 1;
}

size_t CMU50Synth::Render(float* pOutBuffer, size_t nFrames)
{
	if (!m_pSynth)
	{
		memset(pOutBuffer, 0, nFrames * 2 * sizeof(float));
		return nFrames;
	}

	// Pi-side trace (HOSTREPRO §5): the actual Render chunk size --
	// the Pi's real nFrames distribution, which the host's uniform
	// [128,512] model only guesses. No-op unless enabled.
	CMU50Trace::Get().LogChunk(nFrames);

	const bool bDiag = CDiagLog::Get().IsEnabled();
	const u64 nStartUs = bDiag ? CTimer::Get()->GetClockTicks() : 0;

	// m_Lock narrows to switch/park/diag only (see the header).
	// The audio thread owns H8 + resampler here; diag counters
	// are audio-thread-written and read by UpdateLCD between
	// Render calls, as in Nuked's lock-free pattern.
	if (bDiag)
	{
		if (m_nDiagWindowStartUs == 0)
			m_nDiagWindowStartUs = nStartUs;
		++m_nDiagCalls;
		m_nDiagOutputFrames += nFrames;
	}
	// Deferred resampler reset (review fix, round 4): SplitActivate
	// (core 0) flags it instead of resetting directly, because
	// core 2 can be inside the resampler when SplitActivate runs.
	// The audio thread owns the resampler state, so it performs
	// the reset here, at the top of its next Render, before any
	// resampling in this call. Clear the flag after the reset so a
	// second SplitActivate re-arms it.
	if (__atomic_load_n(&m_bResamplerResetPending, __ATOMIC_ACQUIRE))
	{
		ResetResamplerState();
		__atomic_store_n(&m_bResamplerResetPending, false, __ATOMIC_RELEASE);
	}
	RenderResampled(pOutBuffer, nFrames);
	if (bDiag)
	{
		const u64 nElapsedUs = CTimer::Get()->GetClockTicks() - nStartUs;
		m_nDiagTotalUs += nElapsedUs;
		if (nElapsedUs > m_nDiagMaxUs)
			m_nDiagMaxUs = nElapsedUs;
	}

	return nFrames;
}

size_t CMU50Synth::Render(s16* pOutBuffer, size_t nFrames)
{
	if (!m_pSynth)
	{
		memset(pOutBuffer, 0, nFrames * 2 * sizeof(s16));
		return nFrames;
	}

	const bool bDiag = CDiagLog::Get().IsEnabled();
	const u64 nStartUs = bDiag ? CTimer::Get()->GetClockTicks() : 0;

	// m_Lock narrows to switch/park/diag only (see the
	// float overload).
	if (bDiag)
	{
		if (m_nDiagWindowStartUs == 0)
			m_nDiagWindowStartUs = nStartUs;
		++m_nDiagCalls;
		m_nDiagOutputFrames += nFrames;
	}
	size_t nDone = 0;
	while (nDone < nFrames)
	{
		const size_t nBlock = Utility::Min(nFrames - nDone,
		                                   sizeof(m_FloatScratch) / sizeof(m_FloatScratch[0]) / 2);
		RenderResampled(m_FloatScratch, nBlock);
		for (size_t i = 0; i < nBlock; ++i)
		{
			pOutBuffer[(nDone + i) * 2]     = static_cast<s16>(Utility::Clamp(m_FloatScratch[i * 2], -1.0f, 1.0f) * 32767.0f);
			pOutBuffer[(nDone + i) * 2 + 1] = static_cast<s16>(Utility::Clamp(m_FloatScratch[i * 2 + 1], -1.0f, 1.0f) * 32767.0f);
		}
		nDone += nBlock;
	}
	if (bDiag)
	{
		const u64 nElapsedUs = CTimer::Get()->GetClockTicks() - nStartUs;
		m_nDiagTotalUs += nElapsedUs;
		if (nElapsedUs > m_nDiagMaxUs)
			m_nDiagMaxUs = nElapsedUs;
	}

	return nFrames;
}

void CMU50Synth::ReportStatus() const
{
	if (m_pUI)
		m_pUI->ShowSystemMessage("MU50");
}

void CMU50Synth::UpdateLCD(CLCD& LCD, unsigned int nTicks)
{
	const u8 nBarHeight = LCD.Height();
	float ChannelLevels[16], PeakLevels[16];
	m_MIDIMonitor.GetChannelLevels(nTicks, ChannelLevels, PeakLevels, 1 << 9);
	CUserInterface::DrawChannelLevels(LCD, nBarHeight, ChannelLevels, PeakLevels, 16, true);

	// Flush accumulated render timing statistics to the diagnostic
	// log (mirrors the Nuked window line). The stats copy happens
	// under m_Lock, but the log write itself happens after the lock
	// is released, so it never nests under m_Lock. M3: the window
	// line's underrun_frames is now the counted ring-empty pulls
	// (window delta of the cumulative atomic -- the hardcoded 0 is
	// gone); swp_us is the SWP core's render time delta, and
	// a third line carries the split counters.
	// halted sticks at 1 if the H8 ever stops on an illegal opcode
	// (cleared only by a system reset).
	CDiagLog& DiagLog = CDiagLog::Get();
	if (DiagLog.IsEnabled())
	{
		const u64 nNowUs = CTimer::Get()->GetClockTicks();

		m_Lock.Acquire();
		const bool bDue = m_nDiagCalls > 0 && m_nDiagWindowStartUs != 0 &&
			nNowUs - m_nDiagWindowStartUs >= static_cast<u64>(DiagLog.IntervalSeconds()) * 1000000ULL;
		u64 nWindowUs = 0, nCalls = 0, nTotalUs = 0, nMaxUs = 0;
		u64 nH8Us = 0, nSwpUs = 0, nH8Insns = 0, nOutputFrames = 0;
		u64 nMidiQueued = 0, nSciRead = 0, nSwpWrites = 0;
		u64 nWaitUs = 0, nUnderrunDelta = 0, nRingHw = 0;
		int nNativePeak = 0;
		if (bDue)
		{
			nWindowUs     = nNowUs - m_nDiagWindowStartUs;
			nCalls        = m_nDiagCalls;
			nTotalUs      = m_nDiagTotalUs;
			nMaxUs        = m_nDiagMaxUs;
			nH8Us         = m_nDiagH8Us;
			nSwpUs        = m_nDiagSwpUs;
			nH8Insns      = m_nDiagH8Insns;
			nOutputFrames = m_nDiagOutputFrames;
			nMidiQueued   = m_nDiagMidiQueued;
			nSciRead      = m_nDiagSciRead;
			nSwpWrites    = m_nDiagSwpWrites;
			nNativePeak   = m_nDiagNativePeak;
			nWaitUs       = m_nDiagWaitUs;
			// Split mode: SWP render time lives in the SWP
			// thread's cumulative atomic (m_nDiagSwpUs is never
			// written by the split Render path); report the
			// window delta, like the other windowed fields.
const u64 nSwpNow = __atomic_load_n(&m_nSwpRenderUs, __ATOMIC_ACQUIRE);
nSwpUs = nSwpNow - m_nDiagLastSwpRenderUs;
m_nDiagLastSwpRenderUs = nSwpNow;
			const u64 nUnderrunNow = __atomic_load_n(&m_nUnderrunFrames, __ATOMIC_ACQUIRE);
			nUnderrunDelta = nUnderrunNow - m_nDiagLastUnderrunFrames;
			m_nDiagLastUnderrunFrames = nUnderrunNow;
			nRingHw = __atomic_exchange_n(&m_nRingHighWater, 0, __ATOMIC_ACQ_REL);
			m_nDiagWindowStartUs = 0;
			m_nDiagCalls         = 0;
			m_nDiagTotalUs       = 0;
			m_nDiagMaxUs         = 0;
			m_nDiagH8Us          = 0;
			m_nDiagSwpUs         = 0;
			m_nDiagH8Insns       = 0;
			m_nDiagOutputFrames  = 0;
			m_nDiagMidiQueued    = 0;
			m_nDiagSciRead       = 0;
			m_nDiagSwpWrites     = 0;
			m_nDiagNativePeak    = 0;
			m_nDiagWaitUs        = 0;
		}
		const bool bHalted = m_bH8Halted;
		m_Lock.Release();

		if (bDue)
		{
			// pct: output frames written vs frames due in the window
			// at the engine output rate (real-time rate, as in Nuked).
			const u64 nAvgUs = nCalls > 0 ? nTotalUs / nCalls : 0;
			u64 nPct = 0;
			if (nWindowUs > 0 && m_nSampleRate > 0)
			{
				const u64 nDueFrames = nWindowUs * static_cast<u64>(m_nSampleRate) / 1000000ULL;
				if (nDueFrames > 0)
					nPct = nOutputFrames * 100 / nDueFrames;
			}
			DiagLog.LogLine("window synth=mu50 pct=%llu avg_us=%llu max_us=%llu h8_us=%llu swp_us=%llu h8_insn=%llu underrun_frames=%llu halted=%u",
			                static_cast<unsigned long long>(nPct),
			                static_cast<unsigned long long>(nAvgUs),
			                static_cast<unsigned long long>(nMaxUs),
			                static_cast<unsigned long long>(nH8Us),
			                static_cast<unsigned long long>(nSwpUs),
			                static_cast<unsigned long long>(nH8Insns),
			                static_cast<unsigned long long>(nUnderrunDelta),
			                static_cast<unsigned>(bHalted ? 1 : 0));
			// Second diag line (new counters only; the window line
			// above is unchanged): per-window MIDI bytes accepted
			// into the SCI1 queue, SCI1 RDR reads by the firmware,
			// SWP00 register writes, and the peak native SWP sample
			// before resampling/gain (18-bit DAC scale, full scale
			// 0x20000, since the s32 render path; pre-change logs
			// show the 16-bit scale, 4x smaller). Read against the window line,
			// it separates "MIDI never reaches the firmware"
			// (midi_queued=0) from "firmware reads nothing"
			// (sci_read=0) from "firmware writes no notes"
			// (swp_writes small) from "SWP renders silence"
			// (native_peak=0).
			DiagLog.LogLine("window synth=mu50 diag midi_queued=%llu sci_read=%llu swp_writes=%llu native_peak=%d",
			                static_cast<unsigned long long>(nMidiQueued),
			                static_cast<unsigned long long>(nSciRead),
			                static_cast<unsigned long long>(nSwpWrites),
			                static_cast<int>(nNativePeak));
			// Third diag line (M3): the split
			// counters (cumulative, never reset -- wq_full_waits
			// and ring_drops must stay 0 for the whole run),
			// current ring fill + per-window max lag in frames
			// (max fill observed at block-enqueue time), audio
			// wait time, and per-core duty cycles: audio_pct is
			// Render wall time minus SWP-wait spins over the
			// window (the H8 + resample load on core 2), swp_pct
			// is SWP render time over the window (core 3).
const u64 nRendered = GetRenderedEnqueued();
const u64 nConsumed = GetConsumed();
u64 nAudioPct = 0, nSwpPct = 0;
if (nWindowUs > 0)
{
	const u64 nBusy = nTotalUs > nWaitUs ? nTotalUs - nWaitUs : 0;
	nAudioPct = nBusy * 100 / nWindowUs;
	nSwpPct = nSwpUs * 100 / nWindowUs;
}
DiagLog.LogLine("window synth=mu50 split wq_full_waits=%llu ring_drops=%llu block_waits=%llu stage_drops=%llu rendered=%llu consumed=%llu quiescent=%u ring_fill=%llu max_lag_frames=%llu wait_us=%llu audio_pct=%llu swp_pct=%llu",
                static_cast<unsigned long long>(GetWqFullWaits()),
                static_cast<unsigned long long>(GetRingDrops()),
                static_cast<unsigned long long>(GetBlockWaits()),
                static_cast<unsigned long long>(GetStageDrops()),
                static_cast<unsigned long long>(nRendered),
                static_cast<unsigned long long>(nConsumed),
                static_cast<unsigned>(SplitQueuesQuiescent() ? 1 : 0),
                static_cast<unsigned long long>(nRendered - nConsumed),
                static_cast<unsigned long long>(nRingHw),
                static_cast<unsigned long long>(nWaitUs),
                static_cast<unsigned long long>(nAudioPct),
                static_cast<unsigned long long>(nSwpPct));
		}
	}
}

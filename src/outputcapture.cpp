
//
// outputcapture.cpp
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

#include "outputcapture.h"

#include <circle/logger.h>
#include <circle/timer.h>
#include <cstring>

#include "config.h"
#include "diaglog.h"

LOGMODULE("outputcapture");

COutputCapture& COutputCapture::Get()
{
	static COutputCapture s_Instance;
	return s_Instance;
}

COutputCapture::COutputCapture()
	: m_bEnabled(false),
	  m_nSampleRate(48000),
	  m_Lock(TASK_LEVEL),
	  m_nState(StateIdle),
	  m_nLastActivityUs(0),
	  m_nDroppedFrames(0),
	  m_nRecordedFrames(0),
	  m_nFileDataBytes(0),
	  m_bFileOpen(false),
	  m_pRing(nullptr),
	  m_nRingIn(0),
	  m_nRingOut(0)
{
}

void COutputCapture::Initialize()
{
	CConfig* pConfig = CConfig::Get();
	if (!pConfig || !pConfig->OutputCaptureEnabled)
		return;

	m_nSampleRate = static_cast<unsigned>(pConfig->AudioSampleRate);
	if (m_nSampleRate == 0)
		m_nSampleRate = 48000;

	// Heap allocation (NOT a static array): a ~1 MiB ring in .bss
	// would count against the kernel image size guard
	// (kernel8.elf _end < 0x480000). The heap is ~470 MB on the
	// Pi Zero 2 W, so this is a small fraction of it.
	m_pRing = new u8[RingBytes];
	if (m_pRing == nullptr)
	{
		LOGERR("Output capture: ring allocation failed");
		return;
	}

	m_bEnabled = true;
	CDiagLog::Get().LogLine("output capture enabled rate=%u ring_bytes=%u",
	                        m_nSampleRate,
	                        static_cast<unsigned>(RingBytes));
}

bool COutputCapture::IsRecording() const
{
	return __atomic_load_n(&m_nState, __ATOMIC_ACQUIRE) == StateRecording;
}

void COutputCapture::NoteActivity(bool bNoteOn)
{
	if (!m_bEnabled)
		return;

	// Activity timestamp first: the stop timer reads it, and the
	// state transitions below must not lose a note-on that
	// arrives while Drain is deciding to stop.
	const u64 nNowUs = CTimer::Get()->GetClockTicks();
	__atomic_store_n(&m_nLastActivityUs, nNowUs, __ATOMIC_RELEASE);

	if (!bNoteOn)
		return;

	// Start on the first note-on after idle; re-arm on a loop
	// restart (panic + note-ons inside the stop window). CAS so
	// two MIDI sources cannot both claim the transition, and so
	// a note-on landing during Finalizing is ignored (see the
	// header note): the next note-on starts a new capture.
	u32 nExpected = StateIdle;
	if (__atomic_compare_exchange_n(&m_nState, &nExpected, StateStartRequested,
	                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return;

	nExpected = StateStopRequested;
	__atomic_compare_exchange_n(&m_nState, &nExpected, StateRecording,
	                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

size_t COutputCapture::PushFrames(const float* pFrames, size_t nFrames, bool bReversedStereo)
{
	if (!m_bEnabled || pFrames == nullptr || nFrames == 0)
		return 0;

	// Atomic state load only -- the audio thread never takes a
	// lock and never touches SD. A push that lands while Drain
	// is finalizing (state Finalizing) is dropped: the file is
	// closing, and the frames are trailing silence after 5 s
	// idle in any case.
	if (__atomic_load_n(&m_nState, __ATOMIC_ACQUIRE) != StateRecording)
		return 0;

	// Convert in bounded blocks so the stack stays small
	// (256 frames = 1 KiB). A block that does not fit is dropped
	// whole, with the rest of the call: the ring is ~5 s and
	// Drain runs every UI iteration, so a full ring means the
	// consumer is wedged, and a partial write would misalign
	// the file's timeline. Drops are counted for the diag log.
	size_t nAccepted = 0;
	while (nAccepted < nFrames)
	{
		const size_t nBlock = nFrames - nAccepted < FramesPerChunk
		                      ? nFrames - nAccepted : FramesPerChunk;
		s16 Block[FramesPerChunk * 2];
		for (size_t i = 0; i < nBlock; ++i)
		{
			float fL = pFrames[(nAccepted + i) * 2];
			float fR = pFrames[(nAccepted + i) * 2 + 1];
			// Post-limiter floats are <= 0.99 by construction;
			// clamp anyway so a rogue float cannot wrap s16.
			if (fL > 1.0f)
				fL = 1.0f;
			else if (fL < -1.0f)
				fL = -1.0f;
			if (fR > 1.0f)
				fR = 1.0f;
			else if (fR < -1.0f)
				fR = -1.0f;
			const s16 nL = static_cast<s16>(fL * 32767.0f);
			const s16 nR = static_cast<s16>(fR * 32767.0f);
			if (bReversedStereo)
			{
				Block[i * 2] = nR;
				Block[i * 2 + 1] = nL;
			}
			else
			{
				Block[i * 2] = nL;
				Block[i * 2 + 1] = nR;
			}
		}
		if (!RingPush(reinterpret_cast<const u8*>(Block), nBlock * 4))
		{
			__atomic_add_fetch(&m_nDroppedFrames,
			                   static_cast<u64>(nFrames - nAccepted),
			                   __ATOMIC_RELAXED);
			break;
		}
		nAccepted += nBlock;
	}
	return nAccepted;
}

void COutputCapture::RequestStop()
{
	if (!m_bEnabled)
		return;

	// Recording -> StopRequested, or StartRequested -> StopRequested
	// (stop before the file even opened: Drain sees no file and
	// just returns to Idle). Finalizing/Idle are left alone.
	u32 nExpected = StateRecording;
	if (__atomic_compare_exchange_n(&m_nState, &nExpected, StateStopRequested,
	                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		return;

	nExpected = StateStartRequested;
	__atomic_compare_exchange_n(&m_nState, &nExpected, StateStopRequested,
	                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

u64 COutputCapture::GetDroppedFrames() const
{
	return __atomic_load_n(&m_nDroppedFrames, __ATOMIC_ACQUIRE);
}

u64 COutputCapture::GetRecordedFrames() const
{
	return __atomic_load_n(&m_nRecordedFrames, __ATOMIC_ACQUIRE);
}

void COutputCapture::BuildWavHeader(u8* pHeader, u32 nDataBytes)
{
	// 44-byte RIFF header, little-endian (ARM is LE, so the u32
	// stores land in file order). nDataBytes is patched on
	// finalize; at open it is 0.
	const u32 nByteRate = m_nSampleRate * 4;	// stereo s16
	const u32 nRiffSize = 36 + nDataBytes;
	memset(pHeader, 0, WavHeaderSize);
	memcpy(pHeader + 0, "RIFF", 4);
	memcpy(pHeader + 4, &nRiffSize, 4);
	memcpy(pHeader + 8, "WAVE", 4);
	memcpy(pHeader + 12, "fmt ", 4);
	const u32 nFmtSize = 16;
	memcpy(pHeader + 16, &nFmtSize, 4);
	const u16 nAudioFormat = 1;	// PCM
	memcpy(pHeader + 20, &nAudioFormat, 2);
	const u16 nChannels = 2;
	memcpy(pHeader + 22, &nChannels, 2);
	memcpy(pHeader + 24, &m_nSampleRate, 4);
	memcpy(pHeader + 28, &nByteRate, 4);
	const u16 nBlockAlign = 4;
	memcpy(pHeader + 32, &nBlockAlign, 2);
	const u16 nBitsPerSample = 16;
	memcpy(pHeader + 34, &nBitsPerSample, 2);
	memcpy(pHeader + 36, "data", 4);
	memcpy(pHeader + 40, &nDataBytes, 4);
}

bool COutputCapture::OpenFile()
{
	// Drain only (core 1). The file is created at each capture
	// start, overwriting any previous capture.
	if (f_open(&m_File, "SD:/mu50-capture.wav", FA_WRITE | FA_CREATE_ALWAYS) != FR_OK)
		return false;

	u8 Header[WavHeaderSize];
	BuildWavHeader(Header, 0);
	UINT nWritten = 0;
	if (f_write(&m_File, Header, WavHeaderSize, &nWritten) != FR_OK ||
	    nWritten != WavHeaderSize)
	{
		f_close(&m_File);
		return false;
	}

	m_nFileDataBytes = 0;
	// A new capture starts the recorded-frame count over; the
	// diag log reports per-file counts.
	__atomic_store_n(&m_nRecordedFrames, 0, __ATOMIC_RELEASE);
	m_bFileOpen = true;
	return true;
}

bool COutputCapture::FinalizeFile()
{
	// Drain only (core 1), after the ring has been drained to
	// empty. Patch the RIFF/data sizes for the bytes actually
	// written (even on the abort path, so a partial capture is
	// still a playable WAV), sync and close. Returns false on
	// any SD error.
	bool bOk = true;
	const u32 nDataBytes = static_cast<u32>(m_nFileDataBytes);
	const u32 nRiffSize = 36 + nDataBytes;
	UINT nWritten = 0;
	if (f_lseek(&m_File, 4) != FR_OK ||
	    f_write(&m_File, &nRiffSize, 4, &nWritten) != FR_OK || nWritten != 4)
		bOk = false;
	if (f_lseek(&m_File, 40) != FR_OK ||
	    f_write(&m_File, &nDataBytes, 4, &nWritten) != FR_OK || nWritten != 4)
		bOk = false;
	if (f_sync(&m_File) != FR_OK)
		bOk = false;
	if (f_close(&m_File) != FR_OK)
		bOk = false;
	m_bFileOpen = false;
	return bOk;
}

bool COutputCapture::RingPush(const u8* pData, size_t nBytes)
{
	// Producer only (audio thread). Byte-granular SPSC: payload
	// first (up to two memcpy parts across the wrap), then the
	// RELEASE store of the in-index. Never partially written:
	// the whole push is dropped when it does not fit.
	const u64 nIn = m_nRingIn;
	const u64 nOut = __atomic_load_n(&m_nRingOut, __ATOMIC_ACQUIRE);
	if (nBytes > RingBytes - (nIn - nOut))
		return false;

	const size_t nOff = static_cast<size_t>(nIn & (RingBytes - 1));
	const size_t nFirst = RingBytes - nOff < nBytes ? RingBytes - nOff : nBytes;
	memcpy(m_pRing + nOff, pData, nFirst);
	if (nFirst < nBytes)
		memcpy(m_pRing, pData + nFirst, nBytes - nFirst);
	__atomic_store_n(&m_nRingIn, nIn + nBytes, __ATOMIC_RELEASE);
	return true;
}

size_t COutputCapture::RingPop(u8* pOut, size_t nMaxBytes)
{
	// Consumer only (Drain, core 1). ACQUIRE-loads the in-index
	// before reading payload, then RELEASE-stores the out-index.
	const u64 nOut = m_nRingOut;
	const u64 nIn = __atomic_load_n(&m_nRingIn, __ATOMIC_ACQUIRE);
	size_t nAvail = static_cast<size_t>(nIn - nOut);
	if (nAvail > nMaxBytes)
		nAvail = nMaxBytes;
	// Frame-aligned: the ring only ever holds whole s16 stereo
	// frames (4 bytes), so round the pop down to a frame.
	nAvail &= ~(static_cast<size_t>(3));
	if (nAvail == 0)
		return 0;

	const size_t nOff = static_cast<size_t>(nOut & (RingBytes - 1));
	const size_t nFirst = RingBytes - nOff < nAvail ? RingBytes - nOff : nAvail;
	memcpy(pOut, m_pRing + nOff, nFirst);
	if (nFirst < nAvail)
		memcpy(pOut + nFirst, m_pRing, nAvail - nFirst);
	__atomic_store_n(&m_nRingOut, nOut + nAvail, __ATOMIC_RELEASE);
	return nAvail;
}

COutputCapture::TDrainOutcome COutputCapture::Drain(bool bQuiescent)
{
	TDrainOutcome Outcome{TDrainEvent::None, 0};
	if (!m_bEnabled)
		return Outcome;

	const u32 nState = __atomic_load_n(&m_nState, __ATOMIC_ACQUIRE);

	// Pending start: open the file on core 1 (the only core that
	// ever touches FatFs for this file), then enter Recording.
	// The audio thread can only push once the state is Recording,
	// so no frame can precede the open.
	if (nState == StateStartRequested)
	{
		m_Lock.Acquire();
		const bool bOpened = OpenFile();
		m_Lock.Release();
		if (!bOpened)
		{
			__atomic_store_n(&m_nState, StateIdle, __ATOMIC_RELEASE);
			CDiagLog::Get().LogLine("output capture open failed");
			Outcome.Event = TDrainEvent::Failed;
			return Outcome;
		}
		__atomic_store_n(&m_nState, StateRecording, __ATOMIC_RELEASE);
		CDiagLog::Get().LogLine("output capture started");
		Outcome.Event = TDrainEvent::Started;
		return Outcome;
	}

	// Idle stop: 5 s without MIDI activity AND the H8 quiescent.
	// Both conditions: the timer alone would truncate a long
	// release tail, and quiescence alone can read true transiently
	// between blocks during playback.
	if (nState == StateRecording)
	{
		const u64 nNowUs = CTimer::Get()->GetClockTicks();
		const u64 nLastUs = __atomic_load_n(&m_nLastActivityUs, __ATOMIC_ACQUIRE);
		if (bQuiescent && nNowUs - nLastUs >= IdleTimeoutUs)
		{
			u32 nExpected = StateRecording;
			__atomic_compare_exchange_n(&m_nState, &nExpected, StateStopRequested,
			                            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
		}
	}

	// Write path: drain up to one bounded batch per call so a
	// full ring cannot stall the UI task. The per-call cap is
	// 256 KiB against a 192 KiB/s production rate, so Drain
	// sustains the stream as long as it runs at ~1 Hz or faster.
	if (__atomic_load_n(&m_nState, __ATOMIC_ACQUIRE) == StateRecording)
	{
		u8 Buffer[8192];
		size_t nToWrite = DrainMaxBytesPerCall;
		bool bWriteError = false;
		while (nToWrite > 0)
		{
			const size_t nChunk = nToWrite < sizeof(Buffer) ? nToWrite : sizeof(Buffer);
			const size_t nPopped = RingPop(Buffer, nChunk);
			if (nPopped == 0)
				break;
			m_Lock.Acquire();
			UINT nWritten = 0;
			const FRESULT Result = f_write(&m_File, Buffer, static_cast<UINT>(nPopped), &nWritten);
			m_Lock.Release();
			if (Result != FR_OK || nWritten != nPopped)
			{
				bWriteError = true;
				break;
			}
			m_nFileDataBytes += nWritten;
			__atomic_add_fetch(&m_nRecordedFrames,
			                   static_cast<u64>(nWritten / 4),
			                   __ATOMIC_RELAXED);
			nToWrite -= nWritten;
		}
		if (bWriteError)
		{
			// Abort the capture: claim the finalize, patch the
			// sizes for what was written (playable partial WAV)
			// and close. Do not drain the ring further; the SD
			// write already failed once.
			u32 nExpected = StateRecording;
			if (__atomic_compare_exchange_n(&m_nState, &nExpected, StateFinalizing,
			                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			{
				m_Lock.Acquire();
				const bool bOk = FinalizeFile();
				m_Lock.Release();
				__atomic_store_n(&m_nState, StateIdle, __ATOMIC_RELEASE);
				CDiagLog::Get().LogLine("output capture write failed");
				Outcome.Event = TDrainEvent::Failed;
				(void) bOk;
			}
			return Outcome;
		}
		// f_sync per batch (the diag log's durability rule: the
		// card can be pulled at any time without losing more
		// than one drain batch).
		m_Lock.Acquire();
		if (f_sync(&m_File) != FR_OK)
		{
			m_Lock.Release();
			u32 nExpected = StateRecording;
			if (__atomic_compare_exchange_n(&m_nState, &nExpected, StateFinalizing,
			                                false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			{
				m_Lock.Acquire();
				const bool bOk = FinalizeFile();
				m_Lock.Release();
				__atomic_store_n(&m_nState, StateIdle, __ATOMIC_RELEASE);
				CDiagLog::Get().LogLine("output capture sync failed");
				Outcome.Event = TDrainEvent::Failed;
				(void) bOk;
			}
			return Outcome;
		}
		m_Lock.Release();
	}

	// Stop path: claim the finalize (a loop-restart note-on that
	// re-armed StopRequested -> Recording in the meantime makes
	// the CAS fail, and the capture correctly continues instead).
	// A stop requested before the file opened (StartRequested ->
	// StopRequested) has nothing to finalize: just go Idle.
	if (__atomic_load_n(&m_nState, __ATOMIC_ACQUIRE) == StateStopRequested)
	{
		u32 nExpected = StateStopRequested;
		if (!__atomic_compare_exchange_n(&m_nState, &nExpected, StateFinalizing,
		                                 false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
			return Outcome;	// re-armed: keep recording

		if (!m_bFileOpen)
		{
			__atomic_store_n(&m_nState, StateIdle, __ATOMIC_RELEASE);
			return Outcome;
		}

		// Drain the ring to empty (uncapped: at most the ~1 MiB
		// ring, a one-time cost at capture end), then patch the
		// header and close. The producer stopped pushing when
		// the state left Recording, so nothing more can arrive.
		u8 Buffer[8192];
		bool bWriteError = false;
		for (;;)
		{
			const size_t nPopped = RingPop(Buffer, sizeof(Buffer));
			if (nPopped == 0)
				break;
			m_Lock.Acquire();
			UINT nWritten = 0;
			const FRESULT Result = f_write(&m_File, Buffer, static_cast<UINT>(nPopped), &nWritten);
			m_Lock.Release();
			if (Result != FR_OK || nWritten != nPopped)
			{
				bWriteError = true;
				break;
			}
			m_nFileDataBytes += nWritten;
			__atomic_add_fetch(&m_nRecordedFrames,
			                   static_cast<u64>(nWritten / 4),
			                   __ATOMIC_RELAXED);
		}
		m_Lock.Acquire();
		const bool bOk = !bWriteError && FinalizeFile();
		m_Lock.Release();
		const u32 nSeconds = static_cast<u32>(
			__atomic_load_n(&m_nRecordedFrames, __ATOMIC_ACQUIRE) / m_nSampleRate);
		__atomic_store_n(&m_nState, StateIdle, __ATOMIC_RELEASE);
		if (bOk)
		{
			CDiagLog::Get().LogLine("output capture saved frames=%llu seconds=%u dropped=%llu",
			                        static_cast<unsigned long long>(
			                            __atomic_load_n(&m_nRecordedFrames, __ATOMIC_ACQUIRE)),
			                        nSeconds,
			                        static_cast<unsigned long long>(GetDroppedFrames()));
			Outcome.Event = TDrainEvent::Saved;
			Outcome.nSeconds = nSeconds;
		}
		else
		{
			CDiagLog::Get().LogLine("output capture finalize failed");
			Outcome.Event = TDrainEvent::Failed;
		}
		return Outcome;
	}

	return Outcome;
}

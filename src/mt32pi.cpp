//
// mt32pi.cpp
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

#include <circle/memory.h>
#include <circle/serial.h>
#include <circle/sound/hdmisoundbasedevice.h>
#include <circle/sound/i2ssoundbasedevice.h>
#include <circle/sound/pwmsoundbasedevice.h>
#include <circle/sched/scheduler.h>

#include <cstdarg>
#include <strings.h>

#include "diaglog.h"
#include "outputcapture.h"
#include "mu50trace.h"
#include "lcd/drivers/hd44780.h"
#include "lcd/drivers/ssd1306.h"
#include "lcd/ui.h"
#include "mt32pi.h"

#define MT32_PI_NAME "mt32-pi"
LOGMODULE(MT32_PI_NAME);
const char MT32PiFullName[] = MT32_PI_NAME " " MT32_PI_VERSION;

const char WLANFirmwarePath[] = "SD:firmware/";
const char WLANConfigFile[]   = "SD:wpa_supplicant.conf";

constexpr u32 LCDUpdatePeriodMillis                = 16;
constexpr u32 MisterUpdatePeriodMillis             = 50;
constexpr u32 LEDTimeoutMillis                     = 50;
constexpr u32 ActiveSenseTimeoutMillis             = 330;

constexpr float Sample24BitMax = (1 << 24 - 1) - 1;

enum class TCustomSysExCommand : u8
{
	Reboot                = 0x00,
	SwitchMT32ROMSet      = 0x01,
	SwitchSoundFont       = 0x02,
	SwitchSynth           = 0x03,
	SetMT32ReversedStereo = 0x04,
};

CMT32Pi* CMT32Pi::s_pThis = nullptr;

CMT32Pi::CMT32Pi(CI2CMaster* pI2CMaster, CSPIMaster* pSPIMaster, CInterruptSystem* pInterrupt, CGPIOManager* pGPIOManager, CSerialDevice* pSerialDevice, CUSBHCIDevice* pUSBHCI)
	: CMultiCoreSupport(CMemorySystem::Get()),
	  CMIDIParser(),

	  m_pConfig(CConfig::Get()),

	  m_pTimer(CTimer::Get()),
	  m_pActLED(CActLED::Get()),

	  m_pI2CMaster(pI2CMaster),
	  m_pSPIMaster(pSPIMaster),
	  m_pInterrupt(pInterrupt),
	  m_pGPIOManager(pGPIOManager),
	  m_pSerial(pSerialDevice),
	  m_pUSBHCI(pUSBHCI),
	  m_USBFileSystem{},
	  m_bUSBAvailable(false),

	  m_pNet(nullptr),
	  m_pNetDevice(nullptr),
	  m_WLAN(WLANFirmwarePath),
	  m_WPASupplicant(WLANConfigFile),
	  m_bNetworkReady(false),
	  m_pAppleMIDIParticipant(nullptr),
	  m_pUDPMIDIReceiver(nullptr),
	  m_pFTPDaemon(nullptr),

	  m_pLCD(nullptr),
	  m_nLCDUpdateTime(0),
#ifdef MONITOR_TEMPERATURE
	  m_nTempUpdateTime(0),
#endif

	  m_pControl(nullptr),
	  m_MisterControl(pI2CMaster, m_EventQueue),
	  m_nMisterUpdateTime(0),

	  m_bDeferredSoundFontSwitchFlag(false),
	  m_nDeferredSoundFontSwitchIndex(0),
	  m_nDeferredSoundFontSwitchTime(0),

	  m_bSerialMIDIAvailable(false),
	  m_bSerialMIDIEnabled(false),
	  m_pUSBMIDIDevice(nullptr),
	  m_pUSBSerialDevice(nullptr),
	  m_pUSBMassStorageDevice(nullptr),

	  m_bActiveSenseFlag(false),
	  m_nActiveSenseTime(0),

	  m_bRunning(true),
	  m_bUITaskDone(false),
	  m_nThrottleUpdateTicks(0),
	  m_bHW1Armed(false),
	  m_nHW1LastPressTicks(0),
	  m_bHW2Armed(false),
	  m_nHW2LastPressTicks(0),
	  m_bLEDOn(false),
	  m_nLEDOnTime(0),

	  m_pSound(nullptr),
	  m_pPisound(nullptr),

	  m_nMasterVolume(100),
	  m_pCurrentSynth(nullptr),
	  m_pMT32Synth(nullptr),
	  m_pSoundFontSynth(nullptr),
	  m_pEmuSCSynth(nullptr),
	  m_pNukedSC55Synth(nullptr),
	  m_pMU50Synth(nullptr)
{
	s_pThis = this;
}

CMT32Pi::~CMT32Pi()
{
}

bool CMT32Pi::Initialize(bool bSerialMIDIAvailable)
{
	m_bSerialMIDIAvailable = bSerialMIDIAvailable;
	m_bSerialMIDIEnabled = bSerialMIDIAvailable;

	switch (m_pConfig->LCDType)
	{
		case CConfig::TLCDType::HD44780FourBit:
			m_pLCD = new CHD44780FourBit(m_pConfig->LCDWidth, m_pConfig->LCDHeight);
			break;

		case CConfig::TLCDType::HD44780I2C:
			m_pLCD = new CHD44780I2C(m_pI2CMaster, m_pConfig->LCDI2CLCDAddress, m_pConfig->LCDWidth, m_pConfig->LCDHeight);
			break;

		case CConfig::TLCDType::SH1106I2C:
			m_pLCD = new CSH1106(m_pI2CMaster, m_pConfig->LCDI2CLCDAddress, m_pConfig->LCDWidth, m_pConfig->LCDHeight, m_pConfig->LCDRotation);
			break;

		case CConfig::TLCDType::SSD1306I2C:
			m_pLCD = new CSSD1306(m_pI2CMaster, m_pConfig->LCDI2CLCDAddress, m_pConfig->LCDWidth, m_pConfig->LCDHeight, m_pConfig->LCDRotation, m_pConfig->LCDMirror);
			break;

		default:
			break;
	}

	if (m_pLCD)
	{
		if (m_pLCD->Initialize())
		{
			CLogger::Get()->RegisterPanicHandler(PanicHandler);

			// Splash screen
			if (m_pLCD->GetType() == CLCD::TType::Graphical && !m_pConfig->SystemVerbose)
				m_pLCD->DrawImage(TImage::MT32PiLogo, true);
			else
			{
				const u8 nOffsetX = CUserInterface::CenterMessageOffset(*m_pLCD, MT32PiFullName);
				m_pLCD->Print(MT32PiFullName, nOffsetX, 0, false, true);
			}
		}
		else
		{
			LOGWARN("LCD init failed; invalid dimensions?");
			delete m_pLCD;
			m_pLCD = nullptr;
		}
	}

#if !defined(__aarch64__) || !defined(LEAVE_QEMU_ON_HALT)
	// The USB driver is not supported under 64-bit QEMU, so
	// the initialization must be skipped in this case, or an
	// exit happens here under 64-bit QEMU.
	LCDLog(TLCDLogType::Startup, "Init USB");
	if (m_pConfig->SystemUSB && m_pUSBHCI->Initialize())
	{
		m_bUSBAvailable = true;

		// Perform an initial Plug and Play update to initialize devices early
		UpdateUSB(true);
	}
#endif

	LCDLog(TLCDLogType::Startup, "Init Network");
	InitNetwork();

	// Check for Blokas Pisound, but only when not using 4-bit HD44780 (GPIO pin conflict)
	if (m_pConfig->LCDType != CConfig::TLCDType::HD44780FourBit)
	{
		m_pPisound = new CPisound(m_pSPIMaster, m_pGPIOManager, m_pConfig->AudioSampleRate);
		if (m_pPisound->Initialize())
		{
			LOGWARN("Blokas Pisound detected");
			m_pPisound->RegisterMIDIReceiveHandler(IRQMIDIReceiveHandler);
			m_bSerialMIDIEnabled = false;
		}
		else
		{
			delete m_pPisound;
			m_pPisound = nullptr;
		}
	}

	// Queue size of just one chunk
	unsigned int nQueueSize = m_pConfig->AudioChunkSize;
	TSoundFormat Format = TSoundFormat::SoundFormatSigned24;

	switch (m_pConfig->AudioOutputDevice)
	{
		case CConfig::TAudioOutputDevice::PWM:
			LCDLog(TLCDLogType::Startup, "Init audio (PWM)");
			m_pSound = new CPWMSoundBaseDevice(m_pInterrupt, m_pConfig->AudioSampleRate, m_pConfig->AudioChunkSize);
			break;

		case CConfig::TAudioOutputDevice::HDMI:
		{
			LCDLog(TLCDLogType::Startup, "Init audio (HDMI)");

			// Chunk size must be a multiple of 384
			const unsigned int nChunkSize = Utility::RoundToNearestMultiple(m_pConfig->AudioChunkSize, IEC958_SUBFRAMES_PER_BLOCK);
			nQueueSize = nChunkSize;

			m_pSound = new CHDMISoundBaseDevice(m_pInterrupt, m_pConfig->AudioSampleRate, nChunkSize);
			break;
		}

		case CConfig::TAudioOutputDevice::I2S:
		{
			LCDLog(TLCDLogType::Startup, "Init audio (I2S)");

			// Pisound provides clock
			const bool bSlave = m_pPisound != nullptr;

			// Don't probe if using Pisound
			CI2CMaster* const pI2CMaster = bSlave ? nullptr : m_pI2CMaster;

			m_pSound = new CI2SSoundBaseDevice(m_pInterrupt, m_pConfig->AudioSampleRate, m_pConfig->AudioChunkSize, bSlave, pI2CMaster);
			Format = TSoundFormat::SoundFormatSigned24_32;

			break;
		}
	}

	m_pSound->SetWriteFormat(Format);
	if (!m_pSound->AllocateQueueFrames(nQueueSize))
		LOGPANIC("Failed to allocate sound queue");

	LCDLog(TLCDLogType::Startup, "Init controls");
	if (m_pConfig->ControlScheme == CConfig::TControlScheme::SimpleButtons)
		m_pControl = new CControlSimpleButtons(m_EventQueue);
	else if (m_pConfig->ControlScheme == CConfig::TControlScheme::SimpleEncoder)
		m_pControl = new CControlSimpleEncoder(m_EventQueue, m_pConfig->ControlEncoderType, m_pConfig->ControlEncoderReversed);

	if (m_pControl && !m_pControl->Initialize())
	{
		LOGWARN("Control init failed");
		delete m_pControl;
		m_pControl = nullptr;
	}

	// Diagnostic log (no-op unless [diagnostics] enabled = on)
	CDiagLog::Get().Initialize();
	COutputCapture::Get().Initialize();
	CMU50Trace::Get().Initialize();
	CDiagLog::Get().LogLine("boot sample_rate=%u chunk_size=%u heap_free_low_kb=%u",
	                        m_pConfig->AudioSampleRate, m_pConfig->AudioChunkSize,
	                        static_cast<unsigned>(CMemorySystem::Get()->GetHeapFreeSpace(HEAP_LOW) / 1024));

	LCDLog(TLCDLogType::Startup, "Init mt32emu");
	InitMT32Synth();

	LCDLog(TLCDLogType::Startup, "Init FluidSynth");
	InitSoundFontSynth();

	LCDLog(TLCDLogType::Startup, "Init EmuSC");
	InitEmuSCSynth();

	LCDLog(TLCDLogType::Startup, "Init Nuked");
	InitNukedSC55Synth();

	LCDLog(TLCDLogType::Startup, "Init MU50");
	InitMU50Synth();

	// Set initial synthesizer
	if (m_pConfig->SystemDefaultSynth == CConfig::TSystemDefaultSynth::MT32)
		m_pCurrentSynth = m_pMT32Synth;
	else if (m_pConfig->SystemDefaultSynth == CConfig::TSystemDefaultSynth::SoundFont)
		m_pCurrentSynth = m_pSoundFontSynth;
	else if (m_pConfig->SystemDefaultSynth == CConfig::TSystemDefaultSynth::EmuSC)
		m_pCurrentSynth = m_pEmuSCSynth;
	else if (m_pConfig->SystemDefaultSynth == CConfig::TSystemDefaultSynth::NukedSC55)
		m_pCurrentSynth = m_pNukedSC55Synth;
	else if (m_pConfig->SystemDefaultSynth == CConfig::TSystemDefaultSynth::MU50)
		m_pCurrentSynth = m_pMU50Synth;

	if (!m_pCurrentSynth)
	{
		LOGERR("Preferred synth failed to initialize successfully");

		// Activate any working synth
		if (m_pMT32Synth)
			m_pCurrentSynth = m_pMT32Synth;
		else if (m_pSoundFontSynth)
			m_pCurrentSynth = m_pSoundFontSynth;
		else if (m_pEmuSCSynth)
			m_pCurrentSynth = m_pEmuSCSynth;
		else if (m_pNukedSC55Synth)
			m_pCurrentSynth = m_pNukedSC55Synth;
		else if (m_pMU50Synth)
			m_pCurrentSynth = m_pMU50Synth;
		else
		{
			LOGPANIC("No synths available; ROMs/SoundFonts not found");
			return false;
		}
	}

	if (m_pPisound)
		LOGNOTE("Using Pisound MIDI interface");
	else if (m_bSerialMIDIEnabled)
		LOGNOTE("Using serial MIDI interface");

	// Dual-core Nuked-SC55 split: run at maximum clock from boot.
	// Firmware boots the ARM at its minimum (~605 MHz) and Circle
	// leaves it there unless asked -- without this, the split runs
	// at ~60% clock (proven by the standalone test kernels). The
	// power-save path still drops to Low after the idle timeout
	// and Awaken() restores Maximum; the 1 s Update() cadence in
	// MainTask enforces the set speed against temperature.
	CCPUThrottle::Get()->SetSpeed(CPUSpeedMaximum);
	CCPUThrottle::Get()->DumpStatus();
	SetPowerSaveTimeout(m_pConfig->SystemPowerSaveTimeout);

	// Clear LCD
	if (m_pLCD)
		m_pLCD->Clear();

	// Start audio
	m_pSound->Start();

	// Start other cores
	if (!CMultiCoreSupport::Initialize())
		return false;

	return true;
}

bool CMT32Pi::InitNetwork()
{
	assert(m_pNet == nullptr);

	TNetDeviceType NetDeviceType = NetDeviceTypeUnknown;

	if (m_pConfig->NetworkMode == CConfig::TNetworkMode::WiFi)
	{
		LOGNOTE("Initializing Wi-Fi");

		if (m_WLAN.Initialize() && m_WPASupplicant.Initialize())
			NetDeviceType = NetDeviceTypeWLAN;
		else
			LOGERR("Failed to initialize Wi-Fi");
	}
	else if (m_pConfig->NetworkMode == CConfig::TNetworkMode::Ethernet)
	{
		LOGNOTE("Initializing Ethernet");
		NetDeviceType = NetDeviceTypeEthernet;
	}

	if (NetDeviceType != NetDeviceTypeUnknown)
	{
		if (m_pConfig->NetworkDHCP)
			m_pNet = new CNetSubSystem(0, 0, 0, 0, m_pConfig->NetworkHostname, NetDeviceType);
		else
			m_pNet = new CNetSubSystem(
				m_pConfig->NetworkIPAddress.Get(),
				m_pConfig->NetworkSubnetMask.Get(),
				m_pConfig->NetworkDefaultGateway.Get(),
				m_pConfig->NetworkDNSServer.Get(),
				m_pConfig->NetworkHostname,
				NetDeviceType
			);

		if (!m_pNet->Initialize(false))
		{
			LOGERR("Failed to initialize network subsystem");
			delete m_pNet;
			m_pNet = nullptr;
		}

		m_pNetDevice = CNetDevice::GetNetDevice(NetDeviceType);
	}

	return m_pNet != nullptr;
}

bool CMT32Pi::InitMT32Synth()
{
	assert(m_pMT32Synth == nullptr);

	m_pMT32Synth = new CMT32Synth(m_pConfig->AudioSampleRate, m_pConfig->MT32EmuGain, m_pConfig->MT32EmuReverbGain, m_pConfig->MT32EmuResamplerQuality);
	if (!m_pMT32Synth->Initialize())
	{
		LOGWARN("mt32emu init failed; no ROMs present?");
		delete m_pMT32Synth;
		m_pMT32Synth = nullptr;
		return false;
	}

	// Set initial MT-32 channel assignment from config
	if (m_pConfig->MT32EmuMIDIChannels == CMT32Synth::TMIDIChannels::Alternate)
		m_pMT32Synth->SetMIDIChannels(m_pConfig->MT32EmuMIDIChannels);

	// Set MT-32 reversed stereo option from config
	m_pMT32Synth->SetReversedStereo(m_pConfig->MT32EmuReversedStereo);

	m_pMT32Synth->SetUserInterface(&m_UserInterface);

	return true;
}

bool CMT32Pi::InitSoundFontSynth()
{
	assert(m_pSoundFontSynth == nullptr);

	m_pSoundFontSynth = new CSoundFontSynth(m_pConfig->AudioSampleRate);
	if (!m_pSoundFontSynth->Initialize())
	{
		LOGWARN("FluidSynth init failed; no SoundFonts present?");
		delete m_pSoundFontSynth;
		m_pSoundFontSynth = nullptr;
		return false;
	}

	m_pSoundFontSynth->SetUserInterface(&m_UserInterface);

	return true;
}

bool CMT32Pi::InitEmuSCSynth()
{
	assert(m_pEmuSCSynth == nullptr);

	m_pEmuSCSynth = new CEmuSCSynth(m_pConfig->AudioSampleRate, m_pConfig->EmuSCGain, m_pConfig->EmuSCSoundMap);
	if (!m_pEmuSCSynth->Initialize())
	{
		LOGWARN("EmuSC init failed; no SC-55 ROMs present?");
		delete m_pEmuSCSynth;
		m_pEmuSCSynth = nullptr;
		return false;
	}

	m_pEmuSCSynth->SetUserInterface(&m_UserInterface);

	return true;
}

bool CMT32Pi::InitMU50Synth()
{
	assert(m_pMU50Synth == nullptr);

	// [mu50] resampler: cubic (default), kaiser (64-tap polyphase
	// windowed-sinc FIR, flat to 20 kHz; case-insensitive, anything
	// else falls back to cubic).
	TMU50Resampler Resampler = TMU50Resampler::Cubic;
	if (strcasecmp(m_pConfig->MU50Resampler, "kaiser") == 0)
		Resampler = TMU50Resampler::Kaiser;

	// [mu50] filter: 0277 (default), head. "0277" selects the MAME
	// 0.277 filter behaviours in the SWP00 core (Route A hybrid):
	// a key-on with the filter-speed bit 7 set puts the cutoff
	// straight to its target (no muffled onset) with the sweep as a
	// hidden timer, and info_w caps the cutoff at 0x7c0 when the
	// resonance bits are below 4. "head" is the MAME HEAD behaviour.
	// Case-insensitive; anything else falls back to head.
	bool bFilter0277 = (strcasecmp(m_pConfig->MU50Filter, "0277") == 0);

	m_pMU50Synth = new CMU50Synth(m_pConfig->AudioSampleRate, m_pConfig->MU50Gain, Resampler);
	if (!m_pMU50Synth->Initialize())
	{
		LOGWARN("MU50 init failed; no complete MU50 wave ROM set present?");
		delete m_pMU50Synth;
		m_pMU50Synth = nullptr;
		return false;
	}

	// M4: MU50 always runs split on Pi (H8 on core 2, SWP on core
	// 3 via PCMTask); there is no single-core mode. m_bSwpActive
	// defaults true, so a boot-default MU50 needs no
	// SplitActivate; switch-to-MU50 unparks.
	m_pMU50Synth->SetFilter0277(bFilter0277);

	m_pMU50Synth->SetUserInterface(&m_UserInterface);

	return true;
}

bool CMT32Pi::InitNukedSC55Synth()
{
	assert(m_pNukedSC55Synth == nullptr);

		// [nuked] resampler: kaiser (default), cubic, linear
	// (case-insensitive; anything else falls back to kaiser).
	TNukedResampler Resampler = TNukedResampler::Kaiser;
	if (strcasecmp(m_pConfig->NukedResampler, "cubic") == 0)
		Resampler = TNukedResampler::Cubic;
	else if (strcasecmp(m_pConfig->NukedResampler, "linear") == 0)
		Resampler = TNukedResampler::Linear;

	// The Render deadline cap is one DMA block (chunk/2). The
	// chunk the sound device actually uses is the effective
	// one -- HDMI rounds it to a multiple of 384 first, so the
	// configured AudioChunkSize (256) would cap the deadline
	// at 128 frames against a real 192-frame block. The queue
	// size is the effective chunk, so pass that.
	const unsigned int nEffectiveChunkSize = m_pSound ? m_pSound->GetQueueSizeFrames()
	                                                  : m_pConfig->AudioChunkSize;
	m_pNukedSC55Synth = new CNukedSC55Synth(m_pConfig->AudioSampleRate, m_pConfig->NukedGain, m_pConfig->NukedOversampling, Resampler, nEffectiveChunkSize);
	if (!m_pNukedSC55Synth->Initialize())
	{
		LOGWARN("Nuked-SC55 init failed; no complete SC-55 ROM set present?");
		delete m_pNukedSC55Synth;
		m_pNukedSC55Synth = nullptr;
		return false;
	}

	m_pNukedSC55Synth->SetUserInterface(&m_UserInterface);

	return true;
}

void CMT32Pi::MainTask()
{
	CScheduler* const pScheduler = CScheduler::Get();

	LOGNOTE("Main task on Core 0 starting up");

	// SoundFont is the initial synth but its .sf2 is still
	// loading on Core 1: wait for it (bounded) so we never
	// activate an unloaded synth. For any other initial synth
	// this is skipped entirely -- the main loop starts at once.
	// WaitForLoad only waits for a load in progress; whether
	// the load succeeded is checked separately below. On load
	// failure (or a wait timeout), fall back to another working
	// synth, as in Initialize().
	if (m_pCurrentSynth == m_pSoundFontSynth)
	{
		m_pSoundFontSynth->WaitForLoad();
		if (!m_pSoundFontSynth->IsLoaded())
		{
			LOGERR("SoundFont failed to load; falling back to another synth");
			m_pCurrentSynth = nullptr;

			if (m_pMT32Synth)
				m_pCurrentSynth = m_pMT32Synth;
			else if (m_pEmuSCSynth)
				m_pCurrentSynth = m_pEmuSCSynth;
			else if (m_pNukedSC55Synth)
				m_pCurrentSynth = m_pNukedSC55Synth;
			else if (m_pMU50Synth)
				m_pCurrentSynth = m_pMU50Synth;
			else
			{
				LOGPANIC("No synths available; ROMs/SoundFonts not found");
				return;
			}
		}
	}

	Awaken();

	while (m_bRunning)
	{
		// Process MIDI data
		UpdateMIDI();

		// Process network packets
		UpdateNetwork();

		// Update controls
		if (m_pControl)
			m_pControl->Update();

		// Process events
		ProcessEventQueue();

		const unsigned int nTicks = m_pTimer->GetTicks();

		// Update activity LED
		if (m_bLEDOn && (nTicks - m_nLEDOnTime) >= MSEC2HZ(LEDTimeoutMillis))
		{
			m_pActLED->Off();
			m_bLEDOn = false;
		}

		// Check for active sensing timeout
		if (m_bActiveSenseFlag && (nTicks > m_nActiveSenseTime) && (nTicks - m_nActiveSenseTime) >= MSEC2HZ(ActiveSenseTimeoutMillis))
		{
			m_pCurrentSynth->AllSoundOff();
			m_bActiveSenseFlag = false;
			LOGNOTE("Active sense timeout - turning notes off");
		}

		// Update power management
		if (m_pCurrentSynth->IsActive())
			Awaken();

#ifdef MONITOR_TEMPERATURE
		if (nTicks - m_nTempUpdateTime >= MSEC2HZ(5000))
		{
			const unsigned int nTemp = CCPUThrottle::Get()->GetTemperature();
			LOGDBG("Temperature: %dC", nTemp);
			LCDLog(TLCDLogType::Notice, "Temp: %dC", nTemp);
			m_nTempUpdateTime = nTicks;
		}
#endif

		CPower::Update();

		// CPU throttle temperature guard: enforces the currently
		// set speed (Maximum in normal operation, Low in
		// power-save) once per second. Update() only acts on high
		// temperature, so it cannot fight the power-save state.
		if (nTicks - m_nThrottleUpdateTicks >= HZ)
		{
			m_nThrottleUpdateTicks = nTicks;
			CCPUThrottle::Get()->Update();
		}

		// Check for deferred SoundFont switch
		if (m_bDeferredSoundFontSwitchFlag)
		{
			// Delay switch if scrolling a long SoundFont name
			if (m_UserInterface.IsScrolling())
				m_nDeferredSoundFontSwitchTime = nTicks;
			else if ((nTicks - m_nDeferredSoundFontSwitchTime) >= static_cast<unsigned int>(m_pConfig->ControlSwitchTimeout) * HZ)
			{
				SwitchSoundFont(m_nDeferredSoundFontSwitchIndex);
				m_bDeferredSoundFontSwitchFlag = false;

				// Trigger an awaken so we don't immediately go to sleep
				Awaken();
			}
		}

		// Check for USB PnP events
		UpdateUSB();

		// Allow other tasks to run
		pScheduler->Yield();
	}


	// Stop audio
	m_pSound->Cancel();

	// Wait for UI task to finish
	while (!m_bUITaskDone)
		;
}

void CMT32Pi::UITask()
{
	LOGNOTE("UI task on Core 1 starting up");

	const bool bMisterEnabled = m_pConfig->ControlMister;

	// Nothing for this core to do; bail out. But when diagnostics
	// are enabled, this core must stay alive to drain the diag-log
	// ring (item B): LogLine() only enqueues, and the SD write
	// happens here in Drain(). Without this, a no-LCD / no-MiSTer
	// build would never drain the ring and LogLine would drop
	// every line once it filled. The same holds for output
	// capture: its file open/write/close all happen in its
	// Drain(), on this core.
	if (!(m_pLCD || bMisterEnabled || CDiagLog::Get().IsEnabled() ||
	      COutputCapture::Get().IsEnabled() || CMU50Trace::Get().IsEnabled() ||
	      CMU50Trace::Get().IsRamDumpEnabled() ||
	      CMU50Trace::Get().IsPairsEnabled()))
	{
		m_bUITaskDone = true;
		return;
	}

	// Display current MT-32 ROM version/SoundFont
	m_pCurrentSynth->ReportStatus();

	while (m_bRunning)
	{
		const unsigned int nTicks = CTimer::GetClockTicks();

		// Drain the diag-log ring to SD (item B). No-op when
		// diagnostics are disabled. Runs every iteration so a
		// queued line reaches the card within one loop pass.
		CDiagLog::Get().Drain();

		// Drain the MU50 output-capture ring to SD. No-op when
		// output capture is disabled. Returns capture lifecycle
		// events for the LCD: recording start, WAV saved (with
		// the length in seconds), or a save failure. The saved
		// notice fires only after the file is closed and the
		// header patched.
		const COutputCapture::TDrainOutcome CaptureOutcome =
			COutputCapture::Get().Drain(m_pMU50Synth != nullptr ?
			                            m_pMU50Synth->SplitQueuesQuiescent() : true);
		if (CaptureOutcome.Event == COutputCapture::TDrainEvent::Started)
			LCDLog(TLCDLogType::Notice, "Recording MU50...");
		else if (CaptureOutcome.Event == COutputCapture::TDrainEvent::Saved)
			LCDLog(TLCDLogType::Notice, "WAV saved: %us", CaptureOutcome.nSeconds);
		else if (CaptureOutcome.Event == COutputCapture::TDrainEvent::Failed)
			LCDLog(TLCDLogType::Warning, "WAV save failed!");

		// Drain the MU50 Pi-side trace to SD. No-op when the trace
		// is disabled. Returns dump events for the LCD: a dump
		// written (with the trigger reason) or a dump failure.
		// The notice fires only after the section is written and
		// synced to the card.
		const CMU50Trace::TDrainOutcome TraceOutcome =
			CMU50Trace::Get().Drain(m_pMU50Synth != nullptr ?
			                        m_pMU50Synth->SplitQueuesQuiescent() : true);
		if (TraceOutcome.Event == CMU50Trace::TDrainEvent::Dumped)
		{
			if (TraceOutcome.nReasons & CMU50Trace::ReasonOverrun)
				LCDLog(TLCDLogType::Notice, "Trace: overrun");
			else if (TraceOutcome.nReasons & CMU50Trace::ReasonStuckVoice)
				LCDLog(TLCDLogType::Notice, "Trace: stuck");
			else if (TraceOutcome.nReasons & CMU50Trace::ReasonEnv0x3f)
				LCDLog(TLCDLogType::Notice, "Trace: 0x3f");
			else if (TraceOutcome.nReasons & CMU50Trace::ReasonRamDump)
				LCDLog(TLCDLogType::Notice, "RAM dump saved");
			else if (TraceOutcome.nReasons & CMU50Trace::ReasonPairs)
				LCDLog(TLCDLogType::Notice, "Pair log saved");
			else
				LCDLog(TLCDLogType::Notice, "Trace saved");
		}
		else if (TraceOutcome.Event == CMU50Trace::TDrainEvent::Failed)
			LCDLog(TLCDLogType::Warning, "Trace failed!");

		// Update LCD
		if (m_pLCD && (nTicks - m_nLCDUpdateTime) >= Utility::MillisToTicks(LCDUpdatePeriodMillis))
		{
			m_UserInterface.Update(*m_pLCD, *m_pCurrentSynth, nTicks);
			m_nLCDUpdateTime = nTicks;
		}

		// Poll MiSTer interface
		if (bMisterEnabled && (nTicks - m_nMisterUpdateTime) >= Utility::MillisToTicks(MisterUpdatePeriodMillis))
		{
			TMisterStatus Status{TMisterSynth::Unknown, 0xFF, 0xFF};

			if (m_pCurrentSynth == m_pMT32Synth)
				Status.Synth = TMisterSynth::MT32;
			else if (m_pCurrentSynth == m_pSoundFontSynth)
				Status.Synth = TMisterSynth::SoundFont;
			else if (m_pCurrentSynth == m_pEmuSCSynth)
				Status.Synth = TMisterSynth::EmuSC;
			else if (m_pCurrentSynth == m_pNukedSC55Synth)
				Status.Synth = TMisterSynth::NukedSC55;
			else if (m_pCurrentSynth == m_pMU50Synth)
				Status.Synth = TMisterSynth::MU50;

			if (m_pMT32Synth)
				Status.MT32ROMSet = static_cast<u8>(m_pMT32Synth->GetROMSet());

			if (m_pSoundFontSynth)
				Status.SoundFontIndex = m_pSoundFontSynth->GetSoundFontIndex();

			m_MisterControl.Update(Status);
			m_nMisterUpdateTime = nTicks;
		}
	}

	// Clear screen
	if (m_pLCD)
		m_pLCD->Clear();

	m_bUITaskDone = true;
}

// Prefill stop callback (see synthbase.h): Prefill runs while
// the DAC queue is full; it must stop the moment the queue has
// room so AudioTask can Render instead of sitting inside
// Prefill while the queue drains. GetQueueFramesAvail is the
// FILLED count, so room exists when it is below the queue size.
struct TPrefillStopContext
{
	CSoundBaseDevice* pSound;
	size_t nQueueSizeFrames;
};

static bool PrefillShouldStop(void* pContext)
{
	const TPrefillStopContext* pCtx = static_cast<const TPrefillStopContext*>(pContext);
	return pCtx->pSound->GetQueueFramesAvail() < pCtx->nQueueSizeFrames;
}

void CMT32Pi::AudioTask()
{
	LOGNOTE("Audio task on Core 2 starting up");

	constexpr u8 nChannels = 2;

	// Circle's "fast path" for I2S 24-bit really expects 32-bit samples
	const bool bI2S = m_pConfig->AudioOutputDevice == CConfig::TAudioOutputDevice::I2S;
	const bool bReversedStereo = m_pConfig->AudioReversedStereo;
	const u8 nBytesPerSample = bI2S ? sizeof(s32) : (sizeof(s8) * 3);
	const u8 nBytesPerFrame = 2 * nBytesPerSample;

	const size_t nQueueSizeFrames = m_pSound->GetQueueSizeFrames();

	// Extra byte so that we can write to the 24-bit buffer with overlapping 32-bit writes (efficiency)
	float FloatBuffer[nQueueSizeFrames * nChannels];
	s8 IntBuffer[nQueueSizeFrames * nBytesPerFrame + (bI2S ? 0 : 1)];

	while (m_bRunning)
	{
		const size_t nFrames = nQueueSizeFrames - m_pSound->GetQueueFramesAvail();
		const size_t nWriteBytes = nFrames * nBytesPerFrame;

		if (nFrames == 0)
		{
			// DAC queue full: no room to write. Instead of
			// spinning on a zero-frame Render (which steps
			// only ~3 frames and pollutes the Render stats),
			// prefill the emulator toward a target fill of
			// ~1.5 blocks (512 native frames = 384 output
			// frames, 8 ms at 48 kHz). This idle time builds
			// a cushion so the next Render does not starve.
			// Prefill is a no-op for synths without a
			// prefillable ring. The stop callback lets Prefill
			// return the moment the queue has room, so the
			// audio task does not sit inside Prefill while
			// the DAC drains. Then loop back to re-check
			// the queue.
			TPrefillStopContext StopCtx{ m_pSound, nQueueSizeFrames };
			m_pCurrentSynth->Prefill(512, PrefillShouldStop, &StopCtx);
			continue;
		}

		m_pCurrentSynth->Render(FloatBuffer, nFrames);

		// Shared lookahead limiter: the single choke point for
		// every engine. The synth float paths and this conversion
		// are unclamped, so without it an over-full-scale float
		// hits the 24-bit stage raw (overflow/wrap pops). The
		// limiter guarantees the stream never exceeds 0.99, is
		// bit-transparent below its ceiling, and needs no
		// per-song tuning.
		m_Limiter.Process(FloatBuffer, nFrames);

		// MU50 output capture tap: post-limiter PCM, exactly what
		// the DAC conversion below sees. Gated on MU50 being the
		// current synth, so no other engine's audio can enter
		// the file. PushFrames is a no-op unless a capture is
		// recording (and drops, counted, rather than blocking
		// when its ring is full); the audio thread never touches
		// the SD card.
		if (m_pCurrentSynth == m_pMU50Synth)
			COutputCapture::Get().PushFrames(FloatBuffer, nFrames, bReversedStereo);

		// Periodic limiter diag, same interval style as the synth
		// window lines: limited frames in the interval, and the
		// minimum gain applied (milli-gain, 1000 = untouched).
		CDiagLog& DiagLog = CDiagLog::Get();
		if (DiagLog.IsEnabled())
		{
			const u64 nNowUs = CTimer::Get()->GetClockTicks();
			if (m_nLimiterWindowStartUs == 0)
			{
				m_nLimiterWindowStartUs = nNowUs;
			}
			else if (nNowUs - m_nLimiterWindowStartUs >=
			         static_cast<u64>(DiagLog.IntervalSeconds()) * 1000000ULL)
			{
				const u64 nLimited = m_Limiter.GetLimitedFrames() - m_nLimiterLastLimitedFrames;
				m_nLimiterLastLimitedFrames = m_Limiter.GetLimitedFrames();
				const unsigned nMinGainMilli = m_Limiter.GetMinGainMilli();
				m_Limiter.ResetWindowStats();
				// DAC null frames in this window, by cumulative
				// accounting: attempted consumption (elapsed time
				// x the configured sample rate) minus frames the
				// DAC really took (written - queue fill). The
				// frames sitting in the queue are the part the
				// DAC has not consumed, so they belong on the
				// attempted side:
				//   nulls = attempted - (written - queue fill)
				//         = attempted - written + queue fill.
				// The block rendered but not yet written
				// (nFrames) has no bearing on nulls already
				// played and is dropped. The estimate is signed:
				// the DMA phase can put the first window on
				// either side of zero. The first window is the
				// baseline: any startup / pipeline offset is
				// absorbed there, and only growth above it is
				// reported. The DAC pulls in whole DMA blocks
				// while elapsed time is continuous, so the
				// estimate wobbles by up to one block with no
				// starvation -- growth of less than one DMA
				// block (chunk/2) is jitter and is not reported.
				if (m_bAudioFlowing && m_nAudioStartUs != 0)
				{
					const u64 nElapsedUs = nNowUs - m_nAudioStartUs;
					const s64 nAttempted = static_cast<s64>(nElapsedUs * static_cast<u64>(m_pConfig->AudioSampleRate) / 1000000ULL);
					const s64 nQueueFill = static_cast<s64>(m_pSound->GetQueueFramesAvail());
					const s64 nEstimate = nAttempted + nQueueFill - static_cast<s64>(m_nTotalFramesWritten);
					if (!m_bDacNullBaselineSet)
					{
						// First window: the baseline IS this
						// estimate, and the high-water mark
						// starts here too -- the DMA phase can
						// put the estimate below zero, so an
						// initial high-water mark of 0 would
						// leave a phantom growth of -baseline.
						m_nDacNullBaseline = nEstimate;
						m_nDacNullFrames = nEstimate;
						m_bDacNullBaselineSet = true;
					}
					else if (nEstimate > m_nDacNullFrames)
						m_nDacNullFrames = nEstimate;
				}
				const s64 nGrowth = m_nDacNullFrames - m_nDacNullBaseline;
				const u64 nBlockFrames = nQueueSizeFrames / 2;
				const u64 nCumulativeNulls = (nGrowth >= static_cast<s64>(nBlockFrames))
				                             ? static_cast<u64>(nGrowth) : 0;
				const u64 nDacNullFrames = nCumulativeNulls - m_nDacLastNullFrames;
				m_nDacLastNullFrames = nCumulativeNulls;
				m_nLimiterWindowStartUs = nNowUs;
				DiagLog.LogLine("window limiter limited=%llu min_gain_milli=%u dac_null_frames=%llu",
				                static_cast<unsigned long long>(nLimited),
				                nMinGainMilli,
				                static_cast<unsigned long long>(nDacNullFrames));
			}
		}

		if (bReversedStereo)
		{
			// Convert to signed 24-bit integers with channel swap
			for (size_t i = 0; i < nFrames * nChannels; i += nChannels)
			{
				s32* const pLeftSample = reinterpret_cast<s32*>(IntBuffer + i * nBytesPerSample);
				s32* const pRightSample = reinterpret_cast<s32*>(IntBuffer + (i + 1) * nBytesPerSample);
				*pLeftSample = FloatBuffer[i + 1] * Sample24BitMax;
				*pRightSample = FloatBuffer[i] * Sample24BitMax;
			}
		}
		else
		{
			// Convert to signed 24-bit integers
			for (size_t i = 0; i < nFrames * nChannels; ++i)
			{
				s32* const pSample = reinterpret_cast<s32*>(IntBuffer + i * nBytesPerSample);
				*pSample = FloatBuffer[i] * Sample24BitMax;
			}
		}

		const int nResult = m_pSound->Write(IntBuffer, nWriteBytes);
		if (nResult != static_cast<int>(nWriteBytes))
			LOGERR("Sound data dropped");
		// Audio is flowing once the first block has been written;
		// anchor the DAC accounting clock here and count the
		// frames written for the cumulative null-frame check.
		if (!m_bAudioFlowing)
		{
			m_nAudioStartUs = CTimer::Get()->GetClockTicks();
			m_bAudioFlowing = true;
		}
		m_nTotalFramesWritten += nFrames;


	}
}

void CMT32Pi::PCMTask()
{
	LOGNOTE("PCM task on Core 3 starting up");

	// Dual-core Nuked-SC55 split (trim): core 3 renders bounded
	// batches of PCM ticks under the raw lock, chasing core 2's
	// published cycle count. The iteration is called
	// UNCONDITIONALLY whenever the synth exists -- never gated on
	// SplitActive() here. That gate is the old song-switch wedge:
	// StopSplitPCM clears the active flag and then waits for the
	// PCM idle ack, but the ack is written only by the iteration's
	// parked branch, so gating the call on the flag means the ack
	// can never arrive and every stop times out. The iteration
	// itself gates on the flag, parks (acks idle) and returns false
	// when inactive, and returns false when idle, so this loop
	// is also the idle path for every other synth -- no work is
	// ever done here unless the Nuked split is live.
	// MU50 split (M4) follows the same discipline: its iteration
	// is called unconditionally whenever the MU50 synth exists,
	// gating + park ack inside, returning false when parked or
	// idle. Both iterations run each loop pass when both synths
	// exist (only the current one does work; the other returns
	// false).
	// Core 3 NEVER calls CScheduler::Yield(): the scheduler
	// belongs to core 0 (Yield has no core check and no lock, so
	// from core 3 it can save core 3's registers into the main
	// task's slot and resume a network task on core 3 while core 0
	// also runs scheduler tasks). When neither iteration did work,
	// spin briefly (SplitPause) then sleep with wfe; core 2 sends
	// sev after each cycles_pub store / block publish and core 0
	// after setting m_bSplitActive / m_bSwpActive, so core 3 wakes
	// when there is work or a reactivation. No lost wake-up: sev
	// sets a latch on every core, so a sev landing between the
	// work check and the wfe makes the wfe return immediately, and
	// the loop re-checks for work after every wake. The short spin
	// before sleeping keeps the chase latency low: core 3 does not
	// sleep while core 2 is actively publishing.
	unsigned nIdleSpins = 0;
	while (m_bRunning)
	{
		bool bWorked = false;
		if (m_pNukedSC55Synth)
			bWorked |= m_pNukedSC55Synth->PCMTaskIteration();
		if (m_pMU50Synth)
			bWorked |= m_pMU50Synth->PCMTaskIteration();
		if (!bWorked)
		{
			// Short spin before sleeping (SplitPause's ARM YIELD
			// hint, inlined here: the backend header that defines
			// SplitPause is scoped to nukedsc55synth.cpp only).
			if (++nIdleSpins < 64)
				__asm__ volatile ("yield" ::: "memory");
			else
				__asm__ volatile ("wfe" ::: "memory");
		}
		else
			nIdleSpins = 0;
	}
}

void CMT32Pi::Run(unsigned nCore)
{
	// Assign tasks to different CPU cores
	switch (nCore)
	{
		case 0:
			return MainTask();

		case 1:
			// Background SoundFont load: parse the .sf2 here on
			// Core 1 while the other cores run, so the ~3 s load
			// does not delay boot or the main loop. The scheduler
			// belongs to Core 0, so this cannot be a CTask, and
			// Cores 2/3 are the audio path -- Core 1 (UI) is the
			// only core with slack. The LCD and MiSTer polling
			// stall for the load at boot, while MIDI (Core 0) and
			// audio (Core 2) are unaffected. Selecting SoundFont
			// before the load finishes waits for it (see
			// SwitchSynth).
			if (m_pSoundFontSynth)
			{
				m_pSoundFontSynth->LoadSoundFont();
				// A failed boot load used to stay silent: the
				// synth object exists (Initialize returned true)
				// but nothing is loaded, and the failure only
				// ever surfaced if the user later tried to switch
				// to SoundFont. Show it now, whatever the default
				// synth is; a USB rescan retries the load (see
				// UpdateUSB).
				if (!m_pSoundFontSynth->IsLoaded())
					LCDLog(TLCDLogType::Warning, "SF load failed!");
			}
			return UITask();

		case 2:
			return AudioTask();

		case 3:
			return PCMTask();

		default:
			break;
	}
}

void CMT32Pi::OnEnterPowerSavingMode()
{
	CPower::OnEnterPowerSavingMode();
	m_pSound->Cancel();
	m_UserInterface.EnterPowerSavingMode();
}

void CMT32Pi::OnExitPowerSavingMode()
{
	CPower::OnExitPowerSavingMode();
	m_pSound->Start();
	m_UserInterface.ExitPowerSavingMode();
}

void CMT32Pi::OnThrottleDetected()
{
	CPower::OnThrottleDetected();
	LCDLog(TLCDLogType::Warning, "CPU throttl! Chk PSU");
}

void CMT32Pi::OnUnderVoltageDetected()
{
	CPower::OnUnderVoltageDetected();
	LCDLog(TLCDLogType::Warning, "Low voltage! Chk PSU");
}

void CMT32Pi::OnShortMessage(u32 nMessage)
{
	// Active sensing
	if (nMessage == 0xFE)
	{
		m_bActiveSenseFlag = true;
		return;
	}

	// Flash LED for channel messages
	if ((nMessage & 0xFF) < 0xF0)
		LEDOn();

	// MU50 output capture: musical activity while MU50 is the
	// current synth. A note-on starts a capture; any channel or
	// system-common message (status < 0xF8) refreshes the idle
	// timer. Real-time messages (0xF8-0xFF) are keep-alives, not
	// activity, and must not keep a finished song's file open.
	if (m_pCurrentSynth == m_pMU50Synth && (nMessage & 0xFF) < 0xF8)
	{
		const u8 nStatus = nMessage & 0xFF;
		const bool bNoteOn = (nStatus & 0xF0) == 0x90 &&
		                     ((nMessage >> 16) & 0xFF) > 0;
		COutputCapture::Get().NoteActivity(bNoteOn);
		CMU50Trace::Get().NoteActivity();
	}

	m_pCurrentSynth->HandleMIDIShortMessage(nMessage);

	// Wake from power saving mode if necessary
	Awaken();
}

void CMT32Pi::OnSysExMessage(const u8* pData, size_t nSize)
{
	// Flash LED
	LEDOn();

	// If we don't consume the SysEx message, forward it to the synthesizer
	if (!ParseCustomSysEx(pData, nSize))
	{
		// MU50 output capture: a forwarded SysEx is musical
		// activity (a song's setup dump, not a keep-alive).
		if (m_pCurrentSynth == m_pMU50Synth)
		{
			COutputCapture::Get().NoteActivity(false);
			CMU50Trace::Get().NoteActivity();
		}
		m_pCurrentSynth->HandleMIDISysExMessage(pData, nSize);
	}

	// Wake from power saving mode if necessary
	Awaken();
}

void CMT32Pi::OnUnexpectedStatus()
{
	CMIDIParser::OnUnexpectedStatus();
	if (m_pConfig->SystemVerbose)
		LCDLog(TLCDLogType::Warning, "Unexp. MIDI status!");
}

void CMT32Pi::OnSysExOverflow()
{
	CMIDIParser::OnSysExOverflow();
	LCDLog(TLCDLogType::Error, "SysEx overflow!");
}

void CMT32Pi::OnAppleMIDIConnect(const CIPAddress* pIPAddress, const char* pName)
{
	if (!m_pLCD)
		return;

	LCDLog(TLCDLogType::Notice, "%s connected!", pName);
}

void CMT32Pi::OnAppleMIDIDisconnect(const CIPAddress* pIPAddress, const char* pName)
{
	if (!m_pLCD)
		return;

	LCDLog(TLCDLogType::Notice, "%s disconnected!", pName);
}

bool CMT32Pi::ParseCustomSysEx(const u8* pData, size_t nSize)
{
	if (nSize < 4)
		return false;

	// 'Educational' manufacturer
	if (pData[1] != 0x7D)
		return false;

	const auto Command = static_cast<TCustomSysExCommand>(pData[2]);

	// Reboot (F0 7D 00 F7)
	if (nSize == 4 && Command == TCustomSysExCommand::Reboot)
	{
		LOGNOTE("Reboot command received");
		m_bRunning = false;
		return true;
	}

	if (nSize != 5)
		return false;

	const u8 nParameter = pData[3];
	switch (Command)
	{
		// Switch MT-32 ROM set (F0 7D 01 xx F7)
		case TCustomSysExCommand::SwitchMT32ROMSet:
		{
			const TMT32ROMSet NewROMSet = static_cast<TMT32ROMSet>(nParameter);
			if (NewROMSet < TMT32ROMSet::Any)
				SwitchMT32ROMSet(NewROMSet);
			return true;
		}

		// Switch SoundFont (F0 7D 02 xx F7)
		case TCustomSysExCommand::SwitchSoundFont:
			SwitchSoundFont(nParameter);
			return true;

		// Switch synthesizer (F0 7D 03 xx F7)
		case TCustomSysExCommand::SwitchSynth:
		{
			SwitchSynth(static_cast<TSynth>(nParameter));
			return true;
		}

		// Swap MT-32 stereo channels (F0 7D 04 xx F7)
		case TCustomSysExCommand::SetMT32ReversedStereo:
		{
			if (m_pMT32Synth)
				m_pMT32Synth->SetReversedStereo(nParameter);
			return true;
		}

		default:
			return false;
	}
}

void CMT32Pi::UpdateUSB(bool bStartup)
{
	if (!m_bUSBAvailable || !m_pUSBHCI->UpdatePlugAndPlay())
		return;

	Awaken();

	CUSBBulkOnlyMassStorageDevice* pUSBMassStorageDevice = static_cast<CUSBBulkOnlyMassStorageDevice*>(CDeviceNameService::Get()->GetDevice("umsd1", TRUE));

	if (!m_pUSBMassStorageDevice && pUSBMassStorageDevice)
	{
		// USB disk was attached
		LOGNOTE("USB mass storage device attached");

		if (f_mount(&m_USBFileSystem, "USB:", 1) != FR_OK)
			LOGERR("Failed to mount USB mass storage device");
		else
		{
			if (!bStartup)
			{
				LCDLog(TLCDLogType::Spinner, "MT-32 ROM rescan");
				if (m_pMT32Synth)
					m_pMT32Synth->GetROMManager().ScanROMs();
				else
					InitMT32Synth();

				LCDLog(TLCDLogType::Spinner, "SoundFont rescan");
				if (m_pSoundFontSynth)
				{
					m_pSoundFontSynth->GetSoundFontManager().ScanSoundFonts();
					// A failed boot load leaves the synth unloaded
					// (Initialize already returned true, so the
					// pointer is non-null); retry it now that the
					// font list is fresh. RetryLoad reports a
					// failure only if a load was attempted and
					// failed.
					if (!m_pSoundFontSynth->RetryLoad())
						LCDLog(TLCDLogType::Warning, "SF load failed!");
				}
				else if (InitSoundFontSynth())
				{
					// Runtime re-init (after boot): no background
					// load task runs now, so load synchronously
					// as before.
					m_pSoundFontSynth->LoadSoundFont();
					if (!m_pSoundFontSynth->IsLoaded())
						LCDLog(TLCDLogType::Warning, "SF load failed!");
				}

				if (!m_pEmuSCSynth)
				{
					LCDLog(TLCDLogType::Spinner, "EmuSC ROM rescan");
					InitEmuSCSynth();
				}

				if (!m_pNukedSC55Synth)
				{
					LCDLog(TLCDLogType::Spinner, "Nuked ROM rescan");
					InitNukedSC55Synth();
				}

				if (!m_pMU50Synth)
				{
					LCDLog(TLCDLogType::Spinner, "MU50 ROM rescan");
					InitMU50Synth();
				}

				if (m_pSoundFontSynth)
					LCDLog(TLCDLogType::Notice, "%d SoundFonts avail", m_pSoundFontSynth->GetSoundFontManager().GetSoundFontCount());
			}
		}
	}
	else if (m_pUSBMassStorageDevice && !pUSBMassStorageDevice)
	{
		// USB disk was removed
		LOGNOTE("USB mass storage device removed");

		f_unmount("USB:");

		// Only need to rescan SoundFonts on storage removal; MT-32 ROMs are kept in memory
		if (m_pSoundFontSynth)
		{
			LCDLog(TLCDLogType::Spinner, "SoundFont rescan");
			m_pSoundFontSynth->GetSoundFontManager().ScanSoundFonts();
			LCDLog(TLCDLogType::Notice, "%d SoundFonts avail", m_pSoundFontSynth->GetSoundFontManager().GetSoundFontCount());
		}
	}
	m_pUSBMassStorageDevice = pUSBMassStorageDevice;

	if (!m_pUSBMIDIDevice && (m_pUSBMIDIDevice = static_cast<CUSBMIDIDevice*>(CDeviceNameService::Get()->GetDevice("umidi1", FALSE))))
	{
		m_pUSBMIDIDevice->RegisterRemovedHandler(USBMIDIDeviceRemovedHandler, &m_pUSBMIDIDevice);
		m_pUSBMIDIDevice->RegisterPacketHandler(USBMIDIPacketHandler);
		LOGNOTE("Using USB MIDI interface");
		m_bSerialMIDIEnabled = false;
	}

	if (!m_pUSBSerialDevice && (m_pUSBSerialDevice = static_cast<CUSBSerialDevice*>(CDeviceNameService::Get()->GetDevice("utty1", FALSE))))
	{
		m_pUSBSerialDevice->SetBaudRate(m_pConfig->MIDIUSBSerialBaudRate);
		m_pUSBSerialDevice->RegisterRemovedHandler(USBMIDIDeviceRemovedHandler, &m_pUSBSerialDevice);
		LOGNOTE("Using USB serial interface");
		m_bSerialMIDIEnabled = false;
	}
}

void CMT32Pi::UpdateNetwork()
{
	if (!m_pNet)
		return;

	bool bNetIsRunning = m_pNet->IsRunning();
	if (m_pConfig->NetworkMode == CConfig::TNetworkMode::Ethernet)
		bNetIsRunning &= m_pNetDevice->IsLinkUp();
	else if (m_pConfig->NetworkMode == CConfig::TNetworkMode::WiFi)
		bNetIsRunning &= m_WPASupplicant.IsConnected();

	if (!m_bNetworkReady && bNetIsRunning)
	{
		m_bNetworkReady = true;

		CString IPString;
		m_pNet->GetConfig()->GetIPAddress()->Format(&IPString);

		LOGNOTE("Network up and running at: %s", static_cast<const char *>(IPString));
		LCDLog(TLCDLogType::Notice, "%s: %s", GetNetworkDeviceShortName(), static_cast<const char*>(IPString));

		if (m_pConfig->NetworkRTPMIDI && !m_pAppleMIDIParticipant)
		{
			m_pAppleMIDIParticipant = new CAppleMIDIParticipant(&m_Random, this);
			if (!m_pAppleMIDIParticipant->Initialize())
			{
				LOGERR("Failed to init AppleMIDI receiver");
				delete m_pAppleMIDIParticipant;
				m_pAppleMIDIParticipant = nullptr;
			}
			else
				LOGNOTE("AppleMIDI receiver initialized");
		}

		if (m_pConfig->NetworkUDPMIDI && !m_pUDPMIDIReceiver)
		{
			m_pUDPMIDIReceiver = new CUDPMIDIReceiver(this);
			if (!m_pUDPMIDIReceiver->Initialize())
			{
				LOGERR("Failed to init UDP MIDI receiver");
				delete m_pUDPMIDIReceiver;
				m_pUDPMIDIReceiver = nullptr;
			}
			else
				LOGNOTE("UDP MIDI receiver initialized");
		}

		if (m_pConfig->NetworkFTPServer && !m_pFTPDaemon)
		{
			m_pFTPDaemon = new CFTPDaemon(m_pConfig->NetworkFTPUsername, m_pConfig->NetworkFTPPassword);
			if (!m_pFTPDaemon->Initialize())
			{
				LOGERR("Failed to init FTP daemon");
				delete m_pFTPDaemon;
				m_pFTPDaemon = nullptr;
			}
			else
				LOGNOTE("FTP daemon initialized");
		}
	}
	else if (m_bNetworkReady && !bNetIsRunning)
	{
		m_bNetworkReady = false;
		LOGNOTE("Network disconnected.");
		LCDLog(TLCDLogType::Notice, "%s disconnected!", GetNetworkDeviceShortName());

	}
}

void CMT32Pi::UpdateMIDI()
{
	size_t nBytes;
	u8 Buffer[MIDIRxBufferSize];

	// Read MIDI messages from serial device or ring buffer
	// (nMidiSource: 0 = serial UART, 1 = USB serial, 2 = MIDI ring
	// buffer -- the trace's per-source byte counts).
	u8 nMidiSource = 2;
	if (m_bSerialMIDIEnabled)
	{
		nBytes = ReceiveSerialMIDI(Buffer, sizeof(Buffer));
		nMidiSource = 0;
	}
	else if (m_pUSBSerialDevice)
	{
		const int nResult = m_pUSBSerialDevice->Read(Buffer, sizeof(Buffer));
		nBytes = nResult > 0 ? static_cast<size_t>(nResult) : 0;
		nMidiSource = 1;
	}
	else
		nBytes = m_MIDIRxBuffer.Dequeue(Buffer, sizeof(Buffer));

	if (nBytes == 0)
		return;

	// Pi-side trace (HOSTREPRO §5): the raw bytes as received, so a
	// lost note-off can be matched to a hanging voice. MU50-current
	// gated; the trace class is a no-op unless enabled.
	if (m_pCurrentSynth == m_pMU50Synth)
		CMU50Trace::Get().LogMidiBytes(Buffer, nBytes, nMidiSource);

	// Process MIDI messages
	ParseMIDIBytes(Buffer, nBytes);

	// Reset the Active Sense timer
	s_pThis->m_nActiveSenseTime = s_pThis->m_pTimer->GetTicks();
}

void CMT32Pi::PurgeMIDIBuffers()
{
	size_t nBytes;
	u8 Buffer[MIDIRxBufferSize];

	// Process MIDI messages from all devices/ring buffers, but ignore note-ons
	while (m_bSerialMIDIEnabled && (nBytes = ReceiveSerialMIDI(Buffer, sizeof(Buffer))) > 0)
		ParseMIDIBytes(Buffer, nBytes, true);

	while (m_pUSBSerialDevice && (nBytes = m_pUSBSerialDevice->Read(Buffer, sizeof(Buffer))) > 0)
		ParseMIDIBytes(Buffer, nBytes, true);

	while ((nBytes = m_MIDIRxBuffer.Dequeue(Buffer, sizeof(Buffer))) > 0)
		ParseMIDIBytes(Buffer, nBytes, true);
}

size_t CMT32Pi::ReceiveSerialMIDI(u8* pOutData, size_t nSize)
{
	// Read serial MIDI data
	int nResult = m_pSerial->Read(pOutData, nSize);

	// No data
	if (nResult == 0)
		return 0;

	// Error
	if (nResult < 0)
	{
		// Pi-side trace (HOSTREPRO §5): count the UART RX error
		// even when SystemVerbose is off -- an overrun is the key
		// counter for the UART byte-loss hypothesis, and the lost
		// byte never reaches the diag counters.
		CMU50Trace::Get().LogUartError(nResult);

		if (m_pConfig->SystemVerbose)
		{
			const char* pErrorString;
			switch (nResult)
			{
				case -SERIAL_ERROR_BREAK:
					pErrorString = "UART break error!";
					break;

				case -SERIAL_ERROR_OVERRUN:
					pErrorString = "UART overrun error!";
					break;

				case -SERIAL_ERROR_FRAMING:
					pErrorString = "UART framing error!";
					break;

				default:
					pErrorString = "Unknown UART error!";
					break;
			}

			LOGWARN(pErrorString);
			LCDLog(TLCDLogType::Warning, pErrorString);
		}

		return 0;
	}

	// Replay received MIDI data out via the serial port ('software thru')
	if (m_pConfig->MIDIGPIOThru)
	{
		int nSendResult = m_pSerial->Write(pOutData, nResult);
		if (nSendResult != nResult)
		{
			LOGERR("received %d bytes, but only sent %d bytes", nResult, nSendResult);
			LCDLog(TLCDLogType::Error, "UART TX error!");
		}
	}

	return static_cast<size_t>(nResult);
}

void CMT32Pi::ProcessEventQueue()
{
	TEvent Buffer[EventQueueSize];
	const size_t nEvents = m_EventQueue.Dequeue(Buffer, sizeof(Buffer));

	// We got some events, wake up
	if (nEvents > 0)
		Awaken();

	for (size_t i = 0; i < nEvents; ++i)
	{
		const TEvent& Event = Buffer[i];

		switch (Event.Type)
		{
			case TEventType::Button:
				ProcessButtonEvent(Event.Button);
				break;

			case TEventType::SwitchSynth:
				SwitchSynth(Event.SwitchSynth.Synth);
				break;

			case TEventType::SwitchMT32ROMSet:
				SwitchMT32ROMSet(Event.SwitchMT32ROMSet.ROMSet);
				break;

			case TEventType::SwitchSoundFont:
				DeferSwitchSoundFont(Event.SwitchSoundFont.Index);
				break;

			case TEventType::AllSoundOff:
				if (m_pMT32Synth)
					m_pMT32Synth->AllSoundOff();
				if (m_pSoundFontSynth)
					m_pSoundFontSynth->AllSoundOff();
				if (m_pEmuSCSynth)
					m_pEmuSCSynth->AllSoundOff();
				if (m_pNukedSC55Synth)
					m_pNukedSC55Synth->AllSoundOff();
				break;

			case TEventType::DisplayImage:
				m_UserInterface.DisplayImage(Event.DisplayImage.Image);
				break;

			case TEventType::Encoder:
				SetMasterVolume(m_nMasterVolume + Event.Encoder.nDelta);
				break;
		}
	}
}

void CMT32Pi::ProcessButtonEvent(const TButtonEvent& Event)
{
	if (Event.Button == TButton::EncoderButton)
	{
		LCDLog(TLCDLogType::Notice, "Enc. button %s", Event.bPressed ? "PRESSED" : "RELEASED");
		return;
	}

	if (!Event.bPressed)
		return;

	if (Event.Button == TButton::Button1 && !Event.bRepeat)
	{
		// HW1 show-first: a press while no engine label is showing
		// only shows the currently selected engine's label (the
		// same Notice a switch shows) and does NOT switch, so
		// the current engine can be checked without changing
		// it. A press within the label window (3 s, matching
		// CUserInterface::SystemMessageDisplayTimeMillis, which
		// is private there so the value is repeated here) runs
		// the switch logic below; each switch re-arms the window
		// (its new label shows for 3 s), so repeated presses
		// cycle. The timestamp is refreshed on every HW1 press.
		const unsigned nNowTicks = CTimer::GetClockTicks();
		const bool bArmed = m_bHW1Armed && (nNowTicks - m_nHW1LastPressTicks) < static_cast<unsigned>(Utility::MillisToTicks(3000));
		m_bHW1Armed = true;
		m_nHW1LastPressTicks = nNowTicks;
		if (m_pCurrentSynth != nullptr && !bArmed)
		{
			LCDLog(TLCDLogType::Notice, "%s", GetSynthMode(m_pCurrentSynth));
			return;
		}
		CSynthBase* pBeforeSwitch = m_pCurrentSynth;
		// Cycle through the available synths, gated by the last synth
		// set explicitly from the MiSTer side:
		// - MiSTer set MT32: Munt only (Button1 goes to/stays on MT32)
		// - Otherwise (SoundFont-gate or never set): NukedSC55 ->
		//   EmuSC -> SoundFont -> MU50 -> NukedSC55. MT32 is not in the
		//   Button1 cycle (reached via MiSTer instead); the old
		//   SoundFont-gate branch is gone because it filtered MT32
		//   out, which the new cycle already does. Unavailable
		//   synths are skipped in every case. Explicit switches
		//   (SysEx, MiSTer commands, boot default) are not gated.
		const TMisterSynth MisterSynth = m_MisterControl.GetLastMisterSynth();
		if (MisterSynth == TMisterSynth::MT32)
		{
			if (m_pCurrentSynth != m_pMT32Synth && m_pMT32Synth)
				SwitchSynth(TSynth::MT32);
		}
		else
		{
			if (m_pCurrentSynth == m_pNukedSC55Synth)
			{
				if (m_pEmuSCSynth)
					SwitchSynth(TSynth::EmuSC);
				else if (m_pSoundFontSynth)
					SwitchSynth(TSynth::SoundFont);
			}
			else if (m_pCurrentSynth == m_pEmuSCSynth)
			{
				if (m_pSoundFontSynth)
					SwitchSynth(TSynth::SoundFont);
				else if (m_pNukedSC55Synth)
					SwitchSynth(TSynth::NukedSC55);
			}
			else if (m_pCurrentSynth == m_pSoundFontSynth)
			{
				if (m_pMU50Synth)
					SwitchSynth(TSynth::MU50);
				else if (m_pNukedSC55Synth)
					SwitchSynth(TSynth::NukedSC55);
				else if (m_pEmuSCSynth)
					SwitchSynth(TSynth::EmuSC);
			}
			else if (m_pCurrentSynth == m_pMU50Synth)
			{
				if (m_pNukedSC55Synth)
					SwitchSynth(TSynth::NukedSC55);
				else if (m_pEmuSCSynth)
					SwitchSynth(TSynth::EmuSC);
				else if (m_pSoundFontSynth)
					SwitchSynth(TSynth::SoundFont);
			}
			else // MT32 or unexpected: back to the cycle head
			{
				if (m_pNukedSC55Synth)
					SwitchSynth(TSynth::NukedSC55);
				else if (m_pEmuSCSynth)
					SwitchSynth(TSynth::EmuSC);
				else if (m_pSoundFontSynth)
					SwitchSynth(TSynth::SoundFont);
			}
		}
		// Record an HW1 GM selection for the MiSTer FluidSynth
		// reinterpretation (see CMisterControl::ApplyConfig): only
		// a Button1 switch that actually changed the synth, to
		// Nuked/EmuSC/SoundFont/MU50, counts. MT32 switches and no-op
		// presses (show-only, unavailable, already active) leave
		// the selection untouched.
		if (m_pCurrentSynth != pBeforeSwitch &&
		    (m_pCurrentSynth == m_pNukedSC55Synth || m_pCurrentSynth == m_pEmuSCSynth || m_pCurrentSynth == m_pSoundFontSynth || m_pCurrentSynth == m_pMU50Synth))
		{
			m_MisterControl.SetHW1SC55Synth(m_pCurrentSynth == m_pNukedSC55Synth ? TSynth::NukedSC55 : (m_pCurrentSynth == m_pEmuSCSynth ? TSynth::EmuSC : (m_pCurrentSynth == m_pMU50Synth ? TSynth::MU50 : TSynth::SoundFont)));
		}
	}
	else if (Event.Button == TButton::Button2 && !Event.bRepeat)
	{
		// HW2 show-first (mirrors HW1): first press (or press after the
		// 3 s label window) only shows the current selection and does
		// NOT switch; a press within the window runs the switch logic.
		// Applies to the engines whose HW2 switches a config (MT32 ROM
		// set, SoundFont); EmuSC already shows only, Nuked is unbound,
		// and MU50 shows only (it uses wave ROM, not SoundFonts).
		const unsigned nNowTicks = CTimer::GetClockTicks();
		const bool bArmed = m_bHW2Armed && (nNowTicks - m_nHW2LastPressTicks) < static_cast<unsigned>(Utility::MillisToTicks(3000));
		m_bHW2Armed = true;
		m_nHW2LastPressTicks = nNowTicks;
		if (m_pCurrentSynth == m_pMT32Synth)
		{
			if (!bArmed && m_pMT32Synth)
			{
				m_pMT32Synth->ReportStatus();
				return;
			}
			NextMT32ROMSet();
		}
		else if (m_pCurrentSynth == m_pEmuSCSynth)
		{
			// No ROM-set switching for EmuSC yet; a single ROM set is supported
			LCDLog(TLCDLogType::Notice, "%s", m_pEmuSCSynth->GetModelName());
		}
		else if (m_pCurrentSynth == m_pNukedSC55Synth)
		{
			// Button 2 is currently unbound for Nuked-SC55 (the
			// resampler cycle is available via CycleResampler()
			// but not wired). The branch is kept so Button 2 does
			// not fall through to the SoundFont path while
			// Nuked-SC55 is active.
		}
		else if (m_pCurrentSynth == m_pMU50Synth)
		{
			// Button 2 is unbound for MU50: MU50 renders from
			// wave ROM, not SoundFonts, so there is no config
			// for HW2 to switch. Show the engine label only
			// (mirrors EmuSC). The branch is kept so Button 2
			// does not fall through to the SoundFont path while
			// MU50 is active.
			if (m_pMU50Synth)
				m_pMU50Synth->ReportStatus();
		}
		else
		{
			if (!bArmed && m_pSoundFontSynth)
			{
				m_pSoundFontSynth->ReportStatus();
				return;
			}
			// Next SoundFont
			const size_t nSoundFonts = m_pSoundFontSynth->GetSoundFontManager().GetSoundFontCount();

			if (!nSoundFonts)
				LCDLog(TLCDLogType::Error, "No SoundFonts!");
			else
			{
				size_t nNextSoundFont;
				if (m_bDeferredSoundFontSwitchFlag)
					nNextSoundFont = (m_nDeferredSoundFontSwitchIndex + 1) % nSoundFonts;
				else
				{
					// Current SoundFont was probably on a USB stick that has since been removed
					const size_t nCurrentSoundFont = m_pSoundFontSynth->GetSoundFontIndex();
					if (nCurrentSoundFont > nSoundFonts)
						nNextSoundFont = 0;
					else
						nNextSoundFont = (nCurrentSoundFont + 1) % nSoundFonts;
				}

				DeferSwitchSoundFont(nNextSoundFont);
			}
		}
	}
	else if (Event.Button == TButton::Button3)
	{
		SetMasterVolume(m_nMasterVolume - 1);
	}
	else if (Event.Button == TButton::Button4)
	{
		SetMasterVolume(m_nMasterVolume + 1);
	}
}

const char* CMT32Pi::GetSynthMode(const CSynthBase* pSynth) const
{
	return pSynth == m_pMT32Synth ? "MT-32 mode" : (pSynth == m_pEmuSCSynth ? "EmuSC mode" : (pSynth == m_pNukedSC55Synth ? "Nuked-SC55 mode" : (pSynth == m_pMU50Synth ? "MU50 mode" : "SoundFont mode")));
}

void CMT32Pi::SwitchSynth(TSynth NewSynth)
{
	CSynthBase* pNewSynth = nullptr;

	if (NewSynth == TSynth::MT32)
		pNewSynth = m_pMT32Synth;
	else if (NewSynth == TSynth::SoundFont)
		pNewSynth = m_pSoundFontSynth;
	else if (NewSynth == TSynth::EmuSC)
		pNewSynth = m_pEmuSCSynth;
	else if (NewSynth == TSynth::NukedSC55)
		pNewSynth = m_pNukedSC55Synth;
	else if (NewSynth == TSynth::MU50)
		pNewSynth = m_pMU50Synth;

	if (pNewSynth == nullptr)
	{
		LCDLog(TLCDLogType::Warning, "Synth unavailable!");
		return;
	}

	if (pNewSynth == m_pCurrentSynth)
	{
		LCDLog(TLCDLogType::Warning, "Already active!");
		return;
	}

	// SoundFont still loading on Core 1: wait for it (bounded)
	// rather than activating an unloaded synth. WaitForLoad
	// only waits for a load in progress; whether the load
	// succeeded is checked separately below.
	if (pNewSynth == m_pSoundFontSynth)
	{
		m_pSoundFontSynth->WaitForLoad();
		if (!m_pSoundFontSynth->IsLoaded())
		{
			LCDLog(TLCDLogType::Warning, "SF load failed!");
			return;
		}
	}

	CSynthBase* pOldSynth = m_pCurrentSynth;
	m_pCurrentSynth->AllSoundOff();
	// Fade-in on switch: reset the new synth's volume ramp so it
	// starts from silence and ramps up to the master volume over
	// ~5 ms instead of starting at full volume mid-signal. No-op
	// for synths without a ramp (EmuSC, SoundFont, Munt). Called
	// before the pointer swap, so the audio thread is not
	// rendering the new synth yet.
	pNewSynth->ResetVolumeRamp();
	m_pCurrentSynth = pNewSynth;
	const char* pMode = GetSynthMode(pNewSynth);
	LOGNOTE("Switching to %s", pMode);
	LCDLog(TLCDLogType::Notice, pMode);
	CDiagLog::Get().LogLine("switch synth=%s", pMode);
	// Split park/reactivate across the switch (trim): parking on
	// switch-from stops core 3 consuming cycles and filling the
	// ring while another synth plays; reactivating on switch-to
	// (ring cleared) gives a clean start. Each takes the synth's
	// m_Lock, so no RenderFrames call can be in flight across the
	// transition; the calls are no-ops when the split was never
	// eligible or is wedged.
	if (pOldSynth == m_pNukedSC55Synth && m_pNukedSC55Synth != nullptr)
		m_pNukedSC55Synth->SplitDeactivate();
	if (pNewSynth == m_pNukedSC55Synth && m_pNukedSC55Synth != nullptr)
		m_pNukedSC55Synth->SplitActivate();
	// MU50 split park/reactivate (M4, same shape as Nuked above).
	// SplitDeactivate is safe against a pre-switch MU50 Render
	// still in flight: it parks, then waits for audio-idle, and
	// the park-abort in ResamplePendingFront breaks any Render
	// wait with counted silence instead of wedging on the parked
	// worker (on timeout it unparks and proceeds).
	if (pOldSynth == m_pMU50Synth && m_pMU50Synth != nullptr)
		m_pMU50Synth->SplitDeactivate();
	// MU50 output capture: switching away from MU50 ends the
	// capture at once (the AudioTask tap is also gated on MU50
	// being current, so no other synth's audio can enter the
	// file). The file is finalized by the UI task's next Drain().
	if (pOldSynth == m_pMU50Synth && pNewSynth != m_pMU50Synth)
	{
		COutputCapture::Get().RequestStop();
		CMU50Trace::Get().RequestStop();
	}
	if (pNewSynth == m_pMU50Synth && m_pMU50Synth != nullptr)
		m_pMU50Synth->SplitActivate();
}

void CMT32Pi::SwitchMT32ROMSet(TMT32ROMSet ROMSet)
{
	if (m_pMT32Synth == nullptr)
		return;

	CDiagLog::Get().LogLine("switch romset event=%d", static_cast<unsigned>(ROMSet));

	LOGNOTE("Switching to ROM set %d", static_cast<u8>(ROMSet));
	if (m_pMT32Synth->SwitchROMSet(ROMSet) && m_pCurrentSynth == m_pMT32Synth)
		m_pMT32Synth->ReportStatus();
}

void CMT32Pi::NextMT32ROMSet()
{
	if (m_pMT32Synth == nullptr)
		return;

	LOGNOTE("Switching to next ROM set");

	if (m_pMT32Synth->NextROMSet() && m_pCurrentSynth == m_pMT32Synth)
		m_pMT32Synth->ReportStatus();
}

void CMT32Pi::SwitchSoundFont(size_t nIndex)
{
	if (m_pSoundFontSynth == nullptr)
		return;

	LOGNOTE("Switching to SoundFont %d", nIndex);
	if (m_pSoundFontSynth->SwitchSoundFont(nIndex))
	{
		// Handle any MIDI data that has been queued up while busy
		PurgeMIDIBuffers();

		if (m_pCurrentSynth == m_pSoundFontSynth)
			m_pSoundFontSynth->ReportStatus();
	}
}

void CMT32Pi::DeferSwitchSoundFont(size_t nIndex)
{
	if (m_pSoundFontSynth == nullptr)
		return;

	const char* pName = m_pSoundFontSynth->GetSoundFontManager().GetSoundFontName(nIndex);
	LCDLog(TLCDLogType::Notice, "SF %ld: %s", nIndex, pName ? pName : "- N/A -");
	m_nDeferredSoundFontSwitchIndex = nIndex;
	m_nDeferredSoundFontSwitchTime  = CTimer::Get()->GetTicks();
	m_bDeferredSoundFontSwitchFlag  = true;
}

void CMT32Pi::SetMasterVolume(s32 nVolume)
{
	m_nMasterVolume = Utility::Clamp(nVolume, 0, 100);

	if (m_pMT32Synth)
		m_pMT32Synth->SetMasterVolume(m_nMasterVolume);
	if (m_pSoundFontSynth)
		m_pSoundFontSynth->SetMasterVolume(m_nMasterVolume);
	if (m_pEmuSCSynth)
		m_pEmuSCSynth->SetMasterVolume(m_nMasterVolume);
	if (m_pNukedSC55Synth)
		m_pNukedSC55Synth->SetMasterVolume(m_nMasterVolume);
	if (m_pMU50Synth)
		m_pMU50Synth->SetMasterVolume(m_nMasterVolume);

	if (m_pCurrentSynth == m_pSoundFontSynth || m_pCurrentSynth == m_pEmuSCSynth || m_pCurrentSynth == m_pNukedSC55Synth || m_pCurrentSynth == m_pMU50Synth)
		LCDLog(TLCDLogType::Notice, "Volume: %d", m_nMasterVolume);
}

void CMT32Pi::LEDOn()
{
	m_pActLED->On();
	m_nLEDOnTime = m_pTimer->GetTicks();
	m_bLEDOn = true;
}

void CMT32Pi::LCDLog(TLCDLogType Type, const char* pFormat...)
{
	if (!m_pLCD)
		return;

	char Buffer[256];

	va_list Args;
	va_start(Args, pFormat);
	vsnprintf(Buffer, sizeof(Buffer), pFormat, Args);
	va_end(Args);

	// LCD task hasn't started yet; print directly
	if (Type == TLCDLogType::Startup)
	{
		if (m_pLCD->GetType() == CLCD::TType::Graphical && !m_pConfig->SystemVerbose)
			return;

		u8 nOffsetX = CUserInterface::CenterMessageOffset(*m_pLCD, Buffer);
		m_pLCD->Print(Buffer, nOffsetX, 1, true, true);
	}

	// Let LCD task pick up the message in its next update
	else
		m_UserInterface.ShowSystemMessage(Buffer, Type == TLCDLogType::Spinner);
}

const char* CMT32Pi::GetNetworkDeviceShortName() const
{
	switch (m_pConfig->NetworkMode)
	{
		case CConfig::TNetworkMode::Ethernet:	return "Ether";
		case CConfig::TNetworkMode::WiFi:	return "WiFi";
		default:				return "None";
	}
}

void CMT32Pi::EventHandler(const TEvent& Event)
{
	assert(s_pThis != nullptr);

	// Enqueue event
	s_pThis->m_EventQueue.Enqueue(Event);
}

void CMT32Pi::USBMIDIDeviceRemovedHandler(CDevice* pDevice, void* pContext)
{
	assert(s_pThis != nullptr);

	void** pDevicePointer = reinterpret_cast<void**>(pContext);
	*pDevicePointer = nullptr;

	// Re-enable serial MIDI if not in-use by logger and no other MIDI devices available
	if (s_pThis->m_bSerialMIDIAvailable && !(s_pThis->m_pUSBMIDIDevice || s_pThis->m_pUSBSerialDevice || s_pThis->m_pPisound))
	{
		LOGNOTE("Using serial MIDI interface");
		s_pThis->m_bSerialMIDIEnabled = true;
	}
}

// The following handlers are called from interrupt context, enqueue into ring buffer for main thread
void CMT32Pi::USBMIDIPacketHandler(unsigned nCable, u8* pPacket, unsigned nLength)
{
	IRQMIDIReceiveHandler(pPacket, nLength);
}

void CMT32Pi::IRQMIDIReceiveHandler(const u8* pData, size_t nSize)
{
	assert(s_pThis != nullptr);

	// Enqueue data into ring buffer
	if (s_pThis->m_MIDIRxBuffer.Enqueue(pData, nSize) != nSize)
	{
		static const char* pErrorString = "MIDI overrun error!";
		LOGWARN(pErrorString);
		s_pThis->LCDLog(TLCDLogType::Error, pErrorString);
	}
}

void CMT32Pi::PanicHandler()
{
	if (!s_pThis || !s_pThis->m_pLCD)
		return;

	// Kill UI task
	s_pThis->m_bRunning = false;
	while (!s_pThis->m_bUITaskDone)
		;

	const char* pGuru = "Guru Meditation:";
	u8 nOffsetX = CUserInterface::CenterMessageOffset(*s_pThis->m_pLCD, pGuru);
	s_pThis->m_pLCD->Clear(true);
	s_pThis->m_pLCD->Print(pGuru, nOffsetX, 0, true, true);

	char Buffer[LOGGER_BUFSIZE];
	CLogger::Get()->Read(Buffer, sizeof(Buffer), false);

	// Find last newline
	char* pMessageStart = strrchr(Buffer, '\n');
	if (!pMessageStart)
		return;
	*pMessageStart = '\0';

	// Find second-last newline
	pMessageStart = strrchr(Buffer, '\n');
	if (!pMessageStart)
		return;

	// Skip past timestamp and log source, kill color control characters
	pMessageStart = strstr(pMessageStart, ": ") + 2;
	char* pMessageEnd = strstr(pMessageStart, "\x1B[0m");
	*pMessageEnd = '\0';

	const size_t nMessageLength = strlen(pMessageStart);
	size_t nCurrentScrollOffset = 0;
	const char* pGuruFlash = pGuru;
	bool bFlash = false;

	unsigned int nTicks = CTimer::GetClockTicks();
	unsigned int nPanicStart = nTicks;
	unsigned int nFlashTime = nTicks;
	unsigned int nScrollTime = nTicks;

	const u8 nWidth = s_pThis->m_pLCD->Width();
	const u8 nHeight = s_pThis->m_pLCD->Height();

	// TODO: API for getting width in pixels/characters for a string
	const bool bGraphical = s_pThis->m_pLCD->GetType() == CLCD::TType::Graphical;
	const size_t nCharWidth = bGraphical ? 20 : nWidth;

	while (true)
	{
		s_pThis->m_pLCD->Clear(false);
		nTicks = CTimer::GetClockTicks();

		if (Utility::TicksToMillis(nTicks - nFlashTime) > 1000)
		{
			bFlash = !bFlash;
			nFlashTime = nTicks;
		}

		if (nMessageLength > nCharWidth)
		{
			if (nMessageLength - nCurrentScrollOffset > nCharWidth)
			{
				const unsigned int nTimeout = nCurrentScrollOffset == 0 ? 1500 : 175;
				if (Utility::TicksToMillis(nTicks - nScrollTime) >= nTimeout)
				{
					++nCurrentScrollOffset;
					nScrollTime = nTicks;
				}
			}
			else if (Utility::TicksToMillis(nTicks - nScrollTime) >= 3000)
			{
				nCurrentScrollOffset = 0;
				nScrollTime = nTicks;
			}
		}

		if (Utility::TicksToMillis(nTicks - nPanicStart) > 2 * 60 * 1000)
			break;

		if (!bGraphical)
			pGuruFlash = bFlash ? "" : pGuru;

		u8 nOffsetX = CUserInterface::CenterMessageOffset(*s_pThis->m_pLCD, pGuruFlash);
		s_pThis->m_pLCD->Print(pGuruFlash, nOffsetX, 0, true, false);
		s_pThis->m_pLCD->Print(pMessageStart + nCurrentScrollOffset, 0, 1, true, false);

		if (bGraphical && bFlash)
		{
			s_pThis->m_pLCD->DrawFilledRect(0, 0, nWidth - 1, 1);
			s_pThis->m_pLCD->DrawFilledRect(0, nHeight - 1, nWidth - 1, nHeight - 2);
			s_pThis->m_pLCD->DrawFilledRect(0, 0, 1, nHeight - 1);
			s_pThis->m_pLCD->DrawFilledRect(nWidth - 1, 0, nWidth - 2, nHeight - 1);
		}

		s_pThis->m_pLCD->Flip();
	}

	s_pThis->m_pLCD->Clear(true);
	const char* pMessage = "System halted";
	nOffsetX = CUserInterface::CenterMessageOffset(*s_pThis->m_pLCD, pMessage);
	s_pThis->m_pLCD->Print(pMessage, nOffsetX, 0, true, true);
	pMessage = "Please reboot";
	nOffsetX = CUserInterface::CenterMessageOffset(*s_pThis->m_pLCD, pMessage);
	s_pThis->m_pLCD->Print(pMessage, nOffsetX, 1, true, true);
}

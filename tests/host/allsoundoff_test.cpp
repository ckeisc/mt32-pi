// allsoundoff_test -- CMU50Synth::AllSoundOff force-release regression gate.
//
// The E1M1 hang (Dec 25): a voice frozen in DECAY_DONE at a loud sustain
// level drones forever because the firmware never issues it a release
// (note-off lost in the firmware's voice-table path). The envelope
// step() is a no-op in DECAY_DONE, so only a fresh release write moves
// it. AllSoundOff therefore force-releases all 32 SWP voices directly
// (reg 0x28 bit 7 + reg 0x29 0xff per voice), bypassing the firmware
// table, on top of the CC120/123 it stages into the firmware.
//
// What this pins, end to end through the real engine (CMU50Synth + H8
// firmware + libmu50, split mode):
//   1. A guitar voice keyed on and left unreleased (no note-off: the
//      lost-release shape) decays to DECAY_DONE at a loud level --
//      the frozen state (envelope byte mode DECAY_DONE, level bits
//      < 0x20, i.e. level < 0x800).
//   2. AllSoundOff() silences it: every voice audible before the call
//      reaches silence (envelope level bits >= 0x20) within 2 s, and
//      the rendered PCM falls to digital silence.
//   3. The force-release wrote a release for ALL 32 voices
//      (GetVoiceReleased true for every voice) -- the firmware's
//      CC120/123 path alone would only touch voices in its table.
// The test FAILS if the frozen-state pre-condition is not met (no
// vacuous pass), and it never sends a note-off.
//
// Usage: allsoundoff_test
// ROMs are found via the engstub fatfs mapping (SD:/roms/yamaha ->
// $HOME/roms/yamaha). ~17 s (10 s firmware boot + note + release).
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cmath>
#include <thread>
#include <atomic>
#include <vector>

#include "diaglog.h"
#include "lcd/lcd.h"
#include "synth/mu50synth.h"

namespace {
float g_FloatBuf[1024];

int g_failures = 0;
void Fail(const char* msg) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    ++g_failures;
}

void SendShort(CMU50Synth& synth, unsigned status, unsigned d1, unsigned d2) {
    synth.HandleMIDIShortMessage(status | (d1 << 8) | (d2 << 16));
}

// Render nFrames (in 512-frame blocks) and return the s16 peak over
// the whole span.
int RenderPeak(CMU50Synth& synth, unsigned nFrames) {
    int peak = 0;
    unsigned done = 0;
    while (done < nFrames) {
        const unsigned n = nFrames - done < 512 ? nFrames - done : 512;
        synth.Render(g_FloatBuf, n);
        for (unsigned i = 0; i < n * 2; ++i) {
            float v = g_FloatBuf[i];
            if (v < -1.0f) v = -1.0f;
            if (v > 1.0f) v = 1.0f;
            int s = static_cast<int>(v * 32767.0f);
            int a = s < 0 ? -s : s;
            if (a > peak) peak = a;
        }
        done += n;
    }
    return peak;
}

// Envelope byte helpers (see GetVoiceEnvelopeStatus): mode is the top
// two bits, level bits are the low six (level>>6). Silence is level
// bits >= 0x20 (level >= 0x800); 0xff is DECAY_DONE at max attenuation.
bool EnvAudible(u8 b) { return (b & 0x3f) < 0x20; }
bool EnvFrozenLoud(u8 b) { return (b & 0xc0) == 0xc0 && (b & 0x3f) < 0x20; }
bool EnvSilent(u8 b) { return (b & 0x3f) >= 0x20; }
} // namespace

int main() {
    FILE* logfile = std::fopen("/dev/null", "w");
    CDiagLog::SetLogFile(logfile);

    CMU50Synth synth(48000, 1.0f, TMU50Resampler::Cubic);
    if (!synth.Initialize()) {
        std::fprintf(stderr, "Initialize failed\n");
        return 1;
    }
    synth.SetFilter0277(true);

    std::atomic<bool> stop{false};
    std::thread worker([&] {
        while (!stop.load(std::memory_order_acquire)) {
            synth.PCMTaskIteration();
            std::this_thread::yield();
        }
    });

    // 1. Firmware boot: 10 s of silence, as in xg_render.
    RenderPeak(synth, 10 * 48000);

    // 2. Key on the E1M1 guitar voice: ch2 program 29 (overdrive
    // guitar, the B3's program) then B3 (59) at velocity 100.
    // No note-off is ever sent: this is the lost-release shape.
    SendShort(synth, 0xC1, 29, 0);
    SendShort(synth, 0x91, 59, 100);

    // 3. Wait for the frozen state: a voice in DECAY_DONE at a loud
    // level. Poll for up to 4 s, rendering as we go.
    std::vector<unsigned> frozen;
    double frozenAfterSec = -1.0;
    for (int poll = 0; poll < 8; ++poll) {
        RenderPeak(synth, 48000 / 2);
        frozen.clear();
        for (unsigned v = 0; v < 32; ++v)
            if (EnvFrozenLoud(synth.GetVoiceEnvelopeStatus(v)))
                frozen.push_back(v);
        if (!frozen.empty()) {
            frozenAfterSec = (poll + 1) * 0.5;
            break;
        }
    }
    if (frozen.empty()) {
        std::fprintf(stderr, "pre-condition: no voice reached DECAY_DONE at a loud level after 4 s\n");
        std::fprintf(stderr, "envelope bytes:");
        for (unsigned v = 0; v < 32; ++v)
            std::fprintf(stderr, " %02x", synth.GetVoiceEnvelopeStatus(v));
        std::fprintf(stderr, "\n");
        Fail("frozen-state pre-condition not met");
    } else {
        std::fprintf(stderr, "frozen: %zu voice(s) in DECAY_DONE at loud level after %.1f s:",
                     frozen.size(), frozenAfterSec);
        for (unsigned v : frozen)
            std::fprintf(stderr, " v%u=0x%02x", v, synth.GetVoiceEnvelopeStatus(v));
        std::fprintf(stderr, "\n");
    }

    // All voices audible now (the frozen ones plus any still in
    // ATTACK/DECAY) must reach silence after AllSoundOff.
    std::vector<unsigned> audible;
    for (unsigned v = 0; v < 32; ++v)
        if (EnvAudible(synth.GetVoiceEnvelopeStatus(v)))
            audible.push_back(v);
    if (audible.empty())
        Fail("pre-condition: no audible voice before AllSoundOff");

    // 4. The voice must be audible in PCM before AllSoundOff, or the
    // silence check afterwards proves nothing.
    const int peakBefore = RenderPeak(synth, 48000 / 2);
    std::fprintf(stderr, "pcm peak before AllSoundOff: %d\n", peakBefore);
    if (peakBefore < 1000)
        Fail("pre-condition: voice not audible in PCM before AllSoundOff");

    // 5. AllSoundOff with no note-off. This is the menu "Reset
    // hanging Notes" path (and the engine-switch / disconnect path).
    synth.AllSoundOff();

    // 6. Every audible voice must reach silence within 2 s.
    double silentAfterSec = -1.0;
    for (int poll = 0; poll < 4; ++poll) {
        RenderPeak(synth, 48000 / 2);
        bool allSilent = true;
        for (unsigned v : audible)
            if (!EnvSilent(synth.GetVoiceEnvelopeStatus(v)))
                allSilent = false;
        if (allSilent) {
            silentAfterSec = (poll + 1) * 0.5;
            break;
        }
    }
    if (silentAfterSec < 0.0) {
        std::fprintf(stderr, "voices still audible 2 s after AllSoundOff:");
        for (unsigned v : audible)
            std::fprintf(stderr, " v%u=0x%02x", v, synth.GetVoiceEnvelopeStatus(v));
        std::fprintf(stderr, "\n");
        Fail("voice did not reach silence within 2 s of AllSoundOff");
    } else {
        std::fprintf(stderr, "silent: all %zu audible voice(s) reached silence %.1f s after AllSoundOff\n",
                     audible.size(), silentAfterSec);
        std::fprintf(stderr, "envelope bytes after:");
        for (unsigned v : audible)
            std::fprintf(stderr, " v%u=0x%02x", v, synth.GetVoiceEnvelopeStatus(v));
        std::fprintf(stderr, "\n");
    }

    // 7. The force-release must have written a release for ALL 32
    // voices, not just the sounding ones: the firmware's CC120/123
    // path alone only touches voices in its own table.
    unsigned released = 0;
    for (unsigned v = 0; v < 32; ++v)
        if (synth.GetVoiceReleased(v))
            ++released;
    std::fprintf(stderr, "force-release: %u/32 voices released\n", released);
    if (released != 32)
        Fail("force-release did not cover all 32 voices");

    // 8. PCM must stop droning: after the voice is silent, the output
    // is only the effects tail (reverb), which decays -- unlike the
    // frozen voice, whose level was constant. Require the second
    // 0.5 s window to be at most half the first, and quiet in
    // absolute terms (pre-AllSoundOff peak was 2346).
    const int peakAfterA = RenderPeak(synth, 48000 / 2);
    const int peakAfterB = RenderPeak(synth, 48000 / 2);
    std::fprintf(stderr, "pcm peak after AllSoundOff: first 0.5 s %d, next 0.5 s %d\n",
                 peakAfterA, peakAfterB);
    if (peakAfterB > peakAfterA / 2)
        Fail("PCM not decaying after AllSoundOff (still droning?)");
    if (peakAfterB >= 500)
        Fail("PCM not quiet after AllSoundOff");

    synth.ParkSwp();
    stop.store(true, std::memory_order_release);
    if (worker.joinable()) worker.join();
    std::fclose(logfile);

    if (g_failures != 0) {
        std::fprintf(stderr, "allsoundoff_test: FAIL (%d failures)\n", g_failures);
        return 1;
    }
    std::fprintf(stderr, "allsoundoff_test: PASS (frozen voice silenced, 32/32 released, PCM tail decaying)\n");
    return 0;
}

// Unit tests for the MAME PR #17110 port (swp00_0277 EnvelopeBlock):
//   (1) a new decay target restarts a finished decay (stuck release);
//   (2) after a release, decay speed/level writes are held until key-on
//       (ghost-note hold).
//
// Envelope state is observed through envelope_status(): (mode << 6) |
// (level >> 6), modes ATTACK=0, DECAY=2, DECAY_DONE=3, plus active().
// A sustain of decay level 0x20 reads 0xc8 (DONE, level 0x200); full
// silence reads 0xff (DONE, level 0xfff).
#include "swp00_0277.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>

using namespace libmu50::detail;

namespace {
std::array<std::uint8_t, 64> kRom{};
void fill_rom() { kRom.fill(0x7f); }

// Voice keyed on with a fast attack (0x80, level 0) and decay speed
// 0x70 toward sustain level 0x20: reaches DECAY_DONE at 0x200 in
// well under 200 frames.
void setup_sustain_voice(Swp0277Core& core, int chan) {
    core.set_format(chan, 0x00);
    core.set_address(chan, 0);
    core.set_start(chan, 0);
    core.set_loop(chan, 32);
    core.set_pitch(chan, 0x0800);
    core.set_lpf_info(chan, 0x27ff);
    core.set_lpf_speed(chan, 0);
    core.set_lfo_lamod(chan, 0);
    core.set_lfo_speed(chan, 0);
    core.set_lfo_fmod(chan, 0);
    core.set_attack_speed(chan, 0x80);
    core.set_attack_level(chan, 0);
    core.set_decay_speed(chan, 0x70);
    core.set_decay_level(chan, 0x20);
    core.set_glo_level(chan, 0);
    core.set_pan(chan, 0x80);
    core.set_dry_level(chan, 0);
    core.set_reverb_level(chan, 0);
    core.set_chorus_level(chan, 0);
    core.set_variation_level(chan, 0);
    core.keyon(chan);
}

void render(Swp0277Core& core, int frames) {
    for (int i = 0; i < frames; ++i)
        (void)core.render_one(kRom.data(), kRom.size());
}

// Render until the envelope status equals want, or give up.
bool render_until(Swp0277Core& core, int chan, std::uint8_t want, int max_frames) {
    for (int i = 0; i < max_frames; ++i) {
        if (core.envelope_status(chan) == want)
            return true;
        (void)core.render_one(kRom.data(), kRom.size());
    }
    return core.envelope_status(chan) == want;
}
} // namespace

int main() {
    fill_rom();

    // (a) Stuck release: voice at sustain in DECAY_DONE; the release
    // writes speed 0xfe (bit 7) then level 0xff, with a render in
    // between -- the gap in which the decay against the OLD target
    // finishes (level == limit -> DECAY_DONE) before the new target
    // arrives. Pre-PR the 0xff write was ignored and the note stuck
    // at 0xc8; post-PR it restarts the decay and the level reaches
    // 0xfff (status 0xff, voice inactive).
    {
        Swp0277Core core;
        core.reset();
        setup_sustain_voice(core, 0);
        assert(render_until(core, 0, 0xc8, 5000));
        core.set_decay_speed(0, 0xfe);
        render(core, 1); // decay vs old target finishes -> DECAY_DONE
        // (level may overshoot the 0x200 target by one step, so check
        // the mode bits, not the exact 0xc8 status)
        assert((core.envelope_status(0) >> 6) == 3);
        const std::uint8_t done_status = core.envelope_status(0);
        core.set_decay_level(0, 0xff);
        assert(core.envelope_status(0) == (std::uint8_t)(0x80 | (done_status & 0x3f))); // restarted: DECAY, level untouched
        assert(render_until(core, 0, 0xff, 5000));
        assert(!core.active(0));
        std::printf("(a) stuck release: ok\n");
    }

    // (b) Decay-2 restart: a finished decay-1 (sustain 0x20) restarts
    // toward a new target 0x40 and settles there (status 0xd0).
    {
        Swp0277Core core;
        core.reset();
        setup_sustain_voice(core, 0);
        assert(render_until(core, 0, 0xc8, 5000));
        core.set_decay_level(0, 0x40);
        assert(core.envelope_status(0) == 0x88); // DECAY, level still 0x200
        assert(render_until(core, 0, 0xd0, 5000));
        std::printf("(b) decay-2 restart: ok\n");
    }

    // (c) Ghost-note hold: damp (0xfe/0xff) to silence, then write
    // normal decay speed/level with NO key-on. The writes must be
    // held: live level/mode unchanged (status stays 0xff, inactive)
    // while readback shows the pending values. Key-on then applies
    // them and the voice sounds again at the held sustain.
    {
        Swp0277Core core;
        core.reset();
        setup_sustain_voice(core, 0);
        assert(render_until(core, 0, 0xc8, 5000));
        core.set_decay_speed(0, 0xfe);
        render(core, 1);
        assert((core.envelope_status(0) >> 6) == 3); // finished vs old target
        core.set_decay_level(0, 0xff);
        assert(render_until(core, 0, 0xff, 5000));
        assert(!core.active(0));
        core.set_decay_speed(0, 0x70);
        core.set_decay_level(0, 0x20);
        assert(core.decay_speed(0) == 0x70); // pending readback
        assert(core.decay_level(0) == 0x20); // pending readback
        assert(core.envelope_status(0) == 0xff); // held: still silent
        assert(!core.active(0));
        render(core, 200);
        assert(core.envelope_status(0) == 0xff);
        assert(!core.active(0));
        core.keyon(0); // applies the held settings
        assert(core.decay_speed(0) == 0x70);
        assert(core.decay_level(0) == 0x20);
        assert(core.active(0));
        assert((core.envelope_status(0) >> 6) == 0); // ATTACK
        assert(render_until(core, 0, 0xc8, 5000)); // sounds at sustain
        std::printf("(c) ghost-note hold: ok\n");
    }

    // (d) Same-target level write does NOT restart a finished decay.
    {
        Swp0277Core core;
        core.reset();
        setup_sustain_voice(core, 0);
        assert(render_until(core, 0, 0xc8, 5000));
        core.set_decay_level(0, 0x20); // same target
        assert(core.envelope_status(0) == 0xc8);
        render(core, 100);
        assert(core.envelope_status(0) == 0xc8);
        std::printf("(d) same-target no restart: ok\n");
    }

    // (e) An envelope still moving is unaffected by the restart rule:
    // mid-decay, a new level only retargets (mode stays DECAY, the
    // current level is untouched by the write) and the envelope
    // settles at the new target.
    {
        Swp0277Core core;
        core.reset();
        setup_sustain_voice(core, 0);
        render_until(core, 0, 0x81, 5000); // DECAY, level < 0x200
        const std::uint8_t before = core.envelope_status(0);
        assert((before >> 6) == 2 && (before & 0x3f) < 8);
        core.set_decay_level(0, 0x40);
        assert(core.envelope_status(0) == before); // write moves nothing
        assert(render_until(core, 0, 0xd0, 5000));
        std::printf("(e) moving envelope unaffected: ok\n");
    }

    std::printf("pr17110: all 5 cases passed\n");
    return 0;
}

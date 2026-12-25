// envelope_shadow_test -- EnvelopeShadow (libmu50::EnvelopeShadow,
// Fix 1) regression gate: the core-2 envelope copy must answer
// exactly what a directly-stepped Swp0277Core would answer, at the
// exact sample of the read, for the same register writes and key-on.
//
// What this pins:
//  * Right after key-on the shadow answers the attack-start state
//    (0x3f for attack_level 0xff: mode ATTACK, level at max
//    attenuation -- silent for now, about to sound), the value the
//    old snapshot + KeyOnStatus overlay returned, and which the
//    firmware reads as "already silent" (ch5 release bug, PR #17).
//    Advanced to the read moment (~one block later) the same voice
//    reads as sounding, matching the real core.
//  * 2000 seeded random register sets (attack/decay speeds and
//    levels, including release writes and decay-level restarts):
//    shadow vs core agree at every sampled position. That guards
//    the shadow's write mirroring and its step_envelope_range
//    advance (a swapped setter argument or a wrong sample anchor
//    would fail here); it does NOT independently verify the core's
//    envelope formulas, which are pinned by swp00_0277.cpp's
//    MAME-verbatim assertions and by keyon_test's goldens.
//  * advance_all brings every voice up to date and skips finished
//    envelopes (DECAY_DONE) without changing their status.
//  * reset() restores the never-keyed-on state on all voices.
//
// No ROMs, no MIDI fixtures: pure libmu50, runs anywhere.
#include "libmu50/envelope_shadow.hpp"
#include "swp00_0277.hpp"

#include <cstdint>
#include <cstdio>

using libmu50::EnvelopeShadow;
using libmu50::detail::Swp0277Core;

namespace {

// Fixed-seed splitmix64: the cases are reproducible run to run.
struct Rng {
    std::uint64_t s;
    explicit Rng(std::uint64_t seed) : s(seed) {}
    std::uint64_t next() {
        std::uint64_t z = (s += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    }
    std::uint32_t next_u32() { return static_cast<std::uint32_t>(next() >> 32); }
    std::uint8_t next_u8() { return static_cast<std::uint8_t>(next() >> 56); }
};

int g_failures = 0;

void check(bool ok, const char *what, std::uint32_t a, std::uint32_t b) {
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s (shadow=%02x core=%02x)\n", what,
                    static_cast<unsigned>(a), static_cast<unsigned>(b));
    }
}

// Drive one voice's envelope registers into both the shadow and the
// reference core, at the same sample.
void mirror_regs(EnvelopeShadow &sh, Swp0277Core &core, int chan,
                 std::uint8_t att_spd, std::uint8_t att_lvl,
                 std::uint8_t dec_spd, std::uint8_t dec_lvl,
                 std::uint32_t at) {
    sh.attack_speed_w(chan, att_spd, at);
    sh.attack_level_w(chan, att_lvl, at);
    sh.decay_speed_w(chan, dec_spd, at);
    sh.decay_level_w(chan, dec_lvl, at);
    core.set_attack_speed(chan, att_spd);
    core.set_attack_level(chan, att_lvl);
    core.set_decay_speed(chan, dec_spd);
    core.set_decay_level(chan, dec_lvl);
}

// Core status at sample `to`, having previously been stepped to
// `from` (advances only this voice, like the shadow does).
std::uint8_t core_status_at(Swp0277Core &core, int chan,
                            std::uint32_t from, std::uint32_t to) {
    core.step_envelope_range(chan, from, to);
    return core.envelope_status(chan);
}

} // namespace

int main() {
    // --- 1. Attack-start: the old 0x3f, then sounding one block on.
    // Fast normal attack (attack_speed 0x80|0x7f, attack_level 0xff):
    // at key-on the level is attack_level << 4 = 0xff0, so the status
    // is (ATTACK << 6) | (0xff0 >> 6) = 0x3f. A snapshot taken before
    // the key-on would also say 0x3f (or the pre-key-on DECAY_DONE
    // 0xc0); the firmware reads 0x3f as "already silent". One block
    // (512 samples) later the attack has run and the voice reads as
    // sounding -- and the shadow agrees with the core exactly.
    {
        EnvelopeShadow sh;
        Swp0277Core core;
        sh.reset();
        core.reset();
        const int chan = 3;
        mirror_regs(sh, core, chan, 0xff, 0xff, 0x40, 0x20, 0);
        sh.keyon(chan, 0);
        core.keyon(chan);
        const std::uint8_t at_keyon = sh.envelope_status(chan, 0);
        check(at_keyon == 0x3f, "attack-start status is 0x3f", at_keyon, 0x3f);
        check(at_keyon == core.envelope_status(chan),
              "attack-start shadow == core", at_keyon, core.envelope_status(chan));
        const std::uint8_t at_block = sh.envelope_status(chan, 512);
        const std::uint8_t core_block = core_status_at(core, chan, 0, 512);
        check(at_block == core_block, "one-block shadow == core", at_block, core_block);
        check((at_block & 0x3f) < 0x20, "one-block reads sounding (level < 0x800)",
              at_block, 0);
        std::printf("attack-start: at key-on 0x%02x, one block on 0x%02x\n",
                    static_cast<unsigned>(at_keyon),
                    static_cast<unsigned>(at_block));
    }

    // --- 2. Random comparison: 2000 register sets, several read
    // positions each, including a release write and a decay-level
    // restart mid-flight.
    {
        Rng rng(0x5eed5eed5eed5eedULL);
        int mismatches = 0;
        for (int trial = 0; trial < 2000; ++trial) {
            EnvelopeShadow sh;
            Swp0277Core core;
            sh.reset();
            core.reset();
            const int chan = static_cast<int>(rng.next_u32() % 32);
            const std::uint8_t att_spd = rng.next_u8();
            const std::uint8_t att_lvl = rng.next_u8();
            const std::uint8_t dec_spd = rng.next_u8();
            const std::uint8_t dec_lvl = rng.next_u8();
            mirror_regs(sh, core, chan, att_spd, att_lvl, dec_spd, dec_lvl, 0);
            sh.keyon(chan, 0);
            core.keyon(chan);
            std::uint32_t prev = 0;
            const std::uint32_t reads[] = {0, 1, 7, 64, 512, 2048, 8192};
            for (std::uint32_t to : reads) {
                const std::uint8_t s = sh.envelope_status(chan, to);
                const std::uint8_t c = core_status_at(core, chan, prev, to);
                if (s != c) {
                    if (mismatches < 5)
                        std::printf("FAIL trial %d at=%u shadow=%02x core=%02x "
                                    "(att %02x/%02x dec %02x/%02x)\n",
                                    trial, static_cast<unsigned>(to),
                                    static_cast<unsigned>(s), static_cast<unsigned>(c),
                                    static_cast<unsigned>(att_spd),
                                    static_cast<unsigned>(att_lvl),
                                    static_cast<unsigned>(dec_spd),
                                    static_cast<unsigned>(dec_lvl));
                    ++mismatches;
                }
                prev = to;
            }
            // Release: decay-speed write with bit 7 set at 8192,
            // then a decay-level write (restart path) at 8704.
            const std::uint8_t rel_spd = static_cast<std::uint8_t>(0x80 | rng.next_u8());
            sh.decay_speed_w(chan, rel_spd, 8192);
            core.set_decay_speed(chan, rel_spd);
            const std::uint32_t rel_reads[] = {8704, 12288, 32768};
            for (std::uint32_t to : rel_reads) {
                const std::uint8_t s = sh.envelope_status(chan, to);
                const std::uint8_t c = core_status_at(core, chan, prev, to);
                if (s != c) {
                    if (mismatches < 5)
                        std::printf("FAIL trial %d release at=%u shadow=%02x core=%02x\n",
                                    trial, static_cast<unsigned>(to),
                                    static_cast<unsigned>(s), static_cast<unsigned>(c));
                    ++mismatches;
                }
                prev = to;
            }
            const std::uint8_t new_lvl = rng.next_u8();
            sh.decay_level_w(chan, new_lvl, 32768);
            core.set_decay_level(chan, new_lvl);
            const std::uint8_t s = sh.envelope_status(chan, 40000);
            const std::uint8_t c = core_status_at(core, chan, prev, 40000);
            if (s != c) {
                if (mismatches < 5)
                    std::printf("FAIL trial %d restart at=40000 shadow=%02x core=%02x\n",
                                trial, static_cast<unsigned>(s), static_cast<unsigned>(c));
                ++mismatches;
            }
        }
        if (mismatches) {
            ++g_failures;
            std::printf("FAIL: random comparison: %d mismatches / 2000 trials\n",
                        mismatches);
        } else {
            std::printf("random: 2000 trials, 0 mismatches\n");
        }
    }

    // --- 3. advance_all: every voice up to date, finished envelopes
    // skipped without changing their status.
    {
        EnvelopeShadow sh;
        Swp0277Core core;
        sh.reset();
        core.reset();
        Rng rng(0xabc123ULL);
        for (int chan = 0; chan < 32; ++chan) {
            const std::uint8_t att_spd = rng.next_u8();
            const std::uint8_t att_lvl = rng.next_u8();
            const std::uint8_t dec_spd = rng.next_u8();
            const std::uint8_t dec_lvl = rng.next_u8();
            mirror_regs(sh, core, chan, att_spd, att_lvl, dec_spd, dec_lvl, 0);
            sh.keyon(chan, 0);
            core.keyon(chan);
        }
        sh.advance_all(44100);
        for (int chan = 0; chan < 32; ++chan) {
            const std::uint8_t s = sh.envelope_status(chan, 44100);
            const std::uint8_t c = core_status_at(core, chan, 0, 44100);
            check(s == c, "advance_all voice status == core", s, c);
        }
        // A second advance_all past a finished envelope: the status
        // must not move (step() is a no-op in DECAY_DONE).
        sh.advance_all(88200);
        for (int chan = 0; chan < 32; ++chan) {
            if (!core.envelope_done(chan))
                continue;
            const std::uint8_t s = sh.envelope_status(chan, 88200);
            const std::uint8_t c = core_status_at(core, chan, 44100, 88200);
            check(s == c, "finished envelope unchanged after advance_all", s, c);
        }
        std::printf("advance_all: 32 voices agree at 44100 samples\n");
    }

    // --- 4. reset: all voices back to the never-keyed-on state.
    {
        EnvelopeShadow sh;
        Swp0277Core core;
        sh.reset();
        core.reset();
        mirror_regs(sh, core, 0, 0xff, 0xff, 0x40, 0x20, 0);
        sh.keyon(0, 0);
        core.keyon(0);
        (void)sh.envelope_status(0, 512);
        (void)core_status_at(core, 0, 0, 512);
        sh.reset();
        core.reset();
        for (int chan = 0; chan < 32; ++chan)
            check(sh.envelope_status(chan, 0) == core.envelope_status(chan),
                  "reset voice status == core", sh.envelope_status(chan, 0),
                  core.envelope_status(chan));
        std::printf("reset: 32 voices agree\n");
    }

    if (g_failures) {
        std::printf("envelope_shadow_test: FAIL (%d failures)\n", g_failures);
        return 1;
    }
    std::printf("envelope_shadow_test: PASS\n");
    return 0;
}

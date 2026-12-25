// license:BSD-3-Clause
// envelope_shadow.hpp -- core-2 copy of the 32 SWP00 voice envelopes
// (EnvelopeShadow), Circle-free.
//
// Why: in split mode the firmware (core 2) asks "how loud is voice N
// right now?" (register 0x01, envelope slot) and the answer came from
// a per-block snapshot of the SWP00 core (core 3), plus the KeyOnStatus
// overlay for brand-new notes. The snapshot lags the H8 by up to ~two
// blocks (~10.6 ms), so a read shortly after a key-on could see the
// voice's PREVIOUS state -- typically DECAY_DONE / full attenuation
// 0xFF, exactly what a finished voice looks like -- and the firmware
// could conclude the new note already ended. That is the ch5 release
// bug (Dec 2026): the firmware read 0x3F ("already silent") for a
// just-keyed-on voice, dropped it from its active table and never
// issued the decay-2 / release writes, so the voice droned at full
// level forever. The overlay (KeyOnStatus, settled forward 512
// samples) fixed the ch5 case, but it is a static post-key-on value
// for up to two blocks, not the envelope at the read moment.
//
// What this is: core 2 keeps its own small copy of the 32 envelopes.
// Writes (key-on, attack/decay register writes) are applied to the
// copy at the same point in time as they go to the real chip, and a
// read advances the copy to the exact moment of the read, then
// answers. It runs the core's OWN envelope code (EnvelopeBlock, via
// a private Swp0277Core), so the two should not drift apart. The
// copy only answers envelope-status questions; it generates no
// sound. Filter, volume and pan status still use the snapshot +
// overlay path (OnH8SwpRead, register 0x01 slots 0/2/3/4).
//
// Time base: the shadow is advanced in SWP00 samples (44.1 kHz).
// The caller (CMU50Synth, audio thread) maps an H8 cycle to a shadow
// sample from the last AdvanceH8 publish anchor (H8 cycle <->
// shadow sample at the block end) and passes that sample as `at`.
// Every block, advance_all() brings all 32 copies up to the block
// end, so a long-held note never builds up a big catch-up cost on
// its next read. Finished envelopes (DECAY_DONE) are skipped there;
// step() is a no-op for them anyway.
//
// Known gap: the copy does not know when a non-looping sample, such
// as a drum hit, reaches its end. The real chip moves the envelope
// to the decay stage at that point (StreamingBlock::step returns
// trigger_release and the core calls trigger_release()). The shadow
// has no streaming state and no ROM, so it cannot know. Expect this
// to matter only if the sample ends during its attack; a voice whose
// sample ended reads as still sounding (the safe direction -- the
// firmware will not steal it early, it just reuses it a little
// late). This is a deliberate limitation, not an oversight.
//
// Accuracy note: the shadow's sample clock is anchored to the H8
// cycle at each AdvanceH8 publish, and the H8 runs ahead of the SWP
// core by up to ~two blocks. The shadow therefore answers as if the
// envelope were up to ~two blocks further along than the real chip
// has rendered -- the same direction and magnitude as the old
// overlay's 512-sample settle, and what the firmware expects when
// it polls a few ms after a key-on. For a slowly decaying voice the
// difference is a few level steps (the status byte quantizes
// level>>6); it never reports a voice silent while the chip still
// has it loud, except within that ~two-block window on a fast decay.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace libmu50 {

// Core-2 copy of the 32 SWP00 voice envelopes. Single-threaded by
// design: only the audio thread (core 2) touches it -- the SWP
// thread never does. Not copyable; movable.
class EnvelopeShadow final {
public:
    static constexpr std::size_t kChannels = 32;

    EnvelopeShadow();
    ~EnvelopeShadow();

    EnvelopeShadow(EnvelopeShadow&&) noexcept;
    EnvelopeShadow& operator=(EnvelopeShadow&&) noexcept;
    EnvelopeShadow(const EnvelopeShadow&) = delete;
    EnvelopeShadow& operator=(const EnvelopeShadow&) = delete;

    void reset() noexcept;

    // Mirror a firmware envelope-register write, taking effect at
    // shadow sample `at`. Each advances the voice to `at` first, so
    // a write lands on the envelope state at its own moment.
    void keyon(int chan, std::uint32_t at) noexcept;
    void attack_speed_w(int chan, std::uint8_t v, std::uint32_t at) noexcept;
    void attack_level_w(int chan, std::uint8_t v, std::uint32_t at) noexcept;
    void decay_speed_w(int chan, std::uint8_t v, std::uint32_t at) noexcept;
    void decay_level_w(int chan, std::uint8_t v, std::uint32_t at) noexcept;

    // Envelope status byte for `chan` (EnvelopeBlock::status) as the
    // real chip would report it at shadow sample `at`: advances the
    // voice to `at`, then answers.
    std::uint8_t envelope_status(int chan, std::uint32_t at) noexcept;

    // Bring all voices up to shadow sample `to` (finished DECAY_DONE
    // envelopes skipped). Call once per rendered block.
    void advance_all(std::uint32_t to) noexcept;

    // Shadow sample advance_all() has reached (the block-end sample).
    std::uint32_t sample() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace libmu50

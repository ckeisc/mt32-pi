// sci_test -- SCI receive interrupt re-raise (Fix 2) regression
// gate: the H8 keeps requesting the receive interrupt while bytes
// remain in the SCI receive buffer, and clears it when the buffer
// empties -- real H8 (level-triggered) behavior.
//
// What this pins: two MIDI bytes arriving back-to-back are both
// delivered without waiting for a third byte. Each arrival raised
// one RXI; the second raise was a no-op on the already-set pending
// bit, so after the firmware took the interrupt and read the first
// byte, nothing told it about the second until more MIDI arrived.
// The fix re-raises RXI from the RDR read while bytes remain, and
// clears RXI when the buffer empties, so the firmware cannot re-read
// the same byte from a stale interrupt.
//
// The test drives the SCI1 registers directly (base 0xFFFFB8: SCR
// 0xFFFFBA, SSR 0xFFFFBC, RDR 0xFFFFBD; RXI vector 57) through the
// bus test hooks, with no CPU execution and no firmware ROM -- the
// dummy ROM is never executed, only held. Bytes are injected with
// dbg_sci1_inject_rx (the sci_rx_done path without the baud-rate
// line driver); dbg_take_irq_for_test simulates the CPU taking the
// interrupt, as the firmware's interrupt handler would.
#include "synth/mu50h8.h"

#include <cstdint>
#include <cstdio>

using mu50h8::Mu50H8;

namespace {

constexpr std::uint32_t kSci1Scr = 0xFFFFBA; // SCI1 serial control
constexpr std::uint32_t kSci1Ssr = 0xFFFFBC; // SCI1 serial status
constexpr std::uint32_t kSci1Rdr = 0xFFFFBD; // SCI1 receive data
constexpr int kSci1Rxi = 57;                // SCI1 receive interrupt

constexpr std::uint8_t kScrRie = 0x40; // receive interrupt enable
constexpr std::uint8_t kScrRe  = 0x10; // receiver enable
constexpr std::uint8_t kSsrRdrf = 0x40; // receive data full

int g_failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++g_failures;
        std::printf("FAIL: %s\n", what);
    }
}

} // namespace

int main() {
    // Dummy ROM: never executed (no CPU steps in this test), only
    // held by the H8 object. 512 KB, matching the firmware size the
    // constructor documents.
    static std::uint8_t rom[512 * 1024] = {};
    mu50h8::Hooks hooks{};
    Mu50H8 h8(rom, hooks);
    h8.reset();

    // --- 1. Two bytes back-to-back, both delivered, no third byte.
    // Enable the SCI1 receiver with its receive interrupt.
    h8.dbg_write8(kSci1Scr, static_cast<std::uint8_t>(kScrRie | kScrRe));
    check(!h8.dbg_sci1_rxi_pending(), "no RXI pending before any byte");

    h8.dbg_sci1_inject_rx(0x90); // note-on status
    check(h8.dbg_sci1_rxi_pending(), "RXI pending after first byte");
    check((h8.dbg_read8(kSci1Ssr) & kSsrRdrf) != 0, "RDRF set after first byte");

    h8.dbg_sci1_inject_rx(0x3C); // note number, before any response
    check(h8.dbg_sci1_rxi_pending(), "RXI still pending after second byte");

    h8.dbg_take_irq_for_test(kSci1Rxi); // firmware takes the interrupt
    check(!h8.dbg_sci1_rxi_pending(), "RXI cleared by taking it");
    check(h8.dbg_read8(kSci1Rdr) == 0x90, "first RDR read returns 0x90");
    check(h8.dbg_sci1_rxi_pending(),
          "RXI re-raised after reading first byte with one remaining");
    check((h8.dbg_read8(kSci1Ssr) & kSsrRdrf) != 0,
          "RDRF still set with one byte remaining");

    h8.dbg_take_irq_for_test(kSci1Rxi);
    check(!h8.dbg_sci1_rxi_pending(), "RXI cleared by taking it (2nd)");
    check(h8.dbg_read8(kSci1Rdr) == 0x3C, "second RDR read returns 0x3C");
    check(!h8.dbg_sci1_rxi_pending(),
          "RXI cleared after reading the last byte");
    check((h8.dbg_read8(kSci1Ssr) & kSsrRdrf) == 0,
          "RDRF clear after reading the last byte");

    // --- 2. Single byte: same flow, no re-raise, no stale interrupt.
    h8.dbg_sci1_inject_rx(0x80);
    check(h8.dbg_sci1_rxi_pending(), "RXI pending after single byte");
    h8.dbg_take_irq_for_test(kSci1Rxi);
    check(h8.dbg_read8(kSci1Rdr) == 0x80, "single RDR read returns 0x80");
    check(!h8.dbg_sci1_rxi_pending(), "no RXI after single byte read");
    check(!h8.dbg_sci1_rxi_pending(),
          "no stale RXI after the buffer empties");

    // --- 3. RIE off: a byte arrives but raises nothing; enabling RIE
    // with data waiting raises RXI (the existing SCR-write path),
    // and the re-raise then works as in (1).
    h8.dbg_write8(kSci1Scr, kScrRe); // RIE off, receiver still on
    check(!h8.dbg_sci1_rxi_pending(), "no RXI with RIE off (before byte)");
    h8.dbg_sci1_inject_rx(0xC1);
    check(!h8.dbg_sci1_rxi_pending(), "no RXI with RIE off (after byte)");
    h8.dbg_write8(kSci1Scr, static_cast<std::uint8_t>(kScrRie | kScrRe));
    check(h8.dbg_sci1_rxi_pending(), "RXI raised by enabling RIE with data");
    h8.dbg_take_irq_for_test(kSci1Rxi);
    check(h8.dbg_read8(kSci1Rdr) == 0xC1, "RDR read returns 0xC1");
    check(!h8.dbg_sci1_rxi_pending(), "no RXI after draining the byte");

    if (g_failures) {
        std::printf("sci_test: FAIL (%d failures)\n", g_failures);
        return 1;
    }
    std::printf("sci_test: PASS (two back-to-back bytes both delivered, "
                "RXI re-raised while buffered, cleared when empty)\n");
    return 0;
}

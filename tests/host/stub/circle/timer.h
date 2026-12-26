// Host stub for <circle/timer.h>: steady-clock microseconds.
//
// Host-test hook (capture test only): SetTestTickOffset shifts the
// reported tick by the given microseconds, so a test can jump time
// forward instantly (instead of sleeping for a 5 s / 60 s timeout)
// or place the clock just below the 32-bit wrap (2^32 us = 71.6 min)
// and step across it. Default 0: real steady-clock time. No other
// test uses it, and it changes nothing when left at 0.
#ifndef ENGSTUB_CIRCLE_TIMER_H
#define ENGSTUB_CIRCLE_TIMER_H
#include <chrono>
#include <cstdint>
class CTimer {
public:
  static CTimer *Get() { static CTimer s; return &s; }
  std::uint64_t GetClockTicks() const {
    static const auto t0 = std::chrono::steady_clock::now();
    const std::int64_t nUs = static_cast<std::int64_t>(
      std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - t0).count());
    return static_cast<std::uint64_t>(nUs + TestTickOffset());
  }
  static void SetTestTickOffset(std::int64_t nOffsetUs) { TestTickOffset() = nOffsetUs; }
  static std::int64_t GetTestTickOffset() { return TestTickOffset(); }
private:
  static std::int64_t &TestTickOffset() { static std::int64_t s_nOffsetUs = 0; return s_nOffsetUs; }
};
#endif

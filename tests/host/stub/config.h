// Host stub for "config.h": mu50synth.cpp uses nothing from it
// (sample rate and gain arrive as constructor arguments), but the
// real mu50trace.cpp (used by ramdump_test) reads the trace and
// ramdump flags from CConfig, so a minimal settable CConfig lives
// here. Deliberately separate from tests/host/stub-capture/config.h
// (which also carries OutputCaptureEnabled / AudioSampleRate).
#ifndef ENGSTUB_CONFIG_H
#define ENGSTUB_CONFIG_H
class CConfig {
public:
  static CConfig *Get() { static CConfig s; return &s; }
  bool MU50TraceEnabled = false;
  bool MU50RamDumpEnabled = false;
  bool MU50PairsEnabled = false;
};
#endif

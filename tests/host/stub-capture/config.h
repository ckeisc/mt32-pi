// Host stub for "config.h" (capture test only): the fields
// outputcapture.cpp reads, settable by the test. Deliberately
// separate from tests/host/stub/config.h (empty): the capture
// test needs a real CConfig with OutputCaptureEnabled and
// AudioSampleRate.
#ifndef CAPTURE_STUB_CONFIG_H
#define CAPTURE_STUB_CONFIG_H
class CConfig {
public:
  static CConfig *Get() { static CConfig s; return &s; }
  bool OutputCaptureEnabled = false;
  bool MU50TraceEnabled = false;
  bool MU50RamDumpEnabled = false;
  bool MU50PairsEnabled = false;
  int AudioSampleRate = 48000;
};
#endif

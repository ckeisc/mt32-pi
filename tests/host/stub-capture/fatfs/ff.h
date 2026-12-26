// Host stub for <fatfs/ff.h> (capture test only): write-capable
// minimal FatFs over stdio. Maps "SD:/<name>" onto
// $MU50_CAPTURE_TEST_DIR/<name> (default: the working directory).
// Only the API subset outputcapture.cpp uses is implemented
// (f_open / f_write / f_lseek / f_sync / f_close). Deliberately
// separate from tests/host/stub/fatfs/ff.h, which is read-only and
// maps SD:/ onto the ROM tree -- the capture test must not write
// into the ROM tree.
//
// Test hooks (env vars, read on every call): setting
// MU50_CAPTURE_TEST_FAIL_OPEN=1 makes f_open fail with
// FR_DISK_ERR; MU50_CAPTURE_TEST_FAIL_WRITES=1 makes f_write fail
// the same way. Lets the test simulate an SD card error mid-
// recording. FA_CREATE_NEW is the exclusive-create mode the
// numbered-file open uses (fails with FR_EXIST when the file
// already exists, so a recording never overwrites an earlier one).
#ifndef CAPTURE_STUB_FATFS_FF_H
#define CAPTURE_STUB_FATFS_FF_H
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
typedef unsigned char BYTE;
typedef unsigned int UINT;
typedef std::uint32_t FSIZE_t;
typedef int FRESULT;
#define FR_OK 0
#define FR_DISK_ERR 1
#define FR_NO_FILE 4
#define FR_EXIST 8
#define FA_READ 0x01
#define FA_WRITE 0x02
#define FA_CREATE_NEW 0x04
#define FA_CREATE_ALWAYS 0x08
#define FA_OPEN_ALWAYS 0x10
struct FIL {
  FILE *fp;
};
namespace capturestub {
inline void capture_path(const char *pPath, char *pOut, size_t nOut) {
  const char *base = std::strrchr(pPath, '/');
  const char *name = base ? base + 1 : pPath;
  const char *dir = std::getenv("MU50_CAPTURE_TEST_DIR");
  if (dir && dir[0])
    std::snprintf(pOut, nOut, "%s/%s", dir, name);
  else
    std::snprintf(pOut, nOut, "%s", name);
}
} // namespace capturestub
inline FRESULT f_open(FIL *pFile, const char *pPath, BYTE nMode) {
  char local[1024];
  capturestub::capture_path(pPath, local, sizeof local);
  if (std::getenv("MU50_CAPTURE_TEST_FAIL_OPEN") != nullptr)
    return FR_DISK_ERR;
  if (nMode & FA_CREATE_NEW) {
    // Exclusive create: fails when the file already exists.
    // (stdio "x" mode; EEXIST maps to FR_EXIST, anything else
    // to FR_DISK_ERR.)
    pFile->fp = std::fopen(local, "wx");
    if (pFile->fp)
      return FR_OK;
    return errno == EEXIST ? FR_EXIST : FR_DISK_ERR;
  }
  if (nMode & FA_OPEN_ALWAYS) {
    // Open existing for append, or create: "r+b" fails when the
    // file does not exist yet, so fall back to "wb" then.
    pFile->fp = std::fopen(local, "r+b");
    if (!pFile->fp) pFile->fp = std::fopen(local, "wb");
    return pFile->fp ? FR_OK : FR_DISK_ERR;
  }
  const char *pModeStr = "wb";
  if (nMode & FA_WRITE) {
    // FA_CREATE_ALWAYS truncates; plain FA_WRITE does not.
    pModeStr = (nMode & FA_CREATE_ALWAYS) ? "wb" : "r+b";
  } else {
    pModeStr = "rb";
  }
  pFile->fp = std::fopen(local, pModeStr);
  return pFile->fp ? FR_OK : FR_DISK_ERR;
}
inline FRESULT f_write(FIL *pFile, const void *pBuffer, UINT nBytes, UINT *pWritten) {
  if (std::getenv("MU50_CAPTURE_TEST_FAIL_WRITES") != nullptr)
  {
    if (pWritten)
      *pWritten = 0;
    return FR_DISK_ERR;
  }
  size_t n = std::fwrite(pBuffer, 1, nBytes, pFile->fp);
  if (pWritten) *pWritten = static_cast<UINT>(n);
  // Flush every write: the test reads the file back through a
  // separate handle mid-capture (placeholder header, growth),
  // so the bytes must be visible immediately, not only at
  // f_sync/f_close. (Real FatFs buffers a sector until sync;
  // nothing in the code under test depends on that delay.)
  std::fflush(pFile->fp);
  return n == nBytes ? FR_OK : FR_DISK_ERR;
}
inline FRESULT f_lseek(FIL *pFile, FSIZE_t nOffset) {
  return std::fseek(pFile->fp, static_cast<long>(nOffset), SEEK_SET) == 0 ? FR_OK : FR_DISK_ERR;
}
// f_size: the real FatFs defines it as a macro over the file
// object; here it is the stdio equivalent (used by the trace's
// append open to seek to the end of an existing log).
inline FSIZE_t f_size(FIL *pFile) {
  if (!pFile->fp) return 0;
  long cur = std::ftell(pFile->fp);
  std::fseek(pFile->fp, 0, SEEK_END);
  long sz = std::ftell(pFile->fp);
  std::fseek(pFile->fp, cur, SEEK_SET);
  return static_cast<FSIZE_t>(sz);
}
inline FRESULT f_sync(FIL *pFile) {
  return std::fflush(pFile->fp) == 0 ? FR_OK : FR_DISK_ERR;
}
inline FRESULT f_close(FIL *pFile) {
  if (pFile->fp) std::fclose(pFile->fp);
  pFile->fp = nullptr;
  return FR_OK;
}
#endif

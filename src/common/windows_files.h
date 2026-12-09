#pragma once

// Windows calls the library code needs, in a file of their own so that
// <windows.h> stays out of the unity files.
#if defined(_WIN32)
namespace atlas::windows_files {
  // Whether two existing paths are on one volume: a drive, a share
  // (\\server\share) or a volume mounted in a folder. False when either
  // cannot be read.
  bool sameVolume(const wchar_t* a, const wchar_t* b);

  // Whether process `pid` may still be running: false only when Windows says
  // it has ended or does not exist.
  bool processMayBeRunning(unsigned long pid);
}
#endif

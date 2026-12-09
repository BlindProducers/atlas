#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "windows_files.h"

namespace atlas::windows_files {
  bool sameVolume(const wchar_t* a, const wchar_t* b) {
    // The volume's root as the path reaches it, with its backslash: C:\,
    // C:\Mounts\Samples\ or \\server\share\.
    wchar_t root_a[MAX_PATH + 1];
    wchar_t root_b[MAX_PATH + 1];
    return GetVolumePathNameW(a, root_a, MAX_PATH + 1) && GetVolumePathNameW(b, root_b, MAX_PATH + 1) &&
           CompareStringOrdinal(root_a, -1, root_b, -1, TRUE) == CSTR_EQUAL;
  }

  bool processMayBeRunning(unsigned long pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (process == nullptr)
      return GetLastError() != ERROR_INVALID_PARAMETER;   // refused: it runs, as someone else
    DWORD code = 0;
    const bool running = !GetExitCodeProcess(process, &code) || code == STILL_ACTIVE;
    CloseHandle(process);
    return running;
  }
}
#endif

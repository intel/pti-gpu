//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <windows.h>

BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    char path[32768];
    DWORD size = GetEnvironmentVariableA("UNITRACE_TEST_DECOY_MARKER", path, sizeof(path));
    if (size > 0 && size < sizeof(path)) {
      HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
      if (file != INVALID_HANDLE_VALUE) {
        DWORD written;
        WriteFile(file, "decoy loaded", 12, &written, nullptr);
        CloseHandle(file);
      }
    }
  }
  return TRUE;
}

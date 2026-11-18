//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#include <tlhelp32.h>
#include "src/utils/library_loader.h"
#else
#include <sys/wait.h>
#include "utils/unilogger.h"
#endif

static void Require(bool ok, const char* message) {
  if (!ok) {
    throw std::runtime_error(message);
  }
}

#ifdef _WIN32
static void CheckTempAcl() {
  char path[32768];
  DWORD length = GetEnvironmentVariableA("UNITRACE_DataDir", path, sizeof(path));
  Require(length > 0 && length < sizeof(path), "private data directory is missing");
  HANDLE token = nullptr;
  Require(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token), "OpenProcessToken");
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<unsigned char> user(size);
  BOOL token_ok = GetTokenInformation(token, TokenUser, user.data(), size, &size);
  CloseHandle(token);
  Require(token_ok != FALSE, "GetTokenInformation");
  PSID user_sid = reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid;
  unsigned char system_sid[SECURITY_MAX_SID_SIZE], admin_sid[SECURITY_MAX_SID_SIZE];
  size = sizeof(system_sid);
  Require(CreateWellKnownSid(WinLocalSystemSid, nullptr, system_sid, &size), "SYSTEM SID");
  size = sizeof(admin_sid);
  Require(CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admin_sid, &size), "Administrators SID");

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  PACL dacl = nullptr;
  PSID owner = nullptr;
  Require(GetNamedSecurityInfoA(path, SE_FILE_OBJECT,
                                DACL_SECURITY_INFORMATION | OWNER_SECURITY_INFORMATION,
                                &owner, nullptr, &dacl, nullptr, &descriptor) == ERROR_SUCCESS,
          "GetNamedSecurityInfo");
  SECURITY_DESCRIPTOR_CONTROL control = 0;
  DWORD revision = 0;
  bool ok = GetSecurityDescriptorControl(descriptor, &control, &revision) &&
            (control & SE_DACL_PROTECTED) && dacl != nullptr &&
            (EqualSid(owner, user_sid) || EqualSid(owner, admin_sid));
  bool user_allowed = false, system_allowed = false, admin_allowed = false;
  if (dacl != nullptr) {
    for (DWORD i = 0; i < dacl->AceCount; ++i) {
      void* entry = nullptr;
      if (!GetAce(dacl, i, &entry)) {
        ok = false;
        break;
      }
      auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(entry);
      if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) {
        ok = false;
        continue;
      }
      PSID sid = &ace->SidStart;
      const bool is_user = EqualSid(sid, user_sid);
      const bool is_system = EqualSid(sid, system_sid);
      const bool is_admin = EqualSid(sid, admin_sid);
      ok = ok && (is_user || is_system || is_admin) &&
           !(ace->Header.AceFlags & INHERITED_ACE) &&
           (ace->Header.AceFlags & (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE)) ==
               (OBJECT_INHERIT_ACE | CONTAINER_INHERIT_ACE) &&
           (ace->Mask & FILE_ALL_ACCESS) == FILE_ALL_ACCESS;
      user_allowed |= is_user;
      system_allowed |= is_system;
      admin_allowed |= is_admin;
    }
  }
  LocalFree(descriptor);
  Require(ok && user_allowed && system_allowed && admin_allowed,
          "temporary directory must have a protected user/SYSTEM/Administrators DACL");
  std::cout << "DATA_DIR=" << path << std::endl;
}

static void ListMatchingProcesses(const char* expected_path) {
  const std::string path(expected_path);
  const std::string name = path.substr(path.find_last_of("\\/") + 1);
  HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  Require(snapshot != INVALID_HANDLE_VALUE, "process snapshot");
  PROCESSENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  for (BOOL more = Process32First(snapshot, &entry); more; more = Process32Next(snapshot, &entry)) {
    if (_stricmp(entry.szExeFile, name.c_str()) != 0) continue;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
    if (process == nullptr) {
      CloseHandle(snapshot);
      Require(false, "cannot inspect a matching test process");
    }
    char image[32768];
    DWORD size = sizeof(image);
    BOOL found = QueryFullProcessImageNameA(process, 0, image, &size);
    CloseHandle(process);
    if (!found) {
      CloseHandle(snapshot);
      Require(false, "cannot resolve a matching test process");
    }
    if (_stricmp(image, expected_path) == 0) {
      std::cout << entry.th32ProcessID << '\n';
    }
  }
  CloseHandle(snapshot);
}
#endif

int main(int argc, char** argv) {
  try {
#ifdef _WIN32
    if (argc == 3 && std::string(argv[1]) == "--processes") {
      ListMatchingProcesses(argv[2]);
      return 0;
    }
    if (argc == 3 && std::string(argv[1]) == "--load-library") {
      LibraryLoader library(argv[2]);
      std::cout << "PROBE_OK" << std::endl;
      return 0;
    }
    Require(argc == 2, "expected --inspect-library or --inspect-temp");
    const std::string mode(argv[1]);
    Require(mode == "--inspect-library" || mode == "--inspect-temp", "unknown probe mode");
    HMODULE collector = GetModuleHandleA("unitrace_tool.dll");
    Require(collector != nullptr, "collector was not loaded");
    char module[32768];
    DWORD length = GetModuleFileNameA(collector, module, sizeof(module));
    Require(length > 0 && length < sizeof(module), "collector module path");
    std::cout << "LOADED_COLLECTOR=" << module << std::endl;
    if (mode == "--inspect-temp") CheckTempAcl();
#else
    if (argc == 4 && std::string(argv[1]) == "--fork-log") {
      UniLogger logger(argv[2], true);
      logger.Log("parent\n");
      pid_t child = fork();
      Require(child >= 0, "fork");
      if (child == 0) {
        logger.ReopenAfterFork(argv[3]);
        if (!logger.IsLogToFile()) _exit(1);
        logger.Log("child\n");
        logger.Close();
        _exit(0);
      }
      int status = 0;
      Require(waitpid(child, &status, 0) == child, "waitpid");
      logger.Close();
      Require(WIFEXITED(status) && WEXITSTATUS(status) == 0, "forked logger failed");
      return 0;
    }
    Require(argc == 3, "expected --log FILE or --directory DIR");
    if (std::string(argv[1]) == "--directory") {
      Require(UniLogger::CreatePrivateDirectory(argv[2]), "refused output directory");
    } else {
      Require(std::string(argv[1]) == "--log", "unknown probe mode");
      UniLogger logger(argv[2]);
      logger.Log("security probe\n");
      logger.Close();
    }
#endif
    std::cout << "PROBE_OK" << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "[ERROR] " << error.what() << std::endl;
    return 1;
  }
}

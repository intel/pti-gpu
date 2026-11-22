// ==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef UTILS_LIBRARY_LOADER_H_
#define UTILS_LIBRARY_LOADER_H_

#include <stdexcept>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

class LibraryLoader {
 public:
  using SymHandle = void*;
#if defined(_WIN32)
  using Handle = HMODULE;
#else
  using Handle = void*;
#endif
  LibraryLoader() {}

  explicit LibraryLoader(const std::string& lib_name) {
#if defined(_WIN32)
    handle_ = LoadWindowsLibrary(lib_name);
#else
    handle_ = dlopen(lib_name.c_str(), RTLD_NOW);
#endif
    if (!handle_) {
#if defined(_WIN32)
      throw std::system_error(GetLastError(), std::system_category());
#else
      throw std::runtime_error(dlerror());
#endif
    }
  }

  LibraryLoader(const LibraryLoader&) = delete;
  LibraryLoader(LibraryLoader&& other) { std::swap(other.handle_, handle_); }
  LibraryLoader& operator=(const LibraryLoader&) = delete;
  LibraryLoader& operator=(LibraryLoader&& other) {
    if (this != &other) {
      std::swap(other.handle_, handle_);
    }
    return *this;
  }

  template <typename T>
  [[nodiscard]] T GetSymbol(const char* sym_name) {
    static_assert(std::is_pointer<T>::value);
#if defined(_WIN32)
    auto sym_addr = GetProcAddress(handle_, sym_name);
#else
    auto sym_addr = dlsym(handle_, sym_name);
#endif
    return reinterpret_cast<T>(reinterpret_cast<SymHandle>(sym_addr));
  }

  virtual ~LibraryLoader() {
    if (handle_) {
#if defined(_WIN32)
      [[maybe_unused]] auto result = FreeLibrary(handle_);
#else
      [[maybe_unused]] auto result = dlclose(handle_);
#endif
    }
  }

 private:
#if defined(_WIN32)
  // True for drive-letter or UNC paths.
  static bool IsFullyQualified(const std::string& path) {
    return (path.size() >= 3 && path[1] == ':' && (path[2] == '\\' || path[2] == '/')) ||
           (path.size() >= 2 && path[0] == '\\' && path[1] == '\\');
  }

  // %PATH% with only fully qualified entries; relative ones (".", "bin", "\\x", "C:x")
  // would otherwise resolve against the current directory of the profiled process.
  static std::string SafePathEnv() {
    std::vector<char> buf(32768);
    DWORD len = GetEnvironmentVariableA("PATH", buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
      return {};
    }
    std::string out;
    const std::string env(buf.data(), len);
    for (size_t b = 0, e; b <= env.size(); b = e + 1) {
      e = env.find(';', b);
      if (e == std::string::npos) e = env.size();
      std::string dir = env.substr(b, e - b);
      if (dir.size() >= 2 && dir.front() == '"' && dir.back() == '"') {
        dir = dir.substr(1, dir.size() - 2);
      }
      if (IsFullyQualified(dir)) {
        if (!out.empty()) out += ';';
        out += dir;
      }
    }
    return out;
  }

  // Resolves lib_name against the fully qualified %PATH% entries only; "" if not found.
  static std::string FindOnPath(const std::string& lib_name) {
    const std::string path = SafePathEnv();
    if (path.empty()) {
      return {};
    }
    char resolved[MAX_PATH];
    DWORD found = SearchPathA(path.c_str(), lib_name.c_str(), nullptr,
                               static_cast<DWORD>(sizeof(resolved)), resolved, nullptr);
    if (found == 0 || found >= sizeof(resolved)) {
      return {};
    }
    return resolved;
  }

  // Loads without the default DLL search order (CWE-427); nullptr on failure.
  static HMODULE LoadWindowsLibrary(const std::string& lib_name) {
    // DLL_LOAD_DIR is only valid with a fully qualified name.
    DWORD flags = LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    if (IsFullyQualified(lib_name)) {
      flags |= LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR;
    }
    HMODULE handle = LoadLibraryExA(lib_name.c_str(), nullptr, flags);
    if (handle) {
      return handle;
    }
    // SearchPath->LoadLibrary is safe here: the result is fully qualified and loaded
    // with DEFAULT_DIRS | DLL_LOAD_DIR, never via the default search order.
    std::string on_path = FindOnPath(lib_name);
    if (on_path.empty()) {
      return nullptr;
    }
    return LoadLibraryExA(on_path.c_str(), nullptr,
                          LOAD_LIBRARY_SEARCH_DEFAULT_DIRS | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
  }
#endif

  Handle handle_ = nullptr;
};

#endif

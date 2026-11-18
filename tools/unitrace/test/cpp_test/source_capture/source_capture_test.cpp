//==============================================================
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Unit test of SourceCapture (--capture-source): the files a kernel's line table
// names are copied beside the report under short unique names, and sources.json
// maps each recorded path to its copy. Works in a temporary directory, no GPU.

#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "source_capture.h"

namespace fs = CXX_STD_FILESYSTEM_NAMESPACE;

static int failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << "[FAILED] " << __FILE__ << ":" << __LINE__ << ": " #cond      \
                << std::endl;                                                    \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// Writes text to path, creating its folders.
static void WriteFile(const fs::path& path, const std::string& text) {
  fs::create_directories(path.parent_path());
  std::ofstream out(path.string(), std::ios::out | std::ios::binary);
  out << text;
}

// The file's text, or "" when it cannot be read.
static std::string ReadFile(const fs::path& path) {
  std::ifstream in(path.string(), std::ios::in | std::ios::binary);
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// One kernel's line table, as far as the capture reads it: only the file names.
static std::vector<SourceLocation> Names(const std::vector<std::string>& files) {
  std::vector<SourceLocation> locations;
  for (const std::string& file : files) {
    SourceLocation location;
    location.file_path_ = file;
    locations.push_back(location);
  }
  return locations;
}

// Whether the manifest maps recorded to copy.
static bool Maps(const std::string& manifest, const std::string& recorded, const std::string& copy) {
  return manifest.find(JsonString(recorded) + ": " + JsonString(copy)) != std::string::npos;
}

// The copy the manifest maps recorded to, or "" when there is none. Copies in this
// test hold no quote or backslash, so the value ends at the next quote.
static std::string CopyOf(const std::string& manifest, const std::string& recorded) {
  const std::string key = JsonString(recorded) + ": \"";
  const size_t at = manifest.find(key);
  if (at == std::string::npos) {
    return "";
  }
  const size_t begin = at + key.size();
  return manifest.substr(begin, manifest.find('"', begin) - begin);
}

// ASCII lower case, as a case-insensitive file system would compare two names.
static std::string Lower(std::string text) {
  for (char& c : text) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return text;
}

int main() {
  std::error_code ec;
  const fs::path root =
      fs::temp_directory_path() / ("source_capture_test." + std::to_string(utils::GetPid()));
  fs::remove_all(root, ec);
  const fs::path result_dir = root / "result";
  fs::create_directories(result_dir);

  // Sources: two kernel.cpp that must stay apart, one file recorded two ways, a
  // header named by two kernels, two names that differ only by case, a folder named
  // like the manifest, and two names that cannot be copied.
  const fs::path a = root / "a" / "x" / "kernel.cpp";
  const fs::path b = root / "b" / "x" / "kernel.cpp";
  const fs::path main_cpp = root / "proj" / "main.cpp";
  const fs::path header = root / "lib" / "sycl" / "handler.hpp";
  const fs::path upper = root / "c" / "SYCL" / "h.hpp";
  const fs::path lower = root / "d" / "sycl" / "h.hpp";
  const fs::path reserved = root / "w" / "sources.json" / "k.cl";
  const fs::path missing = root / "missing" / "none.cl";
  const fs::path folder = root / "a";  // a directory, not a file
  WriteFile(a, "A\n");
  WriteFile(b, "B\n");
  WriteFile(main_cpp, "main\n");
  WriteFile(header, "H\n");
  WriteFile(upper, "C\n");
  WriteFile(lower, "D\n");
  WriteFile(reserved, "K\n");
#ifndef _WIN32
  // Two names in one folder that differ only by case: folders cannot tell them apart,
  // so each gets a number. A case-insensitive file system cannot hold both, hence Linux only.
  const fs::path upper_same = root / "e" / "Foo.h";
  const fs::path lower_same = root / "e" / "foo.h";
  WriteFile(upper_same, "F1\n");
  WriteFile(lower_same, "F2\n");
#endif /* _WIN32 */

  // A relative name resolves against the working directory, the application's at launch.
  fs::current_path(root / "proj", ec);
  CHECK(!ec);

  // The launcher's environment: a result directory and the flag.
  utils::SetEnv("UNITRACE_UseResultDirectory", "1");
  utils::SetEnv("UNITRACE_ResultDirectory", result_dir.string().c_str());
  utils::SetEnv("UNITRACE_CaptureSource", "1");
  CHECK(SourceCapture::Enabled());
  LoggerFactory* factory = LoggerFactory::Create(utils::GetPid());

  SourceCapture capture;
  capture.Add(Names({a.string(), header.string(), "main.cpp"}));
  capture.Add(Names({b.string(), "./main.cpp", header.string()}));
  capture.Add(Names({upper.string(), lower.string(), reserved.string()}));
  capture.Add(Names({missing.string(), folder.string(), ""}));
#ifndef _WIN32
  capture.Add(Names({upper_same.string(), lower_same.string()}));
#endif /* _WIN32 */
  capture.Finalize(*factory);

  // The src directory sits in the run's folder, <result>/<app>.<pid>.
  fs::path src;
  for (const auto& entry : fs::directory_iterator(result_dir)) {
    if (fs::is_directory(entry.path(), ec)) {
      src = entry.path() / "src";
    }
  }
  CHECK(!src.empty() && fs::is_directory(src, ec));

  // Copies: parent folder and file, more folders only on a clash.
  CHECK(ReadFile(src / "a" / "x" / "kernel.cpp") == "A\n");
  CHECK(ReadFile(src / "b" / "x" / "kernel.cpp") == "B\n");
  CHECK(!fs::exists(src / "x" / "kernel.cpp", ec));
  CHECK(ReadFile(src / "proj" / "main.cpp") == "main\n");
  CHECK(ReadFile(src / "sycl" / "handler.hpp") == "H\n");
  // Names that differ only by case clash, since the result may be read where case is ignored.
  CHECK(ReadFile(src / "c" / "SYCL" / "h.hpp") == "C\n");
  CHECK(ReadFile(src / "d" / "sycl" / "h.hpp") == "D\n");
  // The manifest's name is reserved, so the folder named like it moves aside.
  CHECK(ReadFile(src / "w" / "sources.json" / "k.cl") == "K\n");
  CHECK(fs::is_regular_file(src / "sources.json", ec));
  // Not copied: a file that is not there, a folder, an empty name.
  CHECK(!fs::exists(src / "missing" / "none.cl", ec));

  // The manifest maps every recorded spelling to its copy, and nothing else.
  const std::string manifest = ReadFile(src / "sources.json");
  CHECK(manifest.find("\"schemaVersion\": 1") != std::string::npos);
  CHECK(Maps(manifest, a.string(), "a/x/kernel.cpp"));
  CHECK(Maps(manifest, b.string(), "b/x/kernel.cpp"));
  CHECK(Maps(manifest, "main.cpp", "proj/main.cpp"));
  CHECK(Maps(manifest, "./main.cpp", "proj/main.cpp"));
  CHECK(Maps(manifest, header.string(), "sycl/handler.hpp"));
  CHECK(Maps(manifest, upper.string(), "c/SYCL/h.hpp"));
  CHECK(Maps(manifest, lower.string(), "d/sycl/h.hpp"));
  CHECK(Maps(manifest, reserved.string(), "w/sources.json/k.cl"));
  CHECK(manifest.find(JsonString(missing.string())) == std::string::npos);
  CHECK(manifest.find(JsonString(folder.string())) == std::string::npos);
#ifndef _WIN32
  // The two case-only names: both copied, named apart even without case, both in e/.
  const std::string copy_f1 = CopyOf(manifest, upper_same.string());
  const std::string copy_f2 = CopyOf(manifest, lower_same.string());
  CHECK(!copy_f1.empty() && !copy_f2.empty());
  CHECK(Lower(copy_f1) != Lower(copy_f2));
  CHECK(copy_f1.find("e/Foo") != std::string::npos && copy_f2.find("e/foo") != std::string::npos);
  CHECK(ReadFile(src / copy_f1) == "F1\n");
  CHECK(ReadFile(src / copy_f2) == "F2\n");
#endif /* _WIN32 */

  // A second Finalize() with nothing new changes nothing.
  capture.Finalize(*factory);
  CHECK(ReadFile(src / "sources.json") == manifest);

  fs::current_path(fs::temp_directory_path(), ec);
  fs::remove_all(root, ec);
  if (failures == 0) {
    std::cout << "[PASSED] source_capture_test" << std::endl;
  }
  return failures;
}

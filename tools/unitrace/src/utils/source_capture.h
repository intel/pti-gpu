//==============================================================
// Copyright (C) 2026 Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================
//
// Kernel Source Capture (--capture-source)
//
// Copies the source files the sampled kernels' line tables name into the run's "src"
// directory, so the stall report can be read against the text that was compiled even
// after the sources change.
//
// Layout: a copy is named by its file and parent folder, and gets more parent folders
// only when two different files would otherwise share a name (a number when the folders
// run out, as for two names differing only by case). Short, stable between runs, and
// independent of where the sources or the toolchain are installed:
//
//   /home/me/proj/gemm/kernel.cpp              -> src/gemm/kernel.cpp
//   /home/me/proj/conv/kernel.cpp              -> src/conv/kernel.cpp
//   /opt/intel/oneapi/.../sycl/accessor.hpp    -> src/sycl/accessor.hpp
//   /home/me/a/x/k.cpp and /home/me/b/x/k.cpp  -> src/a/x/k.cpp and src/b/x/k.cpp
//
// src/sources.json maps each recorded path, spelled as the report and the .asm files
// spell it, to its copy. Names depend on the whole set, so Add() collects and
// Finalize() copies.
//
// The names come from the module binary, so they are trusted only as far as opening a
// regular file for reading. A copy is named after the file's canonical path (symbolic
// links, "." and ".." resolved by the OS), so it is always inside src/ and two spellings
// of one file are one copy. The copies and the manifest are written with UniLogger's
// symbolic-link policy, so a link planted in a shared output directory is refused.
//
//==============================================================

#ifndef UNITRACE_UTILS_SOURCE_CAPTURE_H_
#define UNITRACE_UTILS_SOURCE_CAPTURE_H_

#ifndef CXX_STD_FILESYSTEM_NAMESPACE
#if CXX_STD_FILESYSTEM_EXPERIMENTAL
#include <experimental/filesystem>
#define CXX_STD_FILESYSTEM_NAMESPACE std::experimental::filesystem
#else /* CXX_STD_FILESYSTEM_EXPERIMENTAL */
#include <filesystem>
#define CXX_STD_FILESYSTEM_NAMESPACE std::filesystem
#endif /* CXX_STD_FILESYSTEM_EXPERIMENTAL */
#endif /* CXX_STD_FILESYSTEM_NAMESPACE */

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <vector>

#ifdef __linux__
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif /* __linux__ */

#include "logger_factory.h"
#include "source_resolver.h"
#include "utils_host.h"

// Larger files are not copied: no source file is this big, and the name is the module's.
constexpr uint64_t kMaxCapturedSourceBytes = 16ull * 1024 * 1024;

// The manifest in the src directory: recorded path -> copy.
constexpr const char* kSourcesManifestName = "sources.json";

// How many trailing path segments a copy is named by before any clash: the file and
// its parent folder.
constexpr size_t kCopyNameSegments = 2;

// A cap on how many rounds the naming loop may run.
constexpr size_t kMaxNamingPasses = 256;

class SourceCapture {
 public:
  // Whether --capture-source was given.
  static bool Enabled() { return utils::GetEnv("UNITRACE_CaptureSource") == "1"; }

  // Stores the files that one kernel's line table names.
  void Add(const std::vector<SourceLocation>& locations) {
    for (const SourceLocation& location : locations) {
      if (!location.file_path_.empty()) {
        files_.insert(location.file_path_);
      }
    }
  }

  // Copies every file recorded so far into the src directory and writes the manifest.
  // The directory is created on the first copy, so a run that finds no source leaves
  // none behind.
  void Finalize(LoggerFactory& factory) {
    if (files_.empty()) {
      return;
    }

    // Locate every file before naming, since the names depend on the whole set. A
    // recorded path that cannot be copied is reported here and dropped.
    std::vector<Pending> pending;
    for (const std::string& recorded : files_) {
      Pending entry;
      entry.recorded_ = recorded;
      std::string reason;
      if (!Locate(recorded, entry.split_, reason)) {
        std::cerr << "[WARNING] Source file not captured: " << recorded << " (" << reason << ")"
                  << std::endl;
        continue;
      }
      pending.push_back(std::move(entry));
    }
    files_.clear();
    if (pending.empty()) {
      return;
    }
    NameCopies(pending);

    std::string src_dir;
    struct Copied {
      std::string file_;  // The file in the copy (SplitPath::Text())
      bool ok_;           // Whether it was copied
    };
    std::map<std::string, Copied> copied;       // copy -> what is in it; one copy per file
    std::map<std::string, std::string> copies;  // recorded path -> copy, for the manifest
    for (const Pending& entry : pending) {
      const std::string file = entry.split_.Text();
      auto it = copied.find(entry.copy_);
      if (it == copied.end()) {
        if (src_dir.empty()) {
          src_dir = factory.GetSourceDirPath();
        }
        std::string reason;
        const bool ok = CopyFile(factory, src_dir, entry, reason);
        if (!ok) {
          std::cerr << "[WARNING] Source file not captured: " << entry.recorded_ << " (" << reason
                    << ")" << std::endl;
        }
        it = copied.insert({entry.copy_, Copied{file, ok}}).first;
      } else if (it->second.file_ != file) {
        // NameCopies() keeps this from happening; never point the manifest at another
        // file's copy if it ever does.
        std::cerr << "[WARNING] Source file not captured: " << entry.recorded_
                  << " (its copy name is taken by another file)" << std::endl;
        continue;
      }
      if (it->second.ok_) {
        copies[entry.recorded_] = entry.copy_;
      }
    }
    if (!copies.empty()) {
      WriteManifest(src_dir, copies);
    }
  }

 private:
  // An absolute path, split for naming its copy:
  // drive - "" on POSIX, "C" on Windows
  // segments_ - the folders and the file name
  // path_ - the canonical path (symbolic links, "." and ".." resolved by the OS), to open
  // for example: C:\Users\me\proj\.\kernel.cl would split to
  // drive_    = "C"
  // segments_ = { "Users", "me", "proj", "kernel.cl" }
  // path_     = C:\Users\me\proj\kernel.cl
  struct SplitPath {
    std::string drive_;
    std::vector<std::string> segments_;
    CXX_STD_FILESYSTEM_NAMESPACE::path path_;

    std::string Text() const {
      // builds the path, look something like
      // "/home/me/proj/k.cpp" or "C:/Users/me/proj/k.cpp"
      std::string text = drive_.empty() ? std::string() : drive_ + ":";
      for (const std::string& segment : segments_) {
        text += '/';
        text += segment;
      }
      return text;
    }
  };

  // One file to copy.
  struct Pending {
    std::string recorded_;  // As the line table spells it
    SplitPath split_;       // Where it is
    size_t depth_ = 0;      // How many trailing segments name the copy
    size_t suffix_ = 0;     /* Number added to the file name if its path is identical to another path,
    default is 0, 0 = no suffix is added
    example: two identical files, where the only diff in path is an uppercase/lowercase char
    these are considered diff paths in linux, but are identical if the output is moved to windows
    */
    std::string copy_;      // New path of the copy, inside outdir, relative to src/
  };

  // Splits a canonical absolute path into a SplitPath
  // returns false if nothing is left to name the copy by
  static bool Split(const CXX_STD_FILESYSTEM_NAMESPACE::path& canonical, SplitPath& out) {
    out.path_ = canonical;
    out.drive_.clear();
    for (const char c : canonical.root_name().string()) {
      if (c != ':' && c != '\\' && c != '/') {
        out.drive_ += c;
      }
    }
    out.segments_.clear();
    for (const auto& part : canonical.relative_path()) {
      const std::string segment = part.string();
      // canonical() leaves no "." or ".."; skipped anyway, so a copy cannot leave src/.
      if (segment.empty() || segment == "." || segment == "..") {
        continue;
      }
      out.segments_.push_back(segment);
    }
    return !out.segments_.empty();
  }

  // Decides whether a file may be copied.
  // resolves the recorded path, checks that it is a regular file under 16MiB, then
  // Split()s its canonical path, so the copy is named after the file actually read
  static bool Locate(const std::string& recorded, SplitPath& out, std::string& out_reason) {
    namespace fs = CXX_STD_FILESYSTEM_NAMESPACE;
#ifdef _WIN32
    // \\host\share\f or //host/share/f: finding out whether it exists logs in to that host.
    if (recorded.size() >= 2 && (recorded[0] == '\\' || recorded[0] == '/') &&
        (recorded[1] == '\\' || recorded[1] == '/')) {
      out_reason = "network path";
      return false;
    }
#endif /* _WIN32 */
    std::error_code ec;
    fs::path path(recorded);
    if (!path.is_absolute()) {
      // Relative to the compilation directory, which the line table does not keep. The
      // working directory, the application's at launch, is the usual case.
      const fs::path cwd = fs::current_path(ec);
      if (ec) {
        out_reason = "relative path and the working directory is unknown";
        return false;
      }
      path = cwd / path;
    }
    // Follows a symbolic link, and is false for a device or a FIFO, which must not be read.
    if (!fs::is_regular_file(path, ec)) {
      out_reason = fs::exists(path, ec) ? "not a regular file" : "not found";
      return false;
    }
    const uint64_t size = fs::file_size(path, ec);
    if (ec) {
      out_reason = "size unknown";
      return false;
    }
    if (size > kMaxCapturedSourceBytes) {
      out_reason = "larger than " + std::to_string(kMaxCapturedSourceBytes >> 20) + " MiB";
      return false;
    }
    // The path the OS actually reads: a link in a parent folder can send "a/link/../k.cpp"
    // somewhere else, so the copy is named after this and not after the spelling.
    const fs::path canonical = fs::canonical(path, ec);
    if (ec) {
      out_reason = "cannot resolve the path";
      return false;
    }
    if (!Split(canonical, out)) {
      out_reason = "path has no usable name";
      return false;
    }
    return true;
  }

  // The postfix depth of a splitted file, joined by "/"
  // example: depth 2 of /home/me/proj/k.cpp is "proj/k.cpp"
  // At full depth the drive letter leads ("C/Users/me/proj/k.cpp")
  static std::string Tail(const SplitPath& split, size_t depth) {
    const size_t count = split.segments_.size();
    depth = (std::min)(depth, count);  // parenthesized: windows.h defines a min macro
    std::string tail;
    if (depth == count) {
      tail = split.drive_;
    }
    for (size_t i = count - depth; i < count; ++i) {
      if (!tail.empty()) {
        tail += '/';
      }
      tail += split.segments_[i];
    }
    return tail;
  }

  // The copy's path for its depth and number: Tail(), with "_<number>" before the file's
  // depth is number of parent folders to include
  // extension when there is one ("proj/foo.h" -> "proj/foo_2.h", "Makefile" -> "Makefile_2")
  static std::string Name(const Pending& entry) {
    std::string copy = Tail(entry.split_, entry.depth_);
    if (entry.suffix_ == 0) {
      return copy;
    }
    const size_t slash = copy.find_last_of('/');
    const size_t name = (slash == std::string::npos) ? 0 : slash + 1;
    size_t dot = copy.find_last_of('.');
    if (dot == std::string::npos || dot <= name) {
      dot = copy.size();  // no extension, or only a leading dot as in ".bashrc"
    }
    return copy.substr(0, dot) + "_" + std::to_string(entry.suffix_) + copy.substr(dot);
  }

  // Names each copy with the shortest tail that is unique,
  // parent folder is always included (i.e minimal depth is 2)
  // example:
  // /home/me/proj/k.cpp and /home/me/proj/l.cpp would be named "proj/k.cpp" and "proj/l.cpp"
  // /home/me/proj/k.cpp and /home/me/proj/sub/k.cpp would be named "proj/k.cpp" and "proj/sub/k.cpp"
  // When the folders run out (/home/me/proj/Foo.h and /home/me/proj/foo.h differ only by
  // case, which a Windows file system ignores), the file gets a number: "foo_2.h".
  static void NameCopies(std::vector<Pending>& pending) {
    for (Pending& entry : pending) {
      entry.depth_ = (std::min)(kCopyNameSegments, entry.split_.segments_.size());
      entry.copy_ = Name(entry);
    }
    std::vector<bool> clashing;
    for (size_t pass = 0; pass < kMaxNamingPasses && MarkClashes(pending, clashing); ++pass) {
      for (size_t i = 0; i < pending.size(); ++i) {
        if (!clashing[i]) {
          continue;
        }
        Pending& entry = pending[i];
        if (entry.depth_ < entry.split_.segments_.size()) {
          ++entry.depth_;  // one more parent folder
        } else {
          // i + 1 is unique per file, and stepping by the count keeps it unique if the
          // numbered name happens to clash again (a real "foo_2.h", say).
          entry.suffix_ += (entry.suffix_ == 0) ? i + 1 : pending.size();
        }
        entry.copy_ = Name(entry);
      }
    }
  }

  // ASCII lower case, to compare copy names the way a case-insensitive file system does.
  static std::string FoldCase(std::string text) {
    for (char& c : text) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    return text;
  }

  // Helper function to the NameCopies method.
  // Marks clashing files - different files with the same names or files
  // that are also names of folders. Names are compared without case, since the
  // result may be read on a file system that ignores it, and the manifest's name
  // is reserved so no copy can take its place or make it a folder.
  static bool MarkClashes(const std::vector<Pending>& pending, std::vector<bool>& out_clashing) {
    out_clashing.assign(pending.size(), false);
    const std::string manifest = FoldCase(kSourcesManifestName);
    std::map<std::string, std::vector<size_t>> by_copy;  // folded copy -> files named by it
    by_copy[manifest];  // taken before any file
    for (size_t i = 0; i < pending.size(); ++i) {
      by_copy[FoldCase(pending[i].copy_)].push_back(i);
    }
    bool any = false;
    for (const auto& [copy, indices] : by_copy) {
      std::set<std::string> files;
      for (const size_t i : indices) {
        files.insert(pending[i].split_.Text());
      }
      // Two files under one name, or any file under the manifest's name.
      if (files.size() > 1 || (copy == manifest && !indices.empty())) {
        for (const size_t i : indices) {
          out_clashing[i] = true;
        }
        any = true;
      }
      // A copy inside another copy's name, as in "a/b" and "a/b/c.h".
      for (size_t slash = copy.find('/'); slash != std::string::npos;
           slash = copy.find('/', slash + 1)) {
        const auto folder = by_copy.find(copy.substr(0, slash));
        if (folder == by_copy.end()) {
          continue;
        }
        for (const size_t i : indices) {
          out_clashing[i] = true;
        }
        for (const size_t i : folder->second) {
          out_clashing[i] = true;
        }
        any = true;
      }
    }
    return any;
  }

  // Writes data to target, replacing what is there. On Linux through UniLogger's
  // symbolic-link policy, so a planted link is refused rather than followed.
  static bool WriteTarget(const std::string& target, const std::string& data,
                          std::string& out_reason) {
#ifdef __linux__
    const int fd = UniLogger::OpenPrivateFile(target);
    if (fd == -1) {
      out_reason = std::string("cannot open the copy: ") + std::strerror(errno);
      return false;
    }
    bool ok = ftruncate(fd, 0) == 0;
    size_t done = 0;
    while (ok && done < data.size()) {
      const ssize_t n = write(fd, data.data() + done, data.size() - done);
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        ok = false;
        break;
      }
      done += static_cast<size_t>(n);
    }
    const int error = errno;
    close(fd);
    if (!ok) {
      out_reason = std::string("write failed: ") + std::strerror(error);
      return false;
    }
    return true;
#else /* __linux__ */
    namespace fs = CXX_STD_FILESYSTEM_NAMESPACE;
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(target, ec))) {
      out_reason = "the copy's path is a symbolic link";
      return false;
    }
    std::ofstream file(target, std::ios::out | std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
      out_reason = "cannot open the copy";
      return false;
    }
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    // Checked after close(), which flushes, so a full disk shows.
    file.close();
    if (!file.good()) {
      out_reason = "write failed";
      return false;
    }
    RestrictPathPermissions(target, /* is_directory = */ false);
    return true;
#endif /* __linux__ */
  }

  // Reads the file into out_data. Locate() only looked at a name, and the file behind it
  // may have changed since, so the handle itself is checked to be a regular file (a FIFO
  // would hang a plain open) and the read stops past kMaxCapturedSourceBytes (a file can
  // misreport its size, /proc/self/pagemap says 0).
  static bool ReadSource(const CXX_STD_FILESYSTEM_NAMESPACE::path& path, std::string& out_data,
                         std::string& out_reason) {
    out_data.clear();
    const std::string too_large =
        "larger than " + std::to_string(kMaxCapturedSourceBytes >> 20) + " MiB";
    // On the heap: 64 KiB is too much for the stack of a thread that may already be
    // deep in the profiled application's call chain.
    std::vector<char> buffer(64 * 1024);
#ifdef __linux__
    // Non-blocking, so a FIFO cannot hang the open; no effect on a regular file.
    const int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd == -1) {
      out_reason = std::string("cannot read: ") + std::strerror(errno);
      return false;
    }
    struct stat info;
    if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
      close(fd);
      out_reason = "not a regular file";
      return false;
    }
    bool ok = true;
    for (;;) {
      const ssize_t n = read(fd, buffer.data(), buffer.size());
      if (n < 0) {
        if (errno == EINTR) {
          continue;
        }
        out_reason = std::string("read failed: ") + std::strerror(errno);
        ok = false;
        break;
      }
      if (n == 0) {
        break;
      }
      if (out_data.size() + static_cast<size_t>(n) > kMaxCapturedSourceBytes) {
        out_reason = too_large;
        ok = false;
        break;
      }
      out_data.append(buffer.data(), static_cast<size_t>(n));
    }
    close(fd);
    return ok;
#else /* __linux__ */
    // windows platform:
    namespace fs = CXX_STD_FILESYSTEM_NAMESPACE;
    std::error_code ec;
    if (!fs::is_regular_file(path, ec)) {
      out_reason = "not a regular file";
      return false;
    }
    std::ifstream in(path.string(), std::ios::in | std::ios::binary);
    if (!in.is_open()) {
      out_reason = "cannot read";
      return false;
    }
    while (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0) {
      const size_t n = static_cast<size_t>(in.gcount());
      if (out_data.size() + n > kMaxCapturedSourceBytes) {
        out_reason = too_large;
        return false;
      }
      out_data.append(buffer.data(), n);
    }
    if (in.bad()) {
      out_reason = "cannot read";
      return false;
    }
    return true;
#endif /* __linux__ */
  }

  // Copies entry's file to <src_dir>/<copy>, creating the directories in between.
  static bool CopyFile(LoggerFactory& factory, const std::string& src_dir, const Pending& entry,
                       std::string& out_reason) {
    const std::string target = src_dir + "/" + entry.copy_;
    if (!factory.CreateDirectory(target.substr(0, target.find_last_of('/')))) {
      out_reason = "cannot create the copy's folder";
      return false;
    }
    std::string data;
    if (!ReadSource(entry.split_.path_, data, out_reason)) {
      return false;
    }
    return WriteTarget(target, data, out_reason);
  }

  // Writes <src_dir>/sources.json:
  //   { "schemaVersion": 1, "sources": { "<recorded path>": "<copy under src/>", ... } }
  static void WriteManifest(const std::string& src_dir,
                            const std::map<std::string, std::string>& copies) {
    std::string json = "{\n  \"schemaVersion\": 1,\n  \"sources\": {";
    const char* separator = "\n";
    for (const auto& [recorded, copy] : copies) {
      json += separator;
      json += "    " + JsonString(recorded) + ": " + JsonString(copy);
      separator = ",\n";
    }
    json += "\n  }\n}\n";

    const std::string path = src_dir + "/" + kSourcesManifestName;
    std::string reason;
    if (!WriteTarget(path, json, reason)) {
      std::cerr << "[ERROR] Failed to write " << path << " (" << reason << ")" << std::endl;
      return;
    }
    std::cerr << "[INFO] " << copies.size() << " source file(s) captured in " << src_dir
              << std::endl;
  }

  std::set<std::string> files_;  // Every recorded path, pending Finalize()
};

#endif  // UNITRACE_UTILS_SOURCE_CAPTURE_H_

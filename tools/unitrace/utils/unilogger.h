//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef UNITRACE_UTILS_UNILOGGER_H_
#define UNITRACE_UTILS_UNILOGGER_H_

#include <iostream>
#include <fstream>
#include <mutex>
#include <string>

#ifndef _WIN32
#include <unistd.h>
#endif /* _WIN32 */
#ifdef __linux__
#include <dirent.h>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#endif /* __linux__ */

#include "utils/unitrace_assert.h"

class UniLogger {
 public:
  UniLogger(const std::string& filename, bool lazy_flush = false, bool lock_free = false, bool binary = false) {
    if (!filename.empty()) {
      // Binary mode for the Perfetto protobuf stream; text otherwise.
      OpenFile(filename, binary);
      if (!(file_.is_open())) {
        std::cerr << "[ERROR] Failed to open file " << filename << " for writing (" << std::strerror(errno)
                  << "). Do you have the right permission?" << std::endl;
        exit(-1);
      }
    }
    lazy_flush_ = lazy_flush;
    lock_free_ = lock_free;
    binary_ = binary;
    log_file_name_ = filename;
  }

  UniLogger(const UniLogger& that) = delete;
  UniLogger& operator=(const UniLogger& that) = delete;

  ~UniLogger() {
    // Close() is idempotent: if the stream was already closed early (e.g. when
    // a session was stopped, see Close()), this is a no-op and does not touch
    // the (now released) file.
    Close();
  }

  // Flush buffered data and close the file so it is durable immediately, not
  // only at teardown. Later Log()/Flush() calls become no-ops (never fall
  // through to std::cerr). Idempotent: safe from an early stop and the dtor.
  void Close() {
    const std::lock_guard<std::mutex> lock(lock_);
    if (closed_) {
      return;
    }
    closed_ = true;
    if (file_.is_open()) {
      if (file_.tellp() == empty_pos_) {
        // Nothing was written: close without flushing and remove the empty file.
        file_.close();
        if (std::remove(log_file_name_.c_str()) != 0) {
          std::cerr << "[WARNING] Failed to remove the empty file " << log_file_name_ << std::endl;
        }
      }
      else {
        // Data was written: flush it out, then close.
        file_ << std::flush;
        file_.close();
      }
    }
  }

#ifndef _WIN32
  // Fork child: the inherited stream shares the parent's file offset and holds
  // a copy of its unflushed bytes. Disown it WITHOUT flushing (those bytes are
  // the parent's) and open our own file. Single-threaded context: no lock.
  void ReopenAfterFork(const std::string& filename) {
    if (!file_.is_open()) {
      return;  // logging to stderr: nothing to disown
    }
    const std::string inherited_name = log_file_name_;
    // Park the inherited state in a filebuf that is never destroyed, since its
    // destructor would flush the copied bytes. One small leak per fork.
    std::filebuf* orphan = new std::filebuf();
    file_.rdbuf()->swap(*orphan);
    file_.clear();
    ReleaseInheritedDescriptor(inherited_name);

    log_file_name_ = filename;
    closed_ = false;
    empty_pos_ = 0;
    OpenFile(filename, binary_);
    if (!file_.is_open()) {
      std::cerr << "[ERROR] Failed to open file " << filename << " for writing in forked process " << getpid()
                << " (" << std::strerror(errno) << ")" << std::endl;
      // Stay silent rather than fall through to the std::cerr path in Log().
      closed_ = true;
    }
  }

  // atfork prepare/after hooks: hold lock_ across fork() so no other thread
  // can leave it locked in the child. The forking thread owns the lock in both
  // processes, so a plain unlock is valid in the parent and the child.
  void LockForFork() { lock_.lock(); }
  void UnlockAfterFork() { lock_.unlock(); }
#endif /* _WIN32 */

  void Log(const std::string& text) {
    // Once closed, drop the write. Do NOT fall through to the std::cerr branch
    // below (that path is only for the "never opened a file" case); a closed
    // file must stay silent, not echo trace data to the terminal.
    if (closed_) {
      return;
    }
    if (file_.is_open()) {
      if (lock_free_) {
        file_ << text;
        if (!lazy_flush_) {
          file_ << std::flush;
        }
      }
      else {
        const std::lock_guard<std::mutex> lock(lock_);
        file_ << text;
        if (!lazy_flush_) {
          file_ << std::flush;
        }
      }
    } else {
      std::cerr << text;
      if (!lazy_flush_) {
        std::cerr << std::flush;
      }
    }
  }

  // Binary write overload (raw bytes), used by the Perfetto protobuf emitter.
  void Log(const void* data, size_t len) {
    // Once closed, drop the write (mirrors the string Log above). A late
    // protobuf packet after Close() must not fall through to the std::cerr
    // branch below, which would spray raw binary bytes onto the terminal.
    if (closed_) {
      return;
    }
    const std::streamsize count = static_cast<std::streamsize>(len);
    if (file_.is_open()) {
      if (lock_free_) {
        file_.write(static_cast<const char*>(data), count);
        if (!lazy_flush_) {
          file_ << std::flush;
        }
      }
      else {
        const std::lock_guard<std::mutex> lock(lock_);
        file_.write(static_cast<const char*>(data), count);
        if (!lazy_flush_) {
          file_ << std::flush;
        }
      }
    } else {
      std::cerr.write(static_cast<const char*>(data), count);
      if (!lazy_flush_) {
        std::cerr << std::flush;
      }
    }
  }

  void Flush() {
    if (closed_) {
      return;
    }
    if (file_.is_open()) {
      if (lock_free_) {
        file_ << std::flush;
      }
      else {
        const std::lock_guard<std::mutex> lock(lock_);
        file_ << std::flush;
      }
    } else {
      std::cerr << std::flush;
    }
  }

  std::string GetLogFileName() const {
    return log_file_name_;
  }

  std::iostream::pos_type GetLogFilePosition() {
    return file_.tellp();
  }

  void SetEmptyPosition() {
    if (file_.is_open()) {
      empty_pos_ = file_.tellp();
    }
  }

  bool IsEmpty() {
    if (file_.is_open()) {
      return file_.tellp() == empty_pos_;
    }
    return true;
  }

  // Returns true if logging to file, false if logging to screen
  bool IsLogToFile() const {
    return file_.is_open();
  }

#ifdef __linux__
  static bool CreatePrivateDirectory(const std::string& path) {
    int fd = OpenDirectory(path, true);
    if (fd == -1) return false;
    close(fd);
    return true;
  }

  // Opens path for writing, creating it 0600, with the symbolic-link policy of
  // SymlinkPolicy(): the directory is walked descriptor-relative, and the file is
  // not followed unless it is the user's or root's own link. Returns the
  // descriptor, or -1 with errno set. Not truncated: the caller decides that.
  static int OpenPrivateFile(const std::string& path) {
    const auto separator = path.find_last_of('/');
    const std::string directory = separator == std::string::npos ? "." :
        (separator == 0 ? "/" : path.substr(0, separator));
    const std::string leaf = path.substr(separator == std::string::npos ? 0 : separator + 1);
    int parent = OpenDirectory(directory, false);
    if (parent == -1) return -1;
    const int nofollow = SymlinkPolicy(parent, leaf.c_str(), path);
    if (nofollow < 0) {
      const int error = errno;
      close(parent);
      errno = error;
      return -1;
    }
    int fd = openat(parent, leaf.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | nofollow, 0600);
    const int error = errno;
    close(parent);
    if (fd == -1) {
      errno = error;
      return -1;
    }
    struct stat info;
    if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode)) {
      fchmod(fd, 0600);
    }
    return fd;
  }
#endif

 private:
  // Opens (creating, 0600) the output file. On Linux the path is walked
  // descriptor-relative with the symbolic-link policy of SymlinkPolicy(), the
  // mode is set on the descriptor, and the stream is attached to the pinned
  // inode so a rename between open and write cannot redirect the output.
  void OpenFile(const std::string& filename, bool binary) {
    const auto mode = binary ? (std::ios::out | std::ios::binary) : std::ios::out;
#ifdef __linux__
    const int fd = OpenPrivateFile(filename);
    if (fd == -1) return;
    // Reopen the pinned inode, not the user path: a rename cannot redirect
    // truncation. Without /proc (minimal containers) fall back to the path the
    // checks above have just validated.
    file_.open("/proc/self/fd/" + std::to_string(fd), mode);
    if (!file_.is_open()) {
      file_.open(filename, mode);
    }
    close(fd);
#else
    file_.open(filename, mode);
#endif
  }

#ifdef __linux__
  // Symbolic links in output paths: one that belongs to the invoking user or
  // to root is followed (home directories on automounted file systems,
  // /tmp -> /var/tmp, /dev/stdout); one owned by anyone else -- what an
  // attacker can plant in a sticky or shared directory -- is refused with a
  // message. Returns the flag to add to the open (O_NOFOLLOW for anything
  // that is not a trusted link), or -1 with errno set when the component must
  // not be opened.
  static int SymlinkPolicy(int parent, const char* component, const std::string& path) {
    struct stat st;
    if (fstatat(parent, component, &st, AT_SYMLINK_NOFOLLOW) != 0 || !S_ISLNK(st.st_mode)) {
      return O_NOFOLLOW;  // absent (to be created) or not a link: the open decides
    }
    if (st.st_uid == geteuid() || st.st_uid == 0) {
      return 0;
    }
    std::cerr << "[ERROR] Refusing to write through " << path << ": '" << component
              << "' is a symbolic link owned by another user (uid " << st.st_uid << ")" << std::endl;
    errno = ELOOP;
    return -1;
  }

  // Opens the directory `path` as an O_PATH descriptor, walking it one
  // component at a time with the symbolic-link policy above; with `create`,
  // missing components are created 0700 and re-opened with O_NOFOLLOW so
  // nothing can be substituted between the mkdir and the open.
  static int OpenDirectory(const std::string& path, bool create) {
    int parent = open(!path.empty() && path[0] == '/' ? "/" : ".",
                      O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (parent == -1) return -1;
    for (size_t begin = 0; begin < path.size();) {
      size_t end = path.find('/', begin);
      if (end == std::string::npos) end = path.size();
      const std::string component = path.substr(begin, end - begin);
      begin = end + 1;
      if (component.empty()) continue;
      constexpr int base = O_PATH | O_DIRECTORY | O_CLOEXEC;
      const int nofollow = SymlinkPolicy(parent, component.c_str(), path);
      int next = -1;
      if (nofollow >= 0) {
        next = openat(parent, component.c_str(), base | nofollow);
        if (next == -1 && errno == ENOENT && create) {
          if (mkdirat(parent, component.c_str(), 0700) == 0) {
            // The umask may have cut the mode (0277 gives 0500): set 0700 on the
            // directory this call created, through its handle (an O_PATH handle
            // cannot be fchmod'ed). Existing directories keep their mode.
            next = openat(parent, component.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (next != -1) {
              fchmod(next, 0700);
            }
          } else if (errno == EEXIST) {
            next = openat(parent, component.c_str(), base | O_NOFOLLOW);
          }
        }
      }
      const int error = errno;
      close(parent);
      if (next == -1) {
        errno = error;
        return -1;
      }
      parent = next;
    }
    return parent;
  }
#endif

#ifndef _WIN32
  // Close the inherited descriptor behind the orphaned filebuf so the child
  // does not hold the parent's file open. The stream API hides the fd; on Linux
  // find it via /proc/self/fd, elsewhere leave it open (nothing writes to it).
  static void ReleaseInheritedDescriptor(const std::string& name) {
#ifdef __linux__
    char target[PATH_MAX];
    if (realpath(name.c_str(), target) == nullptr) {
      return;
    }
    DIR* dir = opendir("/proc/self/fd");
    if (dir == nullptr) {
      return;
    }
    const int dir_fd = dirfd(dir);
    while (struct dirent* ent = readdir(dir)) {
      char* end = nullptr;
      const long fd = strtol(ent->d_name, &end, 10);
      if (end == ent->d_name || *end != '\0' || fd == dir_fd) {
        continue;
      }
      char link[PATH_MAX];
      const ssize_t n = readlinkat(dir_fd, ent->d_name, link, sizeof(link) - 1);
      if (n < 0) {
        continue;
      }
      link[n] = '\0';
      if (strcmp(link, target) == 0) {
        close(static_cast<int>(fd));
        break;
      }
    }
    closedir(dir);
#else  /* __linux__ */
    (void)name;
#endif /* __linux__ */
  }
#endif /* _WIN32 */

  std::string log_file_name_;
  std::mutex lock_;
  std::ofstream file_;
  std::iostream::pos_type empty_pos_ = 0;
  bool lazy_flush_;
  bool lock_free_;	// caller deal with concurrency?
  bool binary_ = false;
  bool closed_ = false;	// true once Close() has flushed and released the file
};

#endif // UNITRACE_UTILS_UNILOGGER_H_

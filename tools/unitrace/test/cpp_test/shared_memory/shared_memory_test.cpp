//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

// Unit test of the session control shared memory (shared_memory.h) on Linux:
// segments are created owner-only, segments that are not private to the
// caller are refused or replaced, and no descriptor is leaked on any path.
// Needs no GPU. The names are per-uid, so concurrent runs by other users do
// not interfere; a unique suffix keeps concurrent runs by this user apart.

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <iostream>
#include <string>

#include "shared_memory.h"

static int failures = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      std::cerr << "[FAILED] " << __FILE__ << ":" << __LINE__ << ": " #cond      \
                << std::endl;                                                    \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

static std::string ShmName(const std::string& session) {
  return std::string(SHM_NAME_PREFIX) + GetShmUserTag() + session;
}

static std::string ShmPath(const std::string& session) {
  return "/dev/shm" + ShmName(session);
}

static mode_t ModeOf(const std::string& session) {
  struct stat st;
  if (stat(ShmPath(session).c_str(), &st) != 0) {
    return static_cast<mode_t>(-1);
  }
  return st.st_mode & 0777;
}

static int OpenDescriptors() {
  int count = 0;
  DIR* d = opendir("/proc/self/fd");
  if (d == nullptr) {
    return -1;
  }
  while (readdir(d) != nullptr) {
    ++count;
  }
  closedir(d);
  return count - 1;  // the directory stream itself
}

// A segment as an older build (or a crashed run of it) leaves it: 0666.
static void CreateLooseSegment(const std::string& session, size_t size) {
  mode_t old = umask(0);
  int fd = shm_open(ShmName(session).c_str(), O_CREAT | O_RDWR, 0666);
  umask(old);
  CHECK(fd != -1);
  CHECK(ftruncate(fd, size) == 0);
  close(fd);
  CHECK(ModeOf(session) == 0666);
}

static void Unlink(const std::string& session) {
  shm_unlink(ShmName(session).c_str());
}

int main() {
  const std::string suffix = std::to_string(getpid());
  const size_t size = 64;
  const int fds_at_start = OpenDescriptors();

  // Fresh segment: created owner-only, mapped, released (unlinked).
  {
    const std::string s = "fresh" + suffix;
    SharedMemory shm;
    CHECK(shm.Create(s.c_str(), size) == SHM_SUCCESS);
    CHECK(shm.GetPtr() != nullptr);
    CHECK(ModeOf(s) == 0600);
    CHECK(shm.Release() == SHM_SUCCESS);
    CHECK(ModeOf(s) == static_cast<mode_t>(-1));
  }

  // Reopening an existing private segment keeps it 0600 and reports it.
  {
    const std::string s = "reopen" + suffix;
    SharedMemory first, second;
    CHECK(first.Create(s.c_str(), size) == SHM_SUCCESS);
    CHECK(second.Create(s.c_str(), size) == SHM_ALREADY_EXISTS);
    CHECK(second.GetPtr() != nullptr);
    CHECK(ModeOf(s) == 0600);
    CHECK(second.SoftRelease() == SHM_SUCCESS);
    CHECK(first.Release() == SHM_SUCCESS);
  }

  // Attaching to a private segment works in both modes; attaching to a
  // missing one is "stopped", not an error.
  {
    const std::string s = "attach" + suffix;
    SharedMemory owner, writer, reader;
    CHECK(owner.Create(s.c_str(), size) == SHM_SUCCESS);
    CHECK(writer.AttachWrite(s.c_str(), size) == SHM_SUCCESS);
    CHECK(reader.AttachRead(s.c_str(), size) == SHM_SUCCESS);
    CHECK(writer.SoftRelease() == SHM_SUCCESS);
    CHECK(reader.SoftRelease() == SHM_SUCCESS);
    CHECK(owner.Release() == SHM_SUCCESS);
    CHECK(writer.AttachWrite(s.c_str(), size) == SHM_STOPPED);
    CHECK(reader.AttachRead(s.c_str(), size) == SHM_STOPPED);
    CHECK(writer.GetPtr() == nullptr);
    CHECK(reader.GetPtr() == nullptr);
  }

  // A loose (0666) segment we own: AttachRead refuses it and leaves nothing
  // mapped (its contents are not trusted); AttachWrite may still write to it
  // (--stop keeps working); Create neither adopts nor replaces it (a run of
  // the older build may still use it) and leaves it in place.
  {
    const std::string s = "loose" + suffix;
    CreateLooseSegment(s, size);
    SharedMemory writer, reader;
    CHECK(reader.AttachRead(s.c_str(), size) == SHM_FAILED);
    CHECK(reader.GetPtr() == nullptr);
    CHECK(writer.AttachWrite(s.c_str(), size) == SHM_SUCCESS);
    CHECK(writer.GetPtr() != nullptr);
    CHECK(writer.SoftRelease() == SHM_SUCCESS);
    CHECK(ModeOf(s) == 0666);

    SharedMemory owner;
    CHECK(owner.Create(s.c_str(), size) == SHM_FAILED);
    CHECK(owner.GetPtr() == nullptr);
    CHECK(ModeOf(s) == 0666);
    Unlink(s);
  }

  // Sweep: a per-run segment whose creator is gone is removed; one whose
  // creator is alive, and an older build's fixed name (no run id, no lock),
  // are left alone.
  {
    char live_id[17], dead_id[17];
    snprintf(live_id, sizeof(live_id), "%016lx", static_cast<unsigned long>(getpid()) * 2 + 1);
    snprintf(dead_id, sizeof(dead_id), "%016lx", static_cast<unsigned long>(getpid()) * 2);
    const std::string live = std::string("unitrace_metric_sweep_control_") + live_id;
    const std::string dead = std::string("unitrace_metric_sweep_control_") + dead_id;
    const std::string fixed = "unitrace_metric_sweep_control";  // older build: no id
    SharedMemory holder;
    CHECK(holder.Create(live.c_str(), size) == SHM_SUCCESS);
    {
      SharedMemory gone;
      CHECK(gone.Create(dead.c_str(), size) == SHM_SUCCESS);
      CHECK(gone.SoftRelease() == SHM_SUCCESS);  // unmapped and closed, not unlinked: as after a crash
    }
    CreateLooseSegment(fixed, size);
    const int removed = SharedMemory::SweepOrphans("unitrace_metric_sweep");
    CHECK(removed == 1);
    CHECK(ModeOf(dead) == static_cast<mode_t>(-1));
    CHECK(ModeOf(live) == 0600);
    CHECK(ModeOf(fixed) == 0666);
    CHECK(holder.Release() == SHM_SUCCESS);
    Unlink(fixed);
    Unlink(dead);
  }

  // A segment we own that someone keeps exclusively locked: Create() gives up
  // after its bounded wait instead of hanging (an attacker cannot lock a 0600
  // segment of ours, but a loose one is classified and refused before the lock).
  {
    const std::string s = "locked" + suffix;
    int fd = shm_open(ShmName(s).c_str(), O_CREAT | O_RDWR, 0600);
    CHECK(fd != -1);
    CHECK(ftruncate(fd, size) == 0);
    CHECK(flock(fd, LOCK_EX | LOCK_NB) == 0);
    SharedMemory shm;
    CHECK(shm.Create(s.c_str(), size) == SHM_FAILED);
    CHECK(shm.GetPtr() == nullptr);
    close(fd);
    Unlink(s);
  }

  // A session name that cannot fit the segment name is rejected up front.
  {
    const std::string s(SHM_NAME_MAX, 'x');
    SharedMemory shm;
    CHECK(shm.Create(s.c_str(), size) == SHM_FAILED);
    CHECK(shm.AttachRead(s.c_str(), size) == SHM_FAILED);
  }

  // No descriptor leaked on any of the paths above.
  CHECK(OpenDescriptors() == fds_at_start);

  for (const char* s : {"fresh", "reopen", "attach", "loose", "locked"}) {
    Unlink(s + suffix);
  }

  if (failures == 0) {
    std::cout << "[PASSED] shared_memory_test" << std::endl;
    return 0;
  }
  std::cerr << "[FAILED] shared_memory_test: " << failures << " check(s)" << std::endl;
  return 1;
}

//==============================================================
// Copyright (C) Intel Corporation
//
// SPDX-License-Identifier: MIT
// =============================================================

#ifndef PTI_TOOLS_UNITRACE_UTILS_SHARED_MEMORY_H_
#define PTI_TOOLS_UNITRACE_UTILS_SHARED_MEMORY_H_

#include <cctype>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else /* _WIN32 */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/file.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#endif /* _WIN32 */

#include <iostream>

#define SHM_NAME_MAX 256
#define SHM_NAME_PREFIX "/uctrl"

// Tag that scopes every shared memory name to the invoking user, so users on a
// shared host get separate control channels. Without it all users collide on
// one global name: concurrently, one user's --start/--stop reaches the other's
// run; and a segment left behind by another user's crashed launcher is fatal,
// because /dev/shm is sticky and only the owner can unlink it.
// The segment is created owner-only (0600): the name is already per-user, so
// no other user has a legitimate reason to read or write the control block.
inline const std::string& GetShmUserTag() {
    static const std::string tag = [] {
#ifdef _WIN32
        char name[256];
        DWORD len = sizeof(name);
        std::string user = GetUserNameA(name, &len) ? std::string(name, len - 1) : "unknown";
        // The tag is part of a kernel object name: keep it to a safe subset.
        for (char& c : user) {
            if (!isalnum(static_cast<unsigned char>(c))) {
                c = '_';
            }
        }
        return user + "_";
#else /* _WIN32 */
        // The effective uid: it is the identity the kernel checks the segment's
        // owner and mode against, so the name and the ownership check agree.
        return std::to_string(geteuid()) + "_";
#endif /* _WIN32 */
    }();
    return tag;
}

enum SharedMemoryReturnStatus
{
    SHM_FAILED,
    SHM_SUCCESS,
    SHM_STOPPED,
    SHM_ALREADY_EXISTS
};

enum SharedMemoryOpenMode {
    SHM_OPEN_NONE,
    SHM_OPEN_READ,
    SHM_OPEN_WRITE
};

// Helper function to get error message in a thread-safe way
inline std::string GetErrorMessage(int err) {
#ifdef _WIN32
    char buffer[256];
    strerror_s(buffer, sizeof(buffer), err);
    return std::string(buffer);
#else /* _WIN32 */
    return std::string(strerror(err));
#endif /* _WIN32 */
}

class SharedMemory{
private:
    SharedMemoryOpenMode open_mode = SHM_OPEN_NONE;
    void* p_data_ = nullptr;
    char shm_name_[SHM_NAME_MAX] = { 0 };
    size_t shm_size_ = 0;
#ifndef _WIN32
    int handle_ = -1;
#else /* _WIN32 */
    HANDLE hMapFile_ = nullptr;
#endif /* _WIN32 */
    bool ValidateSessionName(const char* session) {
        // Prefix and user tag must leave room for at least one session
        // character and the terminator; checked first so max_len cannot wrap.
        const size_t fixed_len = strlen(SHM_NAME_PREFIX) + GetShmUserTag().size();
        if (fixed_len + 2 > SHM_NAME_MAX) {
            std::cerr << "[ERROR] User name is too long for a session identifier" << std::endl;
            return false;
        }
        const size_t max_len = SHM_NAME_MAX - fixed_len - 1;
        if (strlen(session) > max_len) {
            std::cerr << "[ERROR] Session identifier is too long (maximum " << max_len << ")" << std::endl;
            return false;
        }
        return true;
    }

    // Name layout: <prefix><uid or user name>_<session>, e.g. /uctrl1001_mysession.
    bool SetSessionNameSize(const char* session, size_t size) {
        if (!ValidateSessionName(session)) {
            return false;
        }

        const int len = snprintf(shm_name_, sizeof(shm_name_), "%s%s%s",
                                 SHM_NAME_PREFIX, GetShmUserTag().c_str(), session);
        if (len < 0 || static_cast<size_t>(len) >= sizeof(shm_name_)) {
            shm_name_[0] = '\0';
            return false;
        }
        shm_size_ = size;
        return true;
    }

#ifndef _WIN32
    enum Ownership { OWNED_PRIVATE, OWNED_LOOSE, FOREIGN };

    // "<anything>_control_" followed by exactly 16 lowercase hex characters.
    static bool HasRunIdSuffix(const char* rest) {
        const char* tag = strstr(rest, "_control_");
        if (tag == nullptr) {
            return false;
        }
        const char* id = tag + strlen("_control_");
        if (strlen(id) != 16) {
            return false;
        }
        for (int i = 0; i < 16; ++i) {
            if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f'))) {
                return false;
            }
        }
        return true;
    }

    void CloseDescriptor() {
        if (handle_ != -1) {
            close(handle_);
            handle_ = -1;
        }
    }

    // An existing segment keeps the mode it was created with; shm_open's mode
    // argument does not apply to it. Classifies the open, not yet mapped,
    // segment: owned by this euid and owner-only; owned but with group/other
    // bits (left by an older build); or owned by another uid (pre-created
    // under our name, which the sticky /dev/shm allows). Must run before mmap.
    Ownership ClassifyOwnership() {
        struct stat st;
        if (fstat(handle_, &st) != 0) {
            std::cerr << "[ERROR] Failed to stat shared memory " << shm_name_ << " (" << GetErrorMessage(errno) << ")" << std::endl;
            return FOREIGN;
        }
        if (st.st_uid != geteuid()) {
            std::cerr << "[ERROR] Shared memory " << shm_name_ << " is owned by another user (uid " << st.st_uid
                      << ") -- report it to the administrator" << std::endl;
            return FOREIGN;
        }
        if ((st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
            return OWNED_LOOSE;
        }
        return OWNED_PRIVATE;
    }

    // Create/Attach*: shm_open failed. ENOENT is the normal "no such session"
    // case; EACCES means a segment under our name that we cannot open, i.e.
    // one created by another user -- it must not be reported as "stopped".
    SharedMemoryReturnStatus ReportOpenFailure(const char* session, int err) {
        if (err == ENOENT) {
            std::cerr << "[WARNING] Session " << session << " is already stopped" << std::endl;
            return SHM_STOPPED;
        }
        if (err == EACCES) {
            // Ours with owner bits stripped (restrictive umask at creation) or someone else's.
            struct stat st;
            const std::string path = std::string("/dev/shm") + shm_name_;
            if (stat(path.c_str(), &st) == 0 && st.st_uid == geteuid()) {
                std::cerr << "[ERROR] Shared memory " << shm_name_ << " cannot be opened with the required access (mode "
                          << std::oct << (st.st_mode & 0777) << std::dec << "). Fix its permissions or remove it: rm " << path << std::endl;
            } else {
                std::cerr << "[ERROR] Shared memory " << shm_name_ << " exists but is not accessible: it was created by another user"
                          << " -- report it to the administrator" << std::endl;
            }
        } else {
            std::cerr << "[ERROR] Failed to open shared memory for session " << session << " (" << GetErrorMessage(err) << ")" << std::endl;
        }
        return SHM_FAILED;
    }

    // Attach*: the segment is open. A segment owned by someone else is never
    // used. One we own but that an older build left accessible to others may
    // be written to (a control command is harmless to the writer) but must not
    // be read from: its contents could have been altered by another user.
    bool VerifyOwnerOnly(bool for_reading) {
        switch (ClassifyOwnership()) {
            case OWNED_PRIVATE:
                return true;
            case OWNED_LOOSE:
                if (!for_reading) {
                    std::cerr << "[WARNING] Shared memory " << shm_name_ << " is accessible to other users (created by an"
                              << " older version of the tool)" << std::endl;
                    return true;
                }
                std::cerr << "[ERROR] Shared memory " << shm_name_ << " is accessible to other users (created by an"
                          << " older version of the tool) and is not read. If no run of that version is active, remove it: rm /dev/shm"
                          << shm_name_ << std::endl;
                break;
            case FOREIGN:
                break;
        }
        CloseDescriptor();
        return false;
    }

    SharedMemoryReturnStatus MapOrFail(int prot) {
        p_data_ = mmap(0, shm_size_, prot, MAP_SHARED, handle_, 0);
        if (p_data_ == MAP_FAILED) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
            p_data_ = nullptr;
            CloseDescriptor();
            return SHM_FAILED;
        }
        return SHM_SUCCESS;
    }
#endif /* _WIN32 */

public:
    void* GetPtr() {
        return p_data_;
    }

#ifndef _WIN32
    SharedMemoryReturnStatus Create(const char* session, size_t size) {
        // create shared memory object
        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        bool already_existed = false;
        handle_ = -1;
        // Bounded: another process may unlink the segment between our
        // exclusive create and the plain open (EEXIST then ENOENT), or sweep
        // it between our create and our lock; retry the exclusive create so a
        // fresh segment is never reported as existing and never used unlinked.
        for (int attempt = 0; attempt < 3 && handle_ == -1; ++attempt) {
            already_existed = false;
            handle_ = shm_open(shm_name_, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
            if (handle_ != -1) {
                if (!LockAndCheckLinked()) {
                    CloseDescriptor();  // swept between create and lock: create again
                    continue;
                }
                break;
            }
            if (errno != EEXIST) {
                std::cerr << "[ERROR] Failed to create shared memory for session " << session << " (" << GetErrorMessage(errno) << ")" << std::endl;
                return SHM_FAILED;
            }
            handle_ = shm_open(shm_name_, O_RDWR, S_IRUSR | S_IWUSR);
            if (handle_ == -1) {
                if (errno != ENOENT) {
                    return ReportOpenFailure(session, errno);
                }
                continue;
            }
            // Existing segment: decide whether it is ours before touching it
            // (fstat does not block); only a private segment of ours is locked.
            switch (ClassifyOwnership()) {
                case OWNED_PRIVATE:
                    break;
                case OWNED_LOOSE:
                    // Ours, but left accessible to others by an older build. It
                    // cannot be trusted and may still be in use by a run of that
                    // build, which replacing it would cut off from --pause/--stop,
                    // so it is not adopted and not replaced.
                    std::cerr << "[ERROR] Shared memory " << shm_name_ << " is accessible to other users; it was created by an older"
                              << " version of the tool. If no run of that version is active, remove it: rm /dev/shm" << shm_name_ << std::endl;
                    CloseDescriptor();
                    return SHM_FAILED;
                case FOREIGN:
                    CloseDescriptor();
                    return SHM_FAILED;
            }
            if (!LockAndCheckLinked()) {
                CloseDescriptor();  // unlinked meanwhile: create again
                continue;
            }
            already_existed = true;
        }
        if (handle_ == -1) {
            std::cerr << "[ERROR] Failed to create shared memory for session " << session << " (" << GetErrorMessage(EEXIST) << ")" << std::endl;
            return SHM_FAILED;
        }

        // set size of shared memory
        if (ftruncate(handle_, size) == -1) {
            std::cerr << "[ERROR] Failed to set temporal control size (" << GetErrorMessage(errno) << ")" << std::endl;
            CloseDescriptor();
            return SHM_FAILED;
        }

        if (MapOrFail(PROT_READ | PROT_WRITE) != SHM_SUCCESS) {
            return SHM_FAILED;
        }

        return already_existed ? SHM_ALREADY_EXISTS : SHM_SUCCESS;
    }

    // Hold a shared lock on the open segment for as long as this process keeps
    // it open (the kernel releases it on any exit), so SweepOrphans() can tell
    // a live user from a dead one. Taken right after the segment was opened
    // and (for an existing one) classified as our own, before it is sized or
    // mapped. Never waits unboundedly: a sweeper holds the exclusive lock for
    // an instant, so a few short retries cover it, and a segment someone else
    // keeps locked is reported instead of hanging on. Then make sure the name
    // still refers to this inode -- a sweeper that won the race unlinked it,
    // in which case the caller must create again.
    bool LockAndCheckLinked() {
        constexpr int kAttempts = 50;
        constexpr useconds_t kDelayUs = 10 * 1000;
        int attempt = 0;
        while (flock(handle_, LOCK_SH | LOCK_NB) == -1) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EWOULDBLOCK && ++attempt < kAttempts) {
                usleep(kDelayUs);
                continue;
            }
            std::cerr << "[ERROR] Failed to lock shared memory " << shm_name_ << " (" << GetErrorMessage(errno) << ")" << std::endl;
            return false;
        }
        struct stat open_st, named_st;
        const std::string path = std::string("/dev/shm") + shm_name_;
        if (fstat(handle_, &open_st) != 0 || stat(path.c_str(), &named_st) != 0 ||
            open_st.st_dev != named_st.st_dev || open_st.st_ino != named_st.st_ino) {
            return false;
        }
        return true;
    }

    // Unlink the caller's own per-run control segments whose creator is gone.
    // Only names of the form <prefix><user tag><name_prefix>..._control_<16 hex>
    // qualify: those are created by builds that take the shared flock (see
    // LockAndCheckLinked), so an exclusive non-blocking lock succeeds only when
    // no user of the segment is alive. Older builds' fixed names, other users'
    // segments and anything else are left alone. The inode is re-checked
    // after locking so a segment re-created under the same name in between is
    // never unlinked. Returns the number of segments removed.
    static int SweepOrphans(const char* name_prefix) {
        const std::string want = std::string(SHM_NAME_PREFIX).substr(1) + GetShmUserTag() + name_prefix;
        DIR* dir = opendir("/dev/shm");
        if (dir == nullptr) {
            return 0;
        }
        int removed = 0;
        while (struct dirent* e = readdir(dir)) {
            if (strncmp(e->d_name, want.c_str(), want.size()) != 0 || !HasRunIdSuffix(e->d_name + want.size())) {
                continue;
            }
            const std::string name = std::string("/") + e->d_name;
            struct stat st;
            if (fstatat(dirfd(dir), e->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0 ||
                !S_ISREG(st.st_mode) || st.st_uid != geteuid()) {
                continue;
            }
            const int fd = shm_open(name.c_str(), O_RDWR, 0);
            if (fd == -1) {
                continue;
            }
            struct stat open_st, named_st;
            if (flock(fd, LOCK_EX | LOCK_NB) == 0 &&
                fstat(fd, &open_st) == 0 && fstatat(dirfd(dir), e->d_name, &named_st, AT_SYMLINK_NOFOLLOW) == 0 &&
                open_st.st_dev == named_st.st_dev && open_st.st_ino == named_st.st_ino &&
                shm_unlink(name.c_str()) == 0) {
                ++removed;
            }
            close(fd);
        }
        closedir(dir);
        return removed;
    }

    SharedMemoryReturnStatus AttachWrite(const char* session, size_t size) {
        if (p_data_ != nullptr) {
            if (open_mode == SHM_OPEN_WRITE) {
                // Already attached for writing in this process: idempotent no-op.
                return SHM_SUCCESS;
            }

            SoftRelease();
        }

        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        handle_ = shm_open(shm_name_, O_RDWR, S_IRUSR | S_IWUSR);
        if (handle_ == -1) {
            return ReportOpenFailure(session, errno);
        }
        if (!VerifyOwnerOnly(false)) {
            return SHM_FAILED;
        }

        if (MapOrFail(PROT_READ | PROT_WRITE) != SHM_SUCCESS) {
            return SHM_FAILED;
        }
        open_mode = SHM_OPEN_WRITE;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus AttachRead(const char* session, size_t size) {
        if (p_data_ != nullptr) {
            if (open_mode == SHM_OPEN_READ) {
                // Already attached for reading in this process: idempotent no-op.
                return SHM_SUCCESS;
            }

            std::cout << "[INFO] session " << session << " is already mapped in write mode" << std::endl;
            SoftRelease();
        }

        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        handle_ = shm_open(shm_name_, O_RDONLY, S_IRUSR | S_IWUSR);
        if (handle_ == -1) {
            return ReportOpenFailure(session, errno);
        }
        if (!VerifyOwnerOnly(true)) {
            return SHM_FAILED;
        }

        if (MapOrFail(PROT_READ) != SHM_SUCCESS) {
            return SHM_FAILED;
        }
        open_mode = SHM_OPEN_READ;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus SoftRelease() {
        if (p_data_ != nullptr) {
            // unmap shared memory
            if (munmap((void*)p_data_, shm_size_) != 0) {
                std::cerr << "[ERROR] Failed to unmap shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
                return SHM_FAILED;
            }
            p_data_ = nullptr;

            if (close(handle_) != 0) {
                std::cerr << "[ERROR] Failed to close shared memory descriptor (" << GetErrorMessage(errno) << ")" << std::endl;
                handle_ = -1;
                return SHM_FAILED;
            }
            handle_ = -1;
        }

        open_mode = SHM_OPEN_NONE;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus Release() {
        if (p_data_ != nullptr) {
            if (SoftRelease() == SHM_FAILED) {
                return SHM_FAILED;
            }

            // unlink the shared memory (delete the memory)
            // ENOENT is OK: the name may have been already unlinked by a stop command
            if (shm_unlink(shm_name_) != 0 && errno != ENOENT) {
                std::cerr << "[ERROR] Failed to unlink shared memory " << shm_name_ << " (" << GetErrorMessage(errno) << ")" << std::endl;
                return SHM_FAILED;
            }

            p_data_ = nullptr;
        }

        open_mode = SHM_OPEN_NONE;
        return SHM_SUCCESS;
    }

#else /* _WIN32 */

    static std::string WinErrorMessage(DWORD err) {
        char* text = nullptr;
        const DWORD len = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                                         nullptr, err, 0, reinterpret_cast<LPSTR>(&text), 0, nullptr);
        std::string s = (len && text) ? std::string(text, len) : ("error " + std::to_string(err));
        if (text) {
            LocalFree(text);
        }
        while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ')) {
            s.pop_back();
        }
        return s;
    }

    // Attach*: OpenFileMappingA failed. A missing mapping is the normal "session
    // stopped" case; access denied means a mapping under our name that belongs
    // to another account, and is an error, not a stopped session.
    SharedMemoryReturnStatus ReportOpenFailure(const char* session, DWORD err) {
        if (err == ERROR_FILE_NOT_FOUND) {
            std::cerr << "[WARNING] Session " << session << " is already stopped" << std::endl;
            return SHM_STOPPED;
        }
        if (err == ERROR_ACCESS_DENIED) {
            std::cerr << "[ERROR] Shared memory " << shm_name_ << " exists but is not accessible: it was created under another account"
                      << " -- report it to the administrator" << std::endl;
        } else {
            std::cerr << "[ERROR] Failed to open shared memory for session " << session << " (" << WinErrorMessage(err) << ")" << std::endl;
        }
        return SHM_FAILED;
    }

    SharedMemoryReturnStatus Create(const char* session, size_t size) {
        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        hMapFile_ = CreateFileMappingA(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(size),
            shm_name_
        );

        if (!hMapFile_) {
            std::cerr <<"[ERROR] Failed to create shared memory for session " << session << " (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
            return SHM_FAILED;
        }

        bool already_exists = (GetLastError() == ERROR_ALREADY_EXISTS);

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_ALL_ACCESS, 0, 0, shm_size_);
        if (!p_data_) {
            const DWORD err = GetLastError();
            CloseHandle(hMapFile_);
            hMapFile_ = nullptr;
            std::cerr << "[ERROR] Failed to map shared memory for session " << session << " (" << WinErrorMessage(err) << ")" << std::endl;
            return SHM_FAILED;
        }

        if (already_exists) {
            return SHM_ALREADY_EXISTS;
        }

        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus AttachWrite(const char* session, size_t size) {
        if (p_data_ != nullptr) {
            if (open_mode == SHM_OPEN_WRITE) {
                // Already attached for writing in this process: idempotent no-op.
                return SHM_SUCCESS;
            }

            UnmapViewOfFile(p_data_);
            p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_WRITE, 0, 0, shm_size_);
            if (!p_data_) {
                std::cerr << "[ERROR] Failed to map shared memory (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
                CloseHandle(hMapFile_);
                return SHM_FAILED;
            }
            open_mode = SHM_OPEN_WRITE;
            return SHM_SUCCESS;
        }

        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        hMapFile_ = OpenFileMappingA(FILE_MAP_WRITE, FALSE, shm_name_);
        if (!hMapFile_) {
            return ReportOpenFailure(session, GetLastError());
        }

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_WRITE, 0, 0, shm_size_);
        if (!p_data_) {
            std::cerr << "[ERROR] Failed to map shared memory (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
            CloseHandle(hMapFile_);
            hMapFile_ = nullptr;
            return SHM_FAILED;
        }

        open_mode = SHM_OPEN_WRITE;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus AttachRead(const char* session, size_t size) {
        if (p_data_ != nullptr) {
            if (open_mode == SHM_OPEN_READ) {
                // Already attached for reading in this process: idempotent no-op.
                return SHM_SUCCESS;
            }

            std::cout << "[INFO] session " << session << " is already mapped in write mode" << std::endl;
            UnmapViewOfFile(p_data_);
            p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_READ, 0, 0, shm_size_);
            if (!p_data_) {
                std::cerr << "[ERROR] Failed to map shared memory (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
                CloseHandle(hMapFile_);
                return SHM_FAILED;
            }
            open_mode = SHM_OPEN_READ;
            return SHM_SUCCESS;
        }

        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        hMapFile_ = OpenFileMappingA(FILE_MAP_READ, FALSE, shm_name_);
        if (!hMapFile_) {
            return ReportOpenFailure(session, GetLastError());
        }

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_READ, 0, 0, shm_size_);
        if (!p_data_) {
            std::cerr << "[ERROR] Failed to map shared memory (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
            CloseHandle(hMapFile_);
            hMapFile_ = nullptr;
            return SHM_FAILED;
        }

        open_mode = SHM_OPEN_READ;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus SoftRelease() {
        if (p_data_ != nullptr) {
            UnmapViewOfFile(p_data_);
            p_data_ = nullptr;

            if (hMapFile_) {
                if (!CloseHandle(hMapFile_)) {
                    std::cerr << "[ERROR] Failed to close shared memory handle (" << WinErrorMessage(GetLastError()) << ")" << std::endl;
                    return SHM_FAILED;
                }
            }
        }

        open_mode = SHM_OPEN_NONE;
        return SHM_SUCCESS;
    }

    SharedMemoryReturnStatus Release() {
        return SoftRelease();
    }
#endif /* _WIN32 */
};

#endif // PTI_TOOLS_UNITRACE_UTILS_SHARED_MEMORY_H_


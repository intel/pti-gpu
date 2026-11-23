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
// A stale segment from the SAME user is recreated by Create(force_recreate).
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
        return std::to_string(getuid()) + "_";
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
            std::cerr << "[ERROR] Session identifier is too long (maximum " << max_len << " }" << std::endl;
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

public:
    void* GetPtr() {
        return p_data_;
    }

#ifndef _WIN32
    // An existing segment keeps the mode it was created with; shm_open's mode
    // argument does not apply to it. Never map a control block we do not own
    // or that others can access: a segment left 0666 by an older build, or one
    // another local user pre-created under our name (sticky /dev/shm allows
    // that). On failure the descriptor is closed and handle_ reset.
    bool VerifyOwnerOnly(const char* session) {
        struct stat st;
        if (fstat(handle_, &st) != 0) {
            std::cerr << "[ERROR] Failed to stat shared memory for session " << session << " (" << GetErrorMessage(errno) << ")" << std::endl;
        } else if (st.st_uid != geteuid() || (st.st_mode & (S_IRWXG | S_IRWXO)) != 0) {
            std::cerr << "[ERROR] Shared memory " << shm_name_ << " exists with unsafe ownership or permissions (mode "
                      << std::oct << (st.st_mode & 0777) << std::dec << "). If it is yours, remove it with: rm /dev/shm" << shm_name_
                      << "; otherwise it was created by another user -- report it to the administrator." << std::endl;
        } else {
            return true;
        }
        close(handle_);
        handle_ = -1;
        return false;
    }

    SharedMemoryReturnStatus Create(const char* session, size_t size, bool force_recreate = false) {
        // create shared memory object
        if (!SetSessionNameSize(session, size)) {
            return SHM_FAILED;
        }

        bool already_existed = false;
        handle_ = shm_open(shm_name_, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
        if (handle_ == -1) {
            if (errno == EEXIST && force_recreate) {
                // Stale shared memory from abnormal termination; clean up and recreate.
                // The name is per-user, so this process owns the stale segment and
                // may unlink it. Report if it still fails so the retry's EEXIST
                // below is diagnosable.
                if (shm_unlink(shm_name_) != 0 && errno != ENOENT) {
                    std::cerr << "[WARNING] Failed to remove stale shared memory " << shm_name_ << " (" << GetErrorMessage(errno) << ")" << std::endl;
                }
                handle_ = shm_open(shm_name_, O_CREAT | O_EXCL | O_RDWR, S_IRUSR | S_IWUSR);
            } else if (errno == EEXIST) {
                handle_ = shm_open(shm_name_, O_CREAT | O_RDWR, S_IRUSR | S_IWUSR);
                already_existed = true;
            }
            if (handle_ == -1) {
                std::cerr << "[ERROR] Failed to create shared memory for session " << session << " (" << GetErrorMessage(errno) << ")" << std::endl;
                return SHM_FAILED;
            }
        }

        if (already_existed && !VerifyOwnerOnly(session)) {
            return SHM_FAILED;
        }

        // set size of shared memory
        if (ftruncate(handle_, size) == -1) {
            std::cerr << "[ERROR] Failed to set temporal control size" << std::endl;
            return SHM_FAILED;
        }

        // map shared memory
        p_data_ = mmap(0, size, PROT_READ | PROT_WRITE, MAP_SHARED, handle_, 0);
        if (p_data_ == MAP_FAILED) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
            return SHM_FAILED;
        }

        return already_existed ? SHM_ALREADY_EXISTS : SHM_SUCCESS;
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
            std::cerr << "[WARNING] Session " << session << " is already stopped" << std::endl;
            return SHM_STOPPED;
        }
        if (!VerifyOwnerOnly(session)) {
            return SHM_FAILED;
        }

        // map shared memory
        p_data_ = mmap(0, shm_size_, PROT_READ | PROT_WRITE, MAP_SHARED, handle_, 0);
        if (p_data_ == MAP_FAILED) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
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
            std::cerr << "[WARNING] Session " << session << " is already stopped" << std::endl;
            return SHM_STOPPED;
        }
        if (!VerifyOwnerOnly(session)) {
            return SHM_FAILED;
        }

        // map shared memory
        p_data_ = mmap(0, shm_size_, PROT_READ, MAP_SHARED, handle_, 0);
        if (p_data_ == MAP_FAILED) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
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
                return SHM_FAILED;
            }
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

    SharedMemoryReturnStatus Create(const char* session, size_t size, bool force_recreate = false) {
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
            std::cerr <<"[ERROR] Failed to create shared memory for session " << session << " (" << GetErrorMessage(errno) << ")" << std::endl;
            return SHM_FAILED;
        }

        bool already_exists = (GetLastError() == ERROR_ALREADY_EXISTS);

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_ALL_ACCESS, 0, 0, shm_size_);
        if (!p_data_) {
            CloseHandle(hMapFile_);
            hMapFile_ = nullptr;
            std::cerr << "[ERROR] Failed to map shared memory for session " << session << " (" << GetErrorMessage(errno) << ")" << std::endl;
            return SHM_FAILED;
        }

        if (already_exists && !force_recreate) {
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
                std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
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
            std::cerr << "[ERROR] Session " << session << " does not exist or cannot be opened (" << GetErrorMessage(errno) << ")" << std::endl;
            return SHM_FAILED;
        }

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_WRITE, 0, 0, shm_size_);
        if (!p_data_) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
            CloseHandle(hMapFile_);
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
                std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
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
            std::cerr << "[ERROR] Session " << session << " does not exist or cannot be opened or stopped (" << GetErrorMessage(errno) << ")" << std::endl;
            return SHM_STOPPED;
        }

        p_data_ = MapViewOfFile(hMapFile_, FILE_MAP_READ, 0, 0, shm_size_);
        if (!p_data_) {
            std::cerr << "[ERROR] Failed to map shared memory (" << GetErrorMessage(errno) << ")" << std::endl;
            CloseHandle(hMapFile_);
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
                    std::cerr << "[ERROR] Failed to close shared memory handle (" << GetErrorMessage(errno) << ")" << std::endl;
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


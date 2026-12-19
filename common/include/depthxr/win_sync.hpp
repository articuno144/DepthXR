#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace depthxr {

inline uint64_t now_ms() noexcept {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

class UniqueHandle {
public:
    UniqueHandle() = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle_(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.handle_) {
        other.handle_ = nullptr;
    }
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    void reset(HANDLE new_handle = nullptr) noexcept {
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = new_handle;
    }

    HANDLE get() const noexcept { return handle_; }
    explicit operator bool() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_ = nullptr;
};

template <typename T>
class SharedMemoryMapping {
public:
    SharedMemoryMapping() = default;
    ~SharedMemoryMapping() { close(); }

    SharedMemoryMapping(const SharedMemoryMapping&) = delete;
    SharedMemoryMapping& operator=(const SharedMemoryMapping&) = delete;

    bool create_or_open(const wchar_t* name, bool* out_created_new = nullptr) noexcept {
        close();
        HANDLE h = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(T)),
            name);
        if (!h) return false;

        const bool existed = (GetLastError() == ERROR_ALREADY_EXISTS);
        if (out_created_new) *out_created_new = !existed;

        void* ptr = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(T));
        if (!ptr) {
            CloseHandle(h);
            return false;
        }

        if (!existed) {
            std::memset(ptr, 0, sizeof(T));
        }

        mapping_.reset(h);
        view_ = static_cast<T*>(ptr);
        return true;
    }

    bool open_existing(const wchar_t* name) noexcept {
        close();
        HANDLE h = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        if (!h) return false;

        void* ptr = MapViewOfFile(h, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(T));
        if (!ptr) {
            CloseHandle(h);
            return false;
        }

        mapping_.reset(h);
        view_ = static_cast<T*>(ptr);
        return true;
    }

    void close() noexcept {
        if (view_) {
            UnmapViewOfFile(view_);
            view_ = nullptr;
        }
        mapping_.reset();
    }

    T* get() noexcept { return view_; }
    const T* get() const noexcept { return view_; }
    explicit operator bool() const noexcept { return view_ != nullptr; }

private:
    UniqueHandle mapping_;
    T* view_ = nullptr;
};

// Duplicate a Windows NT handle (shared GPU texture or shared GPU fence) from another process
// running in the same desktop session (no Administrator privileges required).
inline bool duplicate_handle_from_process(
    uint32_t source_pid,
    uint64_t source_handle_value,
    UniqueHandle& out_local_handle,
    DWORD* out_win32_error = nullptr) noexcept
{
    out_local_handle.reset();
    if (source_pid == 0 || source_handle_value == 0) {
        if (out_win32_error) *out_win32_error = ERROR_INVALID_PARAMETER;
        return false;
    }

    UniqueHandle src_proc(OpenProcess(PROCESS_DUP_HANDLE, FALSE, static_cast<DWORD>(source_pid)));
    if (!src_proc) {
        if (out_win32_error) *out_win32_error = GetLastError();
        return false;
    }

    HANDLE local = nullptr;
    const BOOL ok = DuplicateHandle(
        src_proc.get(),
        reinterpret_cast<HANDLE>(static_cast<uintptr_t>(source_handle_value)),
        GetCurrentProcess(),
        &local,
        0,
        FALSE,
        DUPLICATE_SAME_ACCESS);
    if (!ok) {
        if (out_win32_error) *out_win32_error = GetLastError();
        return false;
    }

    out_local_handle.reset(local);
    if (out_win32_error) *out_win32_error = ERROR_SUCCESS;
    return true;
}

inline std::string get_current_exe_filename() {
    char buf[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (len == 0) return "unknown.exe";
    std::string full(buf, len);
    const size_t slash = full.find_last_of("\\/");
    return (slash != std::string::npos) ? full.substr(slash + 1) : full;
}

} // namespace depthxr

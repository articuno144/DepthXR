#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <cstdint>
#include <string>

namespace depthxr {

// Heartbeats cross process boundaries, so they need a clock every process reads the same way.
inline uint64_t now_ms() noexcept {
    return GetTickCount64();
}

// The add-on and the host find each other through kernel objects with fixed names. A test puts a
// name of its own into DEPTHXR_INSTANCE, which the processes it starts inherit, and so stays
// clear of a game that is running on the same machine.
inline std::wstring instance_object_name(const wchar_t* name) {
    const DWORD size = GetEnvironmentVariableW(L"DEPTHXR_INSTANCE", nullptr, 0);
    if (size <= 1) return name;
    std::wstring instance(size, L'\0');
    instance.resize(GetEnvironmentVariableW(L"DEPTHXR_INSTANCE", instance.data(), size));
    return std::wstring(name) + L"_" + instance;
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

    // A new page-file mapping starts zero-filled.
    bool create_or_open(const wchar_t* name) noexcept {
        close();
        HANDLE h = CreateFileMappingW(
            INVALID_HANDLE_VALUE,
            nullptr,
            PAGE_READWRITE,
            0,
            static_cast<DWORD>(sizeof(T)),
            name);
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

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

inline std::string wide_to_utf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::wstring get_current_exe_path() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size()) {
            buf.resize(len);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

// UTF-8, for display and for the shared-memory block.
inline std::string get_current_exe_filename() {
    const std::wstring full = get_current_exe_path();
    if (full.empty()) return "unknown.exe";
    const size_t slash = full.find_last_of(L"\\/");
    return wide_to_utf8((slash != std::wstring::npos) ? full.substr(slash + 1) : full);
}

}

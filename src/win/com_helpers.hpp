#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <avrt.h>
#include <combaseapi.h>
#include <objidl.h>
#include <propkeydef.h>
#include <unknwn.h>

#include <cstdio>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace calltap::win {

// Inline constexpr constants avoid Windows SDK INITGUID / ksguid.lib linkage issues.
inline constexpr PROPERTYKEY kPkeyDeviceFriendlyName = {
    {0xa45c254eu, 0xdf1cu, 0x4efdu, {0x80u, 0x20u, 0x67u, 0xd1u, 0x46u, 0xa8u, 0x50u, 0xe0u}},
    14u
};

inline constexpr GUID kKsSubtypePcm = {
    0x00000001u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u}
};

inline constexpr GUID kKsSubtypeIeeeFloat = {
    0x00000003u, 0x0000u, 0x0010u, {0x80u, 0x00u, 0x00u, 0xaau, 0x00u, 0x38u, 0x9bu, 0x71u}
};

// Minimal zero-dependency COM smart pointer (replaces WRL/WIL).
template <typename T>
class ComPtr {
public:
    ComPtr() noexcept = default;
    ComPtr(std::nullptr_t) noexcept {}
    explicit ComPtr(T* ptr) noexcept : ptr_(ptr) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_) ptr_->AddRef();
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}

    ~ComPtr() { Reset(); }

    ComPtr& operator=(std::nullptr_t) noexcept {
        Reset();
        return *this;
    }

    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            ComPtr tmp(other);
            Swap(tmp);
        }
        return *this;
    }

    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            Reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void Attach(T* ptr) noexcept {
        Reset();
        ptr_ = ptr;
    }

    T* Detach() noexcept { return std::exchange(ptr_, nullptr); }

    void Reset() noexcept {
        if (ptr_) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

    void Swap(ComPtr& other) noexcept { std::swap(ptr_, other.ptr_); }

    T* Get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

    T** GetAddressOf() noexcept { return &ptr_; }
    T** ReleaseAndGetAddressOf() noexcept {
        Reset();
        return &ptr_;
    }

    void** ReleaseAndGetVoidAddressOf() noexcept {
        Reset();
        return reinterpret_cast<void**>(&ptr_);
    }

    template <typename U>
    HRESULT As(ComPtr<U>& out) const noexcept {
        if (!ptr_) {
            out.Reset();
            return E_POINTER;
        }
        return ptr_->QueryInterface(__uuidof(U), out.ReleaseAndGetVoidAddressOf());
    }

private:
    T* ptr_ = nullptr;
};

class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : h_(h) {}
    ~UniqueHandle() { Reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : h_(std::exchange(other.h_, nullptr)) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            Reset(std::exchange(other.h_, nullptr));
        }
        return *this;
    }

    void Reset(HANDLE new_h = nullptr) noexcept {
        if (h_ != nullptr && h_ != INVALID_HANDLE_VALUE) {
            CloseHandle(h_);
        }
        h_ = new_h;
    }

    HANDLE Get() const noexcept { return h_; }
    bool Valid() const noexcept { return h_ != nullptr && h_ != INVALID_HANDLE_VALUE; }
    explicit operator bool() const noexcept { return Valid(); }

private:
    HANDLE h_ = nullptr;
};

template <typename T>
class CoTaskMemPtr {
public:
    CoTaskMemPtr() noexcept = default;
    explicit CoTaskMemPtr(T* ptr) noexcept : ptr_(ptr) {}
    ~CoTaskMemPtr() { Reset(); }

    CoTaskMemPtr(const CoTaskMemPtr&) = delete;
    CoTaskMemPtr& operator=(const CoTaskMemPtr&) = delete;

    CoTaskMemPtr(CoTaskMemPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    CoTaskMemPtr& operator=(CoTaskMemPtr&& other) noexcept {
        if (this != &other) {
            Reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }

    void Reset() noexcept {
        if (ptr_) {
            CoTaskMemFree(ptr_);
            ptr_ = nullptr;
        }
    }

    T* Get() const noexcept { return ptr_; }
    T* operator->() const noexcept { return ptr_; }
    T** ReleaseAndGetAddressOf() noexcept {
        Reset();
        return &ptr_;
    }
    explicit operator bool() const noexcept { return ptr_ != nullptr; }

private:
    T* ptr_ = nullptr;
};

class ScopedComInit {
public:
    explicit ScopedComInit(DWORD coinit = COINIT_MULTITHREADED) noexcept {
        hr_ = CoInitializeEx(nullptr, coinit);
        should_uninit_ = (hr_ == S_OK || hr_ == S_FALSE);
    }

    ~ScopedComInit() {
        if (should_uninit_) {
            CoUninitialize();
        }
    }

    ScopedComInit(const ScopedComInit&) = delete;
    ScopedComInit& operator=(const ScopedComInit&) = delete;

    HRESULT Result() const noexcept { return hr_; }
    bool Ok() const noexcept { return SUCCEEDED(hr_) || hr_ == RPC_E_CHANGED_MODE; }

private:
    HRESULT hr_ = E_FAIL;
    bool should_uninit_ = false;
};

class ScopedMmcssThread {
public:
    explicit ScopedMmcssThread(const wchar_t* task_name = L"Pro Audio") noexcept {
        DWORD task_index = 0;
        handle_ = AvSetMmThreadCharacteristicsW(task_name, &task_index);
        if (handle_) {
            AvSetMmThreadPriority(handle_, AVRT_PRIORITY_HIGH);
        }
    }

    ~ScopedMmcssThread() {
        if (handle_) {
            AvRevertMmThreadCharacteristics(handle_);
        }
    }

    ScopedMmcssThread(const ScopedMmcssThread&) = delete;
    ScopedMmcssThread& operator=(const ScopedMmcssThread&) = delete;

private:
    HANDLE handle_ = nullptr;
};

inline std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

inline std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return {};
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), out.data(), needed, nullptr, nullptr);
    return out;
}

inline std::string FormatHResult(HRESULT hr) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned int>(hr));
    return std::string(buf);
}

// Overflow-safe monotonic QueryPerformanceCounter converter to 100ns units (matching WASAPI pu64QPCPosition).
inline uint64_t QpcNow100ns() noexcept {
    static const uint64_t freq = []() noexcept {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        return f.QuadPart > 0 ? static_cast<uint64_t>(f.QuadPart) : 10'000'000ULL;
    }();
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const uint64_t ticks = static_cast<uint64_t>(now.QuadPart);
    const uint64_t sec = ticks / freq;
    const uint64_t rem = ticks % freq;
    return sec * 10'000'000ULL + (rem * 10'000'000ULL) / freq;
}

inline int64_t QpcNowMs() noexcept {
    return static_cast<int64_t>(QpcNow100ns() / 10'000ULL);
}

} // namespace calltap::win

#pragma once

#include <windows.h>
#include <string>

struct Handle {
    HANDLE value{};
    explicit Handle(HANDLE handle = nullptr) : value(handle) {}
    ~Handle() { if (*this) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
};

inline std::wstring ipc_name(DWORD pid, const wchar_t* suffix) {
    return L"Local\\squirtlesviper.v1." + std::to_wstring(pid) + suffix;
}

inline constexpr wchar_t squirtlesviper_window_class[] = L"squirtlesviper.Menu";

enum class Startup : LONG {
    Starting,
    Ready,
    InvalidWindow,
    GraphicsError,
};

struct Session {
    ULONG_PTR game_window;
    volatile LONG startup;
};

struct SessionView {
    Session* data;
    SessionView(HANDLE map, DWORD access)
        : data(static_cast<Session*>(MapViewOfFile(map, access, 0, 0, sizeof(Session)))) {}
    ~SessionView() { if (data) UnmapViewOfFile(data); }
    SessionView(const SessionView&) = delete;
    SessionView& operator=(const SessionView&) = delete;
};

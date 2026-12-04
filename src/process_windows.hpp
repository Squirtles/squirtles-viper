#pragma once

#include <windows.h>
#include <filesystem>
#include <string>
#include <vector>

namespace process_windows {

struct Target {
    DWORD pid{};
    HWND window{};
    std::wstring path;
    std::wstring process_name;
    std::wstring title;
    LONG64 area{};
};

inline std::wstring process_path(HANDLE process) {
    std::wstring path(32768, L'\0');
    DWORD size = static_cast<DWORD>(path.size());
    if (!QueryFullProcessImageNameW(process, 0, path.data(), &size)) return {};
    path.resize(size);
    return path;
}

inline BOOL CALLBACK collect_window(HWND window, LPARAM param) {
    if (!IsWindowVisible(window) || !GetWindowTextLengthW(window) ||
        GetWindow(window, GW_OWNER)) return TRUE;

    DWORD pid{};
    GetWindowThreadProcessId(window, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return TRUE;
    const auto path = process_path(process);
    USHORT process_machine{}, native_machine{};
    const bool supported_architecture = IsWow64Process2(process, &process_machine, &native_machine) &&
        process_machine == IMAGE_FILE_MACHINE_UNKNOWN && native_machine == IMAGE_FILE_MACHINE_AMD64;
    CloseHandle(process);
    if (path.empty() || !supported_architecture) return TRUE;

    wchar_t title[512]{};
    GetWindowTextW(window, title, 512);
    RECT bounds{};
    if (!GetClientRect(window, &bounds) || bounds.right <= 0 || bounds.bottom <= 0) return TRUE;
    const auto area = static_cast<LONG64>(bounds.right) * bounds.bottom;
    const auto process_name = std::filesystem::path(path).filename().wstring();
    auto& targets = *reinterpret_cast<std::vector<Target>*>(param);
    for (auto& existing : targets) {
        if (existing.pid != pid) continue;
        if (existing.area < area) existing = Target{pid, window, path, process_name, title, area};
        return TRUE;
    }
    targets.push_back(Target{pid, window, path, process_name, title, area});
    return TRUE;
}

inline std::vector<Target> find_targets() {
    std::vector<Target> targets;
    EnumWindows(collect_window, reinterpret_cast<LPARAM>(&targets));
    return targets;
}

} // namespace process_windows

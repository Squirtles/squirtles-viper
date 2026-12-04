#include "ipc.hpp"
#include "diagnostics.hpp"
#include "game_features.hpp"
#include "i18n.hpp"
#include "logger.hpp"
#include "lua_scripts.hpp"
#include "moddata.hpp"
#include "native_explorer.hpp"
#include "native_invoker.hpp"
#include "player_progress.hpp"
#include "trace.hpp"
#include "trainer_features.hpp"
#include "vehicle_spawn.hpp"
#include "world_features.hpp"

#include <d3d11.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <set>
#include <sstream>
#include <thread>
#include <vector>

#include <imgui.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace {

using Microsoft::WRL::ComPtr;
using i18n::Text;

// ---------------------------------------------------------------------------
// Catalogs
// ---------------------------------------------------------------------------

struct WeaponPreset {
    std::uint32_t key;
    const char* name;
    int category;
};

constexpr WeaponPreset weapon_presets[]{
#include "weapon_catalog.inc"
};

constexpr const char* weapon_categories[][2]{
    {"Pistols", "手枪"}, {"Revolvers", "左轮手枪"}, {"Submachine Guns", "冲锋枪"},
    {"Shotguns", "霰弹枪"}, {"Assault Rifles", "突击步枪"}, {"Tactical Rifles", "战术步枪"},
    {"Sniper Rifles", "狙击步枪"}, {"Machine Guns", "机枪"}, {"Launchers", "发射器"},
    {"Explosives", "爆炸物"}, {"Special", "特殊武器"}, {"Melee", "近战武器"},
    {"Sports", "运动装备"}, {"Equipment", "装备"},
};

// ---------------------------------------------------------------------------
// Design tokens (pixel values are multiplied by the DPI scale)
// ---------------------------------------------------------------------------

namespace palette {
constexpr ImU32 rgb(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
constexpr ImVec4 vec(int r, int g, int b, int a = 255) {
    return ImVec4(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
}
constexpr ImU32 kBackground = rgb(9, 12, 20);
constexpr ImU32 kSidebar = rgb(12, 16, 26);
constexpr ImU32 kHeader = rgb(12, 16, 26);
constexpr ImU32 kCard = rgb(17, 23, 37);
constexpr ImU32 kCardBorder = rgb(32, 43, 66);
constexpr ImU32 kHairline = rgb(28, 37, 57);
constexpr ImU32 kText = rgb(230, 237, 247);
constexpr ImU32 kMuted = rgb(138, 152, 179);
constexpr ImU32 kFaint = rgb(86, 99, 125);
constexpr ImU32 kAccent = rgb(45, 212, 191);   // shell teal
constexpr ImU32 kAccent2 = rgb(96, 165, 250);  // water blue
constexpr ImU32 kAccentSoft = rgb(45, 212, 191, 38);
constexpr ImU32 kGood = rgb(52, 211, 153);
constexpr ImU32 kWarn = rgb(251, 191, 36);
constexpr ImU32 kBad = rgb(248, 113, 113);
constexpr ImU32 kInfo = rgb(96, 165, 250);
} // namespace palette

float g_scale = 1.0f;
float px(float value) { return value * g_scale; }

std::string utf8(const std::wstring& text) { return trace::to_utf8(text); }

// Visible part of an ImGui label ("Player###player" -> "Player").
std::string visible(const char* label) {
    std::string text(label ? label : "");
    const auto id = text.find("##");
    if (id != std::string::npos) text.resize(id);
    return text;
}

ImVec4 to_vec(ImU32 color) { return ImGui::ColorConvertU32ToFloat4(color); }

ImU32 with_alpha(ImU32 color, float alpha) {
    auto v = to_vec(color);
    v.w *= alpha;
    return ImGui::ColorConvertFloat4ToU32(v);
}

ImU32 mix(ImU32 a, ImU32 b, float t) {
    const auto x = to_vec(a), y = to_vec(b);
    return ImGui::ColorConvertFloat4ToU32(ImVec4(x.x + (y.x - x.x) * t, x.y + (y.y - x.y) * t,
        x.z + (y.z - x.z) * t, x.w + (y.w - x.w) * t));
}

// Classifies a status message for colour: failure, pending or success.
ImU32 status_color(const char* english) {
    std::string text(english ? english : "");
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* bad : {"fail", "unavailable", "not ready", "could not", "error", "invalid", "required", "timed out", "not found"})
        if (text.find(bad) != std::string::npos) return palette::kBad;
    for (const char* busy : {"queued", "waiting", "pending", "already", "busy", "loading", "requested"})
        if (text.find(busy) != std::string::npos) return palette::kInfo;
    return palette::kGood;
}

// ---------------------------------------------------------------------------
// Settings (%LOCALAPPDATA%\squirtlesviper\settings.ini)
// ---------------------------------------------------------------------------

class Settings {
public:
    void load() {
        values_.clear();
        std::ifstream stream(path());
        std::string line;
        while (std::getline(stream, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const auto eq = line.find('=');
            if (eq == std::string::npos || line.empty() || line[0] == '#') continue;
            values_[line.substr(0, eq)] = line.substr(eq + 1);
        }
    }
    void save() const {
        std::string text = "# Squirtles VIper menu settings\n";
        for (const auto& [key, value] : values_) text += key + "=" + value + "\n";
        trace::write_root_file(L"settings.ini", text);
    }
    bool get(const std::string& key, bool fallback) const {
        const auto found = values_.find(key);
        return found == values_.end() ? fallback : found->second == "1" || found->second == "true";
    }
    std::string get(const std::string& key, const std::string& fallback) const {
        const auto found = values_.find(key);
        return found == values_.end() ? fallback : found->second;
    }
    void set(const std::string& key, bool value) { values_[key] = value ? "1" : "0"; save(); }
    void set(const std::string& key, const std::string& value) { values_[key] = value; save(); }

private:
    static std::filesystem::path path() { return std::filesystem::path(trace::app_root()) / L"settings.ini"; }
    std::map<std::string, std::string> values_;
};

// ---------------------------------------------------------------------------
// Window procedure
// ---------------------------------------------------------------------------

#if defined(SQUIRTLESVIPER_TESTING)
std::atomic<bool> test_visibility_override{};
#endif
std::atomic<int> g_header_height{56};
std::atomic<int> g_drag_right_limit{100000};

LRESULT CALLBACK menu_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
#if defined(SQUIRTLESVIPER_TESTING)
    // Let the desktop smoke test toggle visibility without stealing the user's focus.
    if (message == WM_APP + 1) {
        const bool visible = !test_visibility_override.load();
        test_visibility_override.store(visible);
        ShowWindow(window, visible ? SW_SHOW : SW_HIDE);
        lua_scripts::emit_event(visible ? "menu.open" : "menu.close");
        return 0;
    }
#endif
    if (message == WM_NCHITTEST) {
        const LRESULT hit = DefWindowProcW(window, message, wparam, lparam);
        if (hit != HTCLIENT) return hit;
        POINT point{static_cast<short>(LOWORD(lparam)), static_cast<short>(HIWORD(lparam))};
        if (!ScreenToClient(window, &point)) return hit;
        // The header strip drags the window, except for its buttons on the right.
        if (point.y >= 0 && point.y < g_header_height.load() && point.x < g_drag_right_limit.load()) return HTCAPTION;
        return hit;
    }
    if (message == WM_SYSCOMMAND && (wparam & 0xfff0) == SC_KEYMENU) return 0;
    if (message == WM_CLOSE) {
        ShowWindow(window, SW_HIDE);
        return 0;
    }
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(window, message, wparam, lparam)) return 1;
    return DefWindowProcW(window, message, wparam, lparam);
}

// ---------------------------------------------------------------------------
// Pages
// ---------------------------------------------------------------------------

enum class Page { Player, Attributes, Vehicle, Weapons, Map, World, Scripts, Natives, Developer, Session, Logs, Count };

struct PageInfo {
    Page page;
    Text title;
    Text description;
    const char* key;   // stable English key for the journal and settings
    char glyph;        // drawn monogram in the sidebar
};

constexpr PageInfo kPages[]{
    {Page::Player, Text::PlayerTab, Text::PlayerDesc, "player", 'P'},
    {Page::Attributes, Text::AttributesTab, Text::AttributesDesc, "attributes", 'A'},
    {Page::Vehicle, Text::VehicleTab, Text::VehicleDesc, "vehicle", 'V'},
    {Page::Weapons, Text::WeaponsTab, Text::WeaponsDesc, "weapons", 'W'},
    {Page::Map, Text::MapTab, Text::MapDesc, "map", 'M'},
    {Page::World, Text::WorldTab, Text::WorldDesc, "world", 'E'},
    {Page::Scripts, Text::ScriptsTab, Text::ScriptsDesc, "scripts", 'S'},
    {Page::Natives, Text::NativesTab, Text::NativesDesc, "natives", 'N'},
    {Page::Developer, Text::DeveloperTab, Text::DeveloperDesc, "developer", 'D'},
    {Page::Session, Text::SessionTab, Text::SessionDesc, "session", 'i'},
    {Page::Logs, Text::LogsTab, Text::LogsDesc, "logs", 'L'},
};

const PageInfo& page_info(Page page) {
    for (const auto& info : kPages) if (info.page == page) return info;
    return kPages[0];
}

struct Toast {
    std::string text;
    ImU32 color;
    double born;
};

// ---------------------------------------------------------------------------
// Menu
// ---------------------------------------------------------------------------

class Menu {
public:
    explicit Menu(HINSTANCE instance) : instance_(instance) {}
    ~Menu() {
        if (dump_thread_.joinable()) dump_thread_.join();
        trainer_features::set_menu_window(nullptr);
        if (dx11_ready_) ImGui_ImplDX11_Shutdown();
        if (win32_ready_) ImGui_ImplWin32_Shutdown();
        if (context_) ImGui::DestroyContext(context_);
        if (device_context_) device_context_->ClearState();
        if (window_) DestroyWindow(window_);
        if (class_registered_) UnregisterClassW(squirtlesviper_window_class, instance_);
    }

    bool initialize(HWND game) {
        settings_.load();
        auto_hide_ = settings_.get("auto_hide_on_focus_loss", false);
        trace::set_verbose_natives(settings_.get("trace_verbose_natives", true));
        for (int i = 0; i < static_cast<int>(trace::Channel::Count); ++i) {
            const auto channel = static_cast<trace::Channel>(i);
            trace::set_enabled(channel, settings_.get(std::string("trace_") + trace::channel_name(channel), true));
        }
        {
            std::istringstream favorites(settings_.get("explorer_favorites", std::string()));
            std::string item;
            while (std::getline(favorites, item, ',')) {
                try { if (!item.empty()) favorites_.insert(std::stoull(item, nullptr, 16)); } catch (...) {}
            }
        }
        const auto last_page = settings_.get("last_page", std::string("player"));
        for (const auto& info : kPages) if (last_page == info.key) page_ = info.page;

        WNDCLASSW cls{};
        cls.style = CS_DROPSHADOW;
        cls.lpfnWndProc = menu_proc;
        cls.hInstance = instance_;
        cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        cls.lpszClassName = squirtlesviper_window_class;
        class_registered_ = RegisterClassW(&cls) != 0;
        if (!class_registered_) return false;

        g_scale = static_cast<float>(GetDpiForWindow(game)) / USER_DEFAULT_SCREEN_DPI;
        if (g_scale <= 0) g_scale = 1.0f;
        width_ = static_cast<int>(px(1000));
        height_ = static_cast<int>(px(680));
        g_header_height.store(static_cast<int>(px(56)));
        g_drag_right_limit.store(width_ - static_cast<int>(px(64)));
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW, squirtlesviper_window_class, i18n::wide(language_, Text::AppTitle),
            WS_POPUP, 0, 0, width_, height_, game, nullptr, instance_, nullptr);
        if (!window_) return false;
        // Windows 11 rounded corners; ignored on Windows 10.
        const DWORD round = 2; // DWMWCP_ROUND
        DwmSetWindowAttribute(window_, 33 /* DWMWA_WINDOW_CORNER_PREFERENCE */, &round, sizeof(round));
        const COLORREF border = RGB(32, 43, 66);
        DwmSetWindowAttribute(window_, 34 /* DWMWA_BORDER_COLOR */, &border, sizeof(border));

        DXGI_SWAP_CHAIN_DESC desc{};
        desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        desc.BufferCount = 2;
        desc.OutputWindow = window_;
        desc.Windowed = TRUE;
        desc.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
        HRESULT result = create_device(D3D_DRIVER_TYPE_HARDWARE, desc);
        if (FAILED(result)) result = create_device(D3D_DRIVER_TYPE_WARP, desc);
        if (FAILED(result)) return false;

        ComPtr<ID3D11Texture2D> buffer;
        if (FAILED(swap_chain_->GetBuffer(0, IID_PPV_ARGS(&buffer))) ||
            FAILED(device_->CreateRenderTargetView(buffer.Get(), nullptr, &target_))) return false;
        ComPtr<IDXGIFactory> factory;
        if (SUCCEEDED(swap_chain_->GetParent(IID_PPV_ARGS(&factory)))) {
            factory->MakeWindowAssociation(window_, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
        }

        IMGUI_CHECKVERSION();
        context_ = ImGui::CreateContext();
        auto& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.LogFilename = nullptr;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
        load_fonts();
        refresh_language();
        apply_style();
        win32_ready_ = ImGui_ImplWin32_Init(window_);
        dx11_ready_ = win32_ready_ && ImGui_ImplDX11_Init(device_.Get(), device_context_.Get());
        trace::event(trace::Channel::Window, "menu.created", {
            {"width", width_}, {"height", height_}, {"dpi_scale", g_scale},
            {"cjk_font", chinese_font_available_}, {"auto_hide", auto_hide_}});
        return dx11_ready_;
    }

    void run(HWND game, HANDLE stop) {
        bool previous_insert = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
        bool previous_escape = false;
        int previous_focus = -1;
        bool previous_iconic = false;
        while (true) {
            const bool visible = IsWindowVisible(window_) != FALSE;
            const auto foreground = GetForegroundWindow();
            const bool focused = foreground == window_ || foreground == game;
            const DWORD timeout = visible ? (focused ? 12u : 33u) : 30u;
            const DWORD wait = MsgWaitForMultipleObjects(1, &stop, FALSE, timeout, QS_ALLINPUT);
            if (wait == WAIT_OBJECT_0 || wait == WAIT_FAILED || !IsWindow(game)) break;
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) return;
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            const auto fg = GetForegroundWindow();
            const bool insert = (GetAsyncKeyState(VK_INSERT) & 0x8000) != 0;
            const bool escape = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
            const bool insert_pressed = insert && !previous_insert;
            const bool escape_pressed = escape && !previous_escape;
            previous_insert = insert;
            previous_escape = escape;

            // Journal focus / minimize transitions.
            const int focus = fg == window_ ? 0 : fg == game ? 1 : 2;
            if (focus != previous_focus) {
                static constexpr const char* names[]{"menu", "game", "other"};
                trace::event(trace::Channel::Window, "focus.change", {
                    {"from", previous_focus < 0 ? "-" : names[previous_focus]}, {"to", names[focus]},
                    {"menu_visible", IsWindowVisible(window_) != FALSE}});
                previous_focus = focus;
            }
            const bool iconic = IsIconic(game) != FALSE;
            if (iconic != previous_iconic) {
                trace::event(trace::Channel::Window, iconic ? "game.minimized" : "game.restored", {});
                previous_iconic = iconic;
            }
            if (insert_pressed) trace::event(trace::Channel::Input, "key.insert", {{"focus", focus}});
            if (escape_pressed && fg == window_) trace::event(trace::Channel::Input, "key.escape", {});

            background_work(game);

            if (IsWindowVisible(window_)) {
#if defined(SQUIRTLESVIPER_TESTING)
                const bool test_override = test_visibility_override.load();
#else
                constexpr bool test_override = false;
#endif
                if ((insert_pressed && (fg == window_ || fg == game)) || (escape_pressed && fg == window_)) {
                    close(game, insert_pressed ? "insert" : "escape");
                } else if (auto_hide_ && !test_override && !iconic && fg != window_ && fg != game) {
                    // Optional legacy behaviour, off by default.
                    close(game, "focus_lost");
                } else if (iconic) {
                    // Owned windows are hidden with a minimized owner; nothing to draw.
                } else if (FAILED(draw())) {
                    trace::event(trace::Channel::Window, "present.failed", {});
                    break;
                }
            } else if (insert_pressed && fg == game && !iconic) {
                open(game);
            }
        }
        close(game, "session_end");
        if (dump_thread_.joinable()) dump_thread_.join();
    }

private:
    // -----------------------------------------------------------------------
    // Setup
    // -----------------------------------------------------------------------

    void load_fonts() {
        auto& io = ImGui::GetIO();
        std::wstring windows_directory(MAX_PATH, L'\0');
        const UINT length = GetWindowsDirectoryW(windows_directory.data(), static_cast<UINT>(windows_directory.size()));
        if (!length || length >= windows_directory.size()) {
            squirtlesviper_log::write("Windows font directory unavailable; using the default ImGui font.");
            return;
        }
        windows_directory.resize(length);
        const auto font_path = [&](const wchar_t* file) { return utf8(windows_directory + L"\\Fonts\\" + file); };
        const auto exists = [&](const wchar_t* file) {
            return GetFileAttributesW((windows_directory + L"\\Fonts\\" + file).c_str()) != INVALID_FILE_ATTRIBUTES;
        };
        const wchar_t* cjk = exists(L"msyh.ttc") ? L"msyh.ttc" : exists(L"simsun.ttc") ? L"simsun.ttc" : nullptr;
        const wchar_t* regular = exists(L"segoeui.ttf") ? L"segoeui.ttf" : cjk;
        const wchar_t* bold = exists(L"seguisb.ttf") ? L"seguisb.ttf" : exists(L"segoeuib.ttf") ? L"segoeuib.ttf" : regular;

        const auto add = [&](const wchar_t* primary, float size) -> ImFont* {
            if (!primary) return nullptr;
            ImFontConfig config{};
            config.Flags |= ImFontFlags_NoLoadError;
            config.OversampleH = 2;
            ImFont* font = io.Fonts->AddFontFromFileTTF(font_path(primary).c_str(), size, &config);
            if (font && cjk && primary != cjk) {
                ImFontConfig merge{};
                merge.Flags |= ImFontFlags_NoLoadError;
                merge.MergeMode = true;
                io.Fonts->AddFontFromFileTTF(font_path(cjk).c_str(), size, &merge);
            }
            return font;
        };
        font_regular_ = add(regular, 16.0f);
        font_bold_ = add(bold, 16.0f);
        chinese_font_available_ = cjk != nullptr && font_regular_ != nullptr;
        if (!font_bold_) font_bold_ = font_regular_;
        squirtlesviper_log::write(std::string("Menu fonts: regular=") + (regular ? utf8(regular) : "default") +
            ", bold=" + (bold ? utf8(bold) : "default") + ", cjk=" + (cjk ? utf8(cjk) : "none"));
        if (!chinese_font_available_)
            squirtlesviper_log::write("No Chinese menu font was found. ImGui will use English labels.");
    }

    void apply_style() {
        ImGui::StyleColorsDark();
        auto& style = ImGui::GetStyle();
        style.FontScaleDpi = g_scale;
        style.FontSizeBase = 16.0f;
        style.WindowPadding = ImVec2(0, 0);
        style.ItemSpacing = ImVec2(10, 10);
        style.ItemInnerSpacing = ImVec2(8, 6);
        style.FramePadding = ImVec2(12, 8);
        style.CellPadding = ImVec2(8, 6);
        style.IndentSpacing = 18;
        style.ScrollbarSize = 10;
        style.GrabMinSize = 14;
        style.WindowRounding = 0;
        style.ChildRounding = 12;
        style.FrameRounding = 8;
        style.PopupRounding = 10;
        style.ScrollbarRounding = 8;
        style.GrabRounding = 8;
        style.TabRounding = 8;
        style.WindowBorderSize = 0;
        style.ChildBorderSize = 1;
        style.FrameBorderSize = 0;
        style.PopupBorderSize = 1;
        style.SeparatorTextBorderSize = 1;
        style.SelectableTextAlign = ImVec2(0, 0.5f);

        using palette::vec;
        auto* c = style.Colors;
        c[ImGuiCol_Text] = vec(230, 237, 247);
        c[ImGuiCol_TextDisabled] = vec(110, 124, 150);
        c[ImGuiCol_WindowBg] = vec(9, 12, 20);
        c[ImGuiCol_ChildBg] = vec(0, 0, 0, 0);
        c[ImGuiCol_PopupBg] = vec(16, 21, 34, 250);
        c[ImGuiCol_Border] = vec(32, 43, 66);
        c[ImGuiCol_BorderShadow] = vec(0, 0, 0, 0);
        c[ImGuiCol_FrameBg] = vec(24, 32, 50);
        c[ImGuiCol_FrameBgHovered] = vec(31, 42, 65);
        c[ImGuiCol_FrameBgActive] = vec(36, 50, 78);
        c[ImGuiCol_TitleBg] = vec(12, 16, 26);
        c[ImGuiCol_TitleBgActive] = vec(12, 16, 26);
        c[ImGuiCol_ScrollbarBg] = vec(0, 0, 0, 0);
        c[ImGuiCol_ScrollbarGrab] = vec(44, 58, 88);
        c[ImGuiCol_ScrollbarGrabHovered] = vec(60, 78, 115);
        c[ImGuiCol_ScrollbarGrabActive] = vec(45, 212, 191);
        c[ImGuiCol_CheckMark] = vec(45, 212, 191);
        c[ImGuiCol_SliderGrab] = vec(45, 212, 191);
        c[ImGuiCol_SliderGrabActive] = vec(110, 231, 214);
        c[ImGuiCol_Button] = vec(30, 40, 62);
        c[ImGuiCol_ButtonHovered] = vec(40, 54, 84);
        c[ImGuiCol_ButtonActive] = vec(48, 66, 102);
        c[ImGuiCol_Header] = vec(45, 212, 191, 40);
        c[ImGuiCol_HeaderHovered] = vec(45, 212, 191, 60);
        c[ImGuiCol_HeaderActive] = vec(45, 212, 191, 90);
        c[ImGuiCol_Separator] = vec(32, 43, 66);
        c[ImGuiCol_SeparatorHovered] = vec(45, 212, 191);
        c[ImGuiCol_SeparatorActive] = vec(45, 212, 191);
        c[ImGuiCol_Tab] = vec(20, 27, 42);
        c[ImGuiCol_TabHovered] = vec(45, 212, 191, 70);
        c[ImGuiCol_TabSelected] = vec(28, 74, 82);
        c[ImGuiCol_TabSelectedOverline] = vec(45, 212, 191);
        c[ImGuiCol_TableHeaderBg] = vec(20, 27, 42);
        c[ImGuiCol_TableBorderStrong] = vec(32, 43, 66);
        c[ImGuiCol_TableBorderLight] = vec(26, 35, 54);
        c[ImGuiCol_TableRowBg] = vec(0, 0, 0, 0);
        c[ImGuiCol_TableRowBgAlt] = vec(255, 255, 255, 6);
        c[ImGuiCol_TextSelectedBg] = vec(45, 212, 191, 70);
        c[ImGuiCol_NavCursor] = vec(96, 165, 250);
        c[ImGuiCol_PlotHistogram] = vec(45, 212, 191);
        style.ScaleAllSizes(g_scale);
    }

    void refresh_language() {
        if (chinese_font_available_) language_ = i18n::resolve(i18n::load_preference());
    }

    HRESULT create_device(D3D_DRIVER_TYPE driver, const DXGI_SWAP_CHAIN_DESC& desc) {
        return D3D11CreateDeviceAndSwapChain(nullptr, driver, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc,
            swap_chain_.ReleaseAndGetAddressOf(), device_.ReleaseAndGetAddressOf(), nullptr,
            device_context_.ReleaseAndGetAddressOf());
    }

    void open(HWND game) {
        trainer_features::set_menu_window(window_);
        const bool was_visible = IsWindowVisible(window_) != FALSE;
        RECT bounds{};
        if (!GetWindowRect(game, &bounds)) return;
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (!GetMonitorInfoW(MonitorFromWindow(game, MONITOR_DEFAULTTONEAREST), &monitor)) return;
        const auto& work = monitor.rcWork;
        int x = (bounds.left + bounds.right - width_) / 2;
        int y = (bounds.top + bounds.bottom - height_) / 2;
        if (has_position_) {
            x = position_.x;
            y = position_.y;
        }
        x = std::clamp(x, static_cast<int>(work.left), std::max(static_cast<int>(work.left), static_cast<int>(work.right) - width_));
        y = std::clamp(y, static_cast<int>(work.top), std::max(static_cast<int>(work.top), static_cast<int>(work.bottom) - height_));
        SetWindowPos(window_, HWND_TOP, x, y, 0, 0, SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(window_);
        refresh_language();
        if (!was_visible) {
            lua_scripts::emit_event("menu.open");
            trace::event(trace::Channel::Window, "menu.open", {{"x", x}, {"y", y}, {"page", page_info(page_).key}});
        }
        draw();
    }

    void close(HWND game, const char* reason) {
        if (!IsWindowVisible(window_)) return;
        RECT rect{};
        if (GetWindowRect(window_, &rect)) {
            position_ = {rect.left, rect.top};
            has_position_ = true;
        }
        if (GetForegroundWindow() == window_ && IsWindow(game)) SetForegroundWindow(game);
        ShowWindow(window_, SW_HIDE);
        lua_scripts::emit_event("menu.close");
        trace::event(trace::Channel::Window, "menu.close", {{"reason", reason}});
    }

    // Snapshots, availability tracking, the one-time mod data dump and toasts.
    void background_work(HWND game) {
        const auto now = GetTickCount64();
        const bool ready = native_invoker::ready();
        if (ready && !runtime_was_ready_) {
            runtime_was_ready_ = true;
            start_moddata_dump("runtime_ready");
        }
        if (ready && now >= next_snapshot_) {
            next_snapshot_ = now + 5000;
            moddata::request_state_snapshot("periodic", ui_fields(game));
        }
        if (now >= next_availability_) {
            next_availability_ = now + 1000;
            track_availability();
        }
        const auto status = game_features::status();
        if (status != last_status_) {
            last_status_ = status;
            const char* english = i18n::utf8(i18n::Language::English, status);
            trace::event(trace::Channel::Status, "status.change", {{"status", english}, {"status_id", static_cast<int>(status)}});
            if (status_seen_) push_toast(i18n::utf8(language_, status), status_color(english));
            status_seen_ = true;
        }
    }

    std::vector<trace::Field> ui_fields(HWND game) {
        std::vector<trace::Field> fields;
        fields.emplace_back("menu_visible", IsWindowVisible(window_) != FALSE);
        fields.emplace_back("game_focused", GetForegroundWindow() == game);
        fields.emplace_back("page", page_info(page_).key);
        fields.emplace_back("invincible", game_features::invincibility_enabled());
        fields.emplace_back("infinite_ammo", game_features::infinite_ammo_enabled());
        fields.emplace_back("noclip", trainer_features::enabled(trainer_features::Toggle::Noclip));
        fields.emplace_back("status", i18n::utf8(i18n::Language::English, game_features::status()));
        if (const auto health = game_features::player_health()) {
            fields.emplace_back("ui_health", std::to_string(health->current) + "/" + std::to_string(health->maximum));
        }
        if (const auto world = world_features::state()) {
            char clock[16]{};
            std::snprintf(clock, sizeof(clock), "%02d:%02d", world->hour, world->minute);
            fields.emplace_back("clock", std::string(clock));
        }
        return fields;
    }

    void track_availability() {
        using T = trainer_features::Toggle;
        const std::pair<const char*, bool> items[]{
            {"health", game_features::health_available()},
            {"invincibility", game_features::invincibility_available()},
            {"wanted", game_features::wanted_level_available()},
            {"cash", game_features::cash_available()},
            {"cash_add", player_progress::cash_transactions_available()},
            {"attributes", player_progress::attributes_available()},
            {"teleport", game_features::waypoint_teleport_available()},
            {"vehicle", game_features::vehicle_controls_available()},
            {"vehicle_spawn", vehicle_spawn::available()},
            {"weapons", game_features::weapon_acquisition_available()},
            {"ammo", game_features::ammo_refill_available()},
            {"clock", world_features::clock_available()},
            {"weather", world_features::weather_available()},
            {"noclip", trainer_features::available(T::Noclip)},
            {"nitro", trainer_features::available(T::Nitro)},
        };
        std::string changes;
        for (const auto& [name, value] : items) {
            auto& previous = availability_[name];
            if (previous != (value ? 1 : 2)) {
                if (!changes.empty()) changes += ", ";
                changes += std::string(name) + (value ? "+" : "-");
                previous = value ? 1 : 2;
            }
        }
        if (!changes.empty()) trace::event(trace::Channel::Lifecycle, "availability.change", {{"changes", changes}});
    }

    void start_moddata_dump(const char* cause) {
        if (dump_running_.exchange(true)) return;
        if (dump_thread_.joinable()) dump_thread_.join();
        trace::event(trace::Channel::Lifecycle, "moddata.request", {{"cause", cause}});
        dump_thread_ = std::thread([this] {
            trace::set_thread_role("moddata");
            std::string summary;
            const auto directory = moddata::dump_all(&summary);
            {
                std::lock_guard lock(dump_mutex_);
                dump_summary_ = summary;
                dump_directory_ = utf8(directory);
            }
            squirtlesviper_log::write("Mod data written to " + utf8(directory));
            dump_running_.store(false);
        });
    }

    void push_toast(std::string text, ImU32 color) {
        if (text.empty()) return;
        toasts_.push_back({std::move(text), color, ImGui::GetCurrentContext() ? ImGui::GetTime() : 0.0});
        while (toasts_.size() > 4) toasts_.pop_front();
    }

    const char* t(Text key) const { return i18n::utf8(language_, key); }

    // -----------------------------------------------------------------------
    // Journaled widgets
    // -----------------------------------------------------------------------

    enum class Kind { Primary, Secondary, Danger, Ghost };

    bool button(const char* label, Kind kind = Kind::Secondary, float width = -FLT_MIN) {
        int pushed = 0;
        const auto push = [&](ImGuiCol idx, ImU32 color) { ImGui::PushStyleColor(idx, color); ++pushed; };
        switch (kind) {
            case Kind::Primary:
                push(ImGuiCol_Button, palette::rgb(20, 150, 136));
                push(ImGuiCol_ButtonHovered, palette::rgb(32, 178, 161));
                push(ImGuiCol_ButtonActive, palette::kAccent);
                push(ImGuiCol_Text, palette::rgb(240, 253, 250));
                break;
            case Kind::Danger:
                push(ImGuiCol_Button, palette::rgb(127, 29, 29, 200));
                push(ImGuiCol_ButtonHovered, palette::rgb(153, 27, 27));
                push(ImGuiCol_ButtonActive, palette::rgb(185, 28, 28));
                break;
            case Kind::Ghost:
                push(ImGuiCol_Button, palette::rgb(0, 0, 0, 0));
                push(ImGuiCol_ButtonHovered, palette::rgb(255, 255, 255, 14));
                push(ImGuiCol_ButtonActive, palette::rgb(255, 255, 255, 24));
                break;
            case Kind::Secondary: break;
        }
        const bool clicked = ImGui::Button(label, ImVec2(width, px(36)));
        ImGui::PopStyleColor(pushed);
        if (clicked) trace::event(trace::Channel::Ui, "button.click", {{"label", visible(label)}});
        return clicked;
    }

    // Animated switch. Returns true when the user flipped it; *value holds the new state.
    bool toggle(const char* label, bool* value, const char* hint = nullptr) {
        ImGui::PushID(label);
        const float height = px(24), width = px(44);
        const float row = (std::max)(px(36), ImGui::GetTextLineHeight() + px(12));
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float full = ImGui::GetContentRegionAvail().x;
        // BeginDisabled() scales style alpha; use that instead of internal item flags.
        const bool disabled = ImGui::GetStyle().Alpha < 0.99f;
        const bool clicked = ImGui::InvisibleButton("##toggle", ImVec2(full, row));
        const bool hovered = ImGui::IsItemHovered();
        if (clicked && !disabled) *value = !*value;

        auto* storage = ImGui::GetStateStorage();
        const ImGuiID anim_id = ImGui::GetID("##anim");
        float anim = storage->GetFloat(anim_id, *value ? 1.0f : 0.0f);
        const float target = *value ? 1.0f : 0.0f;
        const float step = ImGui::GetIO().DeltaTime * 10.0f;
        anim = anim < target ? (std::min)(target, anim + step) : (std::max)(target, anim - step);
        storage->SetFloat(anim_id, anim);

        auto* draw = ImGui::GetWindowDrawList();
        const float alpha = disabled ? 0.4f : 1.0f;
        if (hovered && !disabled)
            draw->AddRectFilled(start, ImVec2(start.x + full, start.y + row), palette::rgb(255, 255, 255, 8), px(8));
        const std::string shown = visible(label);
        const ImVec2 text_size = ImGui::CalcTextSize(shown.c_str());
        draw->AddText(ImVec2(start.x + px(6), start.y + (row - text_size.y) * 0.5f), with_alpha(palette::kText, alpha),
            shown.c_str());
        const ImVec2 track_min(start.x + full - width - px(6), start.y + (row - height) * 0.5f);
        const ImVec2 track_max(track_min.x + width, track_min.y + height);
        draw->AddRectFilled(track_min, track_max,
            with_alpha(mix(palette::rgb(44, 56, 82), palette::kAccent, anim), alpha), height * 0.5f);
        const float knob_r = height * 0.5f - px(3);
        const ImVec2 knob(track_min.x + height * 0.5f + (width - height) * anim, track_min.y + height * 0.5f);
        draw->AddCircleFilled(ImVec2(knob.x, knob.y + px(1)), knob_r, palette::rgb(0, 0, 0, 60));
        draw->AddCircleFilled(knob, knob_r, with_alpha(palette::rgb(248, 250, 252), alpha));
        if (hint && hovered) ImGui::SetTooltip("%s", hint);
        ImGui::PopID();
        if (clicked && !disabled) {
            trace::event(trace::Channel::Ui, "toggle.change", {{"label", visible(label)}, {"value", *value}});
            return true;
        }
        return false;
    }

    template<typename Commit>
    void journal_commit(const char* kind, const char* label, Commit&& value_text) {
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            trace::event(trace::Channel::Ui, kind, {{"label", visible(label)}, {"value", value_text()}});
        }
    }

    bool slider_int(const char* label, int* value, int minimum, int maximum, const char* format = "%d") {
        ImGui::SetNextItemWidth(-FLT_MIN);
        ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(label).c_str());
        const bool changed = ImGui::SliderInt((std::string("##") + label).c_str(), value, minimum, maximum, format);
        journal_commit("slider.commit", label, [&] { return std::to_string(*value); });
        return changed;
    }

    bool slider_float(const char* label, float* value, float minimum, float maximum, const char* format) {
        ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(label).c_str());
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool changed = ImGui::SliderFloat((std::string("##") + label).c_str(), value, minimum, maximum, format);
        journal_commit("slider.commit", label, [&] {
            char buffer[32]{};
            std::snprintf(buffer, sizeof(buffer), "%.3f", *value);
            return std::string(buffer);
        });
        return changed;
    }

    bool input_text(const char* label, char* buffer, std::size_t size) {
        ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(label).c_str());
        ImGui::SetNextItemWidth(-FLT_MIN);
        const bool changed = ImGui::InputText((std::string("##") + label).c_str(), buffer, size);
        journal_commit("input.commit", label, [&] { return std::string(buffer); });
        return changed;
    }

    void selected(const char* what, const std::string& value) {
        trace::event(trace::Channel::Ui, "select.change", {{"control", what}, {"value", value}});
    }

    // Records a feature call: name, arguments, whether it was accepted, the status it
    // produced, and queues a state snapshot so the journal shows the game state around it.
    bool act(const char* name, bool accepted, std::vector<trace::Field> args = {}) {
        args.emplace_back("accepted", accepted);
        args.emplace_back("status", i18n::utf8(i18n::Language::English, game_features::status()));
        args.emplace_back("runtime_ready", native_invoker::ready());
        args.emplace_back("queue_depth", static_cast<unsigned long long>(native_invoker::queue_depth()));
        trace::event(trace::Channel::Action, name, args);
        if (game_) moddata::request_state_snapshot(std::string("action:") + name, ui_fields(game_));
        return accepted;
    }

    // -----------------------------------------------------------------------
    // Layout pieces
    // -----------------------------------------------------------------------

    bool begin_card(const char* id, Text title) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette::kCard);
        ImGui::PushStyleColor(ImGuiCol_Border, palette::kCardBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(18), px(16)));
        const bool open = ImGui::BeginChild(id, ImVec2(0, 0),
            ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY | ImGuiChildFlags_AlwaysUseWindowPadding,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
        if (open) {
            auto* draw = ImGui::GetWindowDrawList();
            const ImVec2 p = ImGui::GetCursorScreenPos();
            draw->AddRectFilled(ImVec2(p.x, p.y + px(3)), ImVec2(p.x + px(3), p.y + px(15)), palette::kAccent, px(2));
            ImGui::SetCursorScreenPos(ImVec2(p.x + px(10), p.y));
            ImGui::PushFont(font_bold_, 13.0f);
            ImGui::TextColored(to_vec(palette::kMuted), "%s", t(title));
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(0, px(2)));
        }
        return open;
    }

    void end_card() {
        ImGui::EndChild();
        ImGui::Dummy(ImVec2(0, px(4)));
    }

    bool begin_columns(const char* id) {
        if (!ImGui::BeginTable(id, 2, ImGuiTableFlags_SizingStretchSame | ImGuiTableFlags_NoPadOuterX)) return false;
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        return true;
    }
    void next_column() { ImGui::TableSetColumnIndex(1); }
    void end_columns() { ImGui::EndTable(); }

    void help(Text key) {
        ImGui::PushStyleColor(ImGuiCol_Text, palette::kFaint);
        ImGui::TextWrapped("%s", t(key));
        ImGui::PopStyleColor();
    }

    void meter(const char* label, float current, float maximum, ImU32 color, const char* value_text) {
        const float fraction = maximum > 0 ? std::clamp(current / maximum, 0.0f, 1.0f) : 0.0f;
        const ImVec2 line = ImGui::GetCursorScreenPos();
        const float line_w = ImGui::GetContentRegionAvail().x;
        ImGui::TextColored(to_vec(palette::kMuted), "%s", label);
        ImGui::GetWindowDrawList()->AddText(ImVec2(line.x + line_w - ImGui::CalcTextSize(value_text).x, line.y),
            palette::kText, value_text);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = px(8);
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), palette::rgb(30, 40, 62), h * 0.5f);
        if (fraction > 0) {
            draw->AddRectFilled(p, ImVec2(p.x + (std::max)(h, w * fraction), p.y + h), color, h * 0.5f);
        }
        ImGui::Dummy(ImVec2(w, h + px(4)));
    }

    void pill(ImDrawList* draw, ImVec2 at, const char* text, ImU32 color, bool dot = true) {
        ImGui::PushFont(font_bold_, 12.0f);
        const ImVec2 size = ImGui::CalcTextSize(text);
        const float pad_x = px(10), height = px(24);
        const float dot_space = dot ? px(14) : 0.0f;
        const ImVec2 max(at.x + size.x + pad_x * 2 + dot_space, at.y + height);
        draw->AddRectFilled(at, max, with_alpha(color, 0.14f), height * 0.5f);
        draw->AddRect(at, max, with_alpha(color, 0.35f), height * 0.5f);
        if (dot) draw->AddCircleFilled(ImVec2(at.x + pad_x + px(3), at.y + height * 0.5f), px(3.5f), color);
        draw->AddText(ImVec2(at.x + pad_x + dot_space, at.y + (height - size.y) * 0.5f), color, text);
        ImGui::PopFont();
    }

    float pill_width(const char* text, bool dot = true) {
        ImGui::PushFont(font_bold_, 12.0f);
        const float w = ImGui::CalcTextSize(text).x + px(20) + (dot ? px(14) : 0.0f);
        ImGui::PopFont();
        return w;
    }

    // -----------------------------------------------------------------------
    // Frame
    // -----------------------------------------------------------------------

    HRESULT draw() {
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(display);
        constexpr auto flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        ImGui::Begin("squirtlesviper", nullptr, flags);
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            const auto mouse = ImGui::GetIO().MousePos;
            trace::event(trace::Channel::Input, "mouse.click", {{"x", static_cast<int>(mouse.x)}, {"y", static_cast<int>(mouse.y)},
                {"page", page_info(page_).key}});
        }

        const float header = px(56), sidebar = px(212), footer = px(32);
        draw_header(display, header);
        ImGui::SetCursorPos(ImVec2(0, header));
        draw_sidebar(ImVec2(sidebar, display.y - header - footer));
        ImGui::SetCursorPos(ImVec2(sidebar, header));
        draw_content(ImVec2(display.x - sidebar, display.y - header - footer));
        draw_footer(display, footer);
        draw_toasts(display, footer);
        ImGui::End();
        ImGui::Render();

        const auto bg = to_vec(palette::kBackground);
        const float background[] = {bg.x, bg.y, bg.z, 1.0f};
        device_context_->OMSetRenderTargets(1, target_.GetAddressOf(), nullptr);
        device_context_->ClearRenderTargetView(target_.Get(), background);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
        return swap_chain_->Present(0, 0);
    }

    void draw_header(ImVec2 display, float height) {
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(ImVec2(0, 0), ImVec2(display.x, height), palette::kHeader);
        // Gradient hairline under the header.
        draw->AddRectFilledMultiColor(ImVec2(0, height - px(2)), ImVec2(display.x, height), palette::kAccent,
            palette::kAccent2, with_alpha(palette::kAccent2, 0.0f), with_alpha(palette::kAccent, 0.0f));
        draw->AddRectFilledMultiColor(ImVec2(0, height - px(1)), ImVec2(display.x * 0.6f, height),
            palette::kAccent, with_alpha(palette::kAccent2, 0.2f), with_alpha(palette::kAccent2, 0.2f), palette::kAccent);

        // Logo: a shell-like badge with the S monogram.
        const ImVec2 logo(px(20), (height - px(32)) * 0.5f);
        draw->AddRectFilledMultiColor(logo, ImVec2(logo.x + px(32), logo.y + px(32)), palette::kAccent, palette::kAccent2,
            palette::kAccent2, palette::kAccent);
        draw->AddRect(logo, ImVec2(logo.x + px(32), logo.y + px(32)), palette::kHeader, px(10), 0, px(5));
        ImGui::PushFont(font_bold_, 19.0f);
        const ImVec2 s = ImGui::CalcTextSize("S");
        draw->AddText(ImVec2(logo.x + (px(32) - s.x) * 0.5f, logo.y + (px(32) - s.y) * 0.5f), palette::rgb(8, 20, 30), "S");
        ImGui::PopFont();

        ImGui::PushFont(font_bold_, 17.0f);
        const ImVec2 title_size = ImGui::CalcTextSize(t(Text::AppTitle));
        draw->AddText(ImVec2(px(64), height * 0.5f - title_size.y * 0.5f - px(1)), palette::kText, t(Text::AppTitle));
        ImGui::PopFont();
        ImGui::PushFont(nullptr, 12.0f);
        draw->AddText(ImVec2(px(64) + title_size.x + px(10), height * 0.5f - px(7)), palette::kFaint, "Scarlett 1.0.2.1");
        ImGui::PopFont();

        // Right side: runtime pill, Insert hint, close button.
        float right = display.x - px(16);
        ImGui::SetCursorPos(ImVec2(right - px(36), (height - px(36)) * 0.5f));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(10));
        ImGui::PushStyleColor(ImGuiCol_Button, palette::rgb(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, palette::rgb(248, 113, 113, 50));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, palette::rgb(248, 113, 113, 90));
        if (ImGui::Button("##hide", ImVec2(px(36), px(36)))) {
            trace::event(trace::Channel::Ui, "button.click", {{"label", "header.hide"}});
            close(game_, "close_button");
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", t(Text::HideMenuTooltip));
        const ImVec2 x_min = ImGui::GetItemRectMin(), x_max = ImGui::GetItemRectMax();
        const ImVec2 c((x_min.x + x_max.x) * 0.5f, (x_min.y + x_max.y) * 0.5f);
        const float r = px(5);
        draw->AddLine(ImVec2(c.x - r, c.y - r), ImVec2(c.x + r, c.y + r), palette::kMuted, px(1.6f));
        draw->AddLine(ImVec2(c.x - r, c.y + r), ImVec2(c.x + r, c.y - r), palette::kMuted, px(1.6f));
        ImGui::PopStyleColor(3);
        ImGui::PopStyleVar();
        right -= px(48);

        const char* hint = "INSERT";
        const float hint_w = pill_width(hint, false);
        pill(draw, ImVec2(right - hint_w, (height - px(24)) * 0.5f), hint, palette::kMuted, false);
        right -= hint_w + px(8);

        const bool ready = native_invoker::ready();
        const bool found = native_invoker::cached_image_base() != 0;
        char runtime[96]{};
        if (ready) std::snprintf(runtime, sizeof(runtime), "%s  ·  %zu", t(Text::RuntimeReady), native_invoker::handler_count());
        else std::snprintf(runtime, sizeof(runtime), "%s", t(found ? Text::RuntimeBooting : Text::RuntimeOffline));
        const float runtime_w = pill_width(runtime);
        pill(draw, ImVec2(right - runtime_w, (height - px(24)) * 0.5f), runtime,
            ready ? palette::kGood : found ? palette::kWarn : palette::kBad);
        if (ImGui::IsMouseHoveringRect(ImVec2(right - runtime_w, 0), ImVec2(right, height))) {
            ImGui::SetTooltip("%s", utf8(native_invoker::status()).c_str());
        }
    }

    void draw_sidebar(ImVec2 size) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette::kSidebar);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(12), px(14)));
        ImGui::BeginChild("##sidebar", size, ImGuiChildFlags_AlwaysUseWindowPadding);
        auto* draw = ImGui::GetWindowDrawList();
        const ImVec2 win = ImGui::GetWindowPos();
        draw->AddLine(ImVec2(win.x + size.x - 1, win.y), ImVec2(win.x + size.x - 1, win.y + size.y), palette::kHairline);

        const auto section = [&](Text label) {
            ImGui::Dummy(ImVec2(0, px(4)));
            ImGui::PushFont(font_bold_, 11.0f);
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + px(10));
            ImGui::TextColored(to_vec(palette::kFaint), "%s", t(label));
            ImGui::PopFont();
        };
        section(Text::NavPlay);
        for (const auto page : {Page::Player, Page::Attributes, Page::Vehicle, Page::Weapons}) nav_item(page);
        section(Text::NavWorld);
        for (const auto page : {Page::Map, Page::World}) nav_item(page);
        section(Text::NavSystem);
        for (const auto page : {Page::Scripts, Page::Natives, Page::Developer, Page::Session, Page::Logs}) nav_item(page);

        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
    }

    void nav_item(Page page) {
        const auto& info = page_info(page);
        const bool active = page_ == page;
        ImGui::PushID(info.key);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const float w = ImGui::GetContentRegionAvail().x, h = px(38);
        const bool clicked = ImGui::InvisibleButton("##nav", ImVec2(w, h));
        const bool hovered = ImGui::IsItemHovered();
        auto* draw = ImGui::GetWindowDrawList();
        if (active) {
            draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), palette::kAccentSoft, px(10));
            draw->AddRectFilled(ImVec2(p.x, p.y + px(9)), ImVec2(p.x + px(3), p.y + h - px(9)), palette::kAccent, px(2));
        } else if (hovered) {
            draw->AddRectFilled(p, ImVec2(p.x + w, p.y + h), palette::rgb(255, 255, 255, 10), px(10));
        }
        // Monogram tile.
        const ImVec2 tile(p.x + px(12), p.y + (h - px(24)) * 0.5f);
        draw->AddRectFilled(tile, ImVec2(tile.x + px(24), tile.y + px(24)),
            active ? palette::kAccent : palette::rgb(30, 40, 62), px(7));
        char glyph[2]{info.glyph, 0};
        ImGui::PushFont(font_bold_, 12.0f);
        const ImVec2 gs = ImGui::CalcTextSize(glyph);
        draw->AddText(ImVec2(tile.x + (px(24) - gs.x) * 0.5f, tile.y + (px(24) - gs.y) * 0.5f),
            active ? palette::rgb(8, 20, 30) : palette::kMuted, glyph);
        ImGui::PopFont();
        const std::string label = visible(t(info.title));
        ImGui::PushFont(active ? font_bold_ : nullptr, 0.0f);
        const ImVec2 ls = ImGui::CalcTextSize(label.c_str());
        draw->AddText(ImVec2(p.x + px(46), p.y + (h - ls.y) * 0.5f), active ? palette::kText : palette::kMuted, label.c_str());
        ImGui::PopFont();
        ImGui::PopID();
        if (clicked && !active) {
            trace::event(trace::Channel::Ui, "nav.change", {{"from", page_info(page_).key}, {"to", info.key}});
            page_ = page;
            settings_.set("last_page", std::string(info.key));
        }
    }

    void draw_content(ImVec2 size) {
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(26), px(22)));
        ImGui::BeginChild("##content", size, ImGuiChildFlags_AlwaysUseWindowPadding);
        const auto& info = page_info(page_);
        trace::set_ui_context(info.key);
        ImGui::PushFont(font_bold_, 24.0f);
        ImGui::TextUnformatted(visible(t(info.title)).c_str());
        ImGui::PopFont();
        ImGui::PushStyleColor(ImGuiCol_Text, palette::kMuted);
        ImGui::TextWrapped("%s", t(info.description));
        ImGui::PopStyleColor();
        ImGui::Dummy(ImVec2(0, px(6)));

        ImGui::PushID(info.key);
        switch (page_) {
            case Page::Player: page_player(); break;
            case Page::Attributes: page_attributes(); break;
            case Page::Vehicle: page_vehicle(); break;
            case Page::Weapons: page_weapons(); break;
            case Page::Map: page_map(); break;
            case Page::World: page_world(); break;
            case Page::Scripts: page_scripts(); break;
            case Page::Natives: page_natives(); break;
            case Page::Developer: page_developer(); break;
            case Page::Session: page_session(); break;
            case Page::Logs: page_logs(); break;
            case Page::Count: break;
        }
        ImGui::PopID();
        ImGui::Dummy(ImVec2(0, px(8)));
        ImGui::EndChild();
        ImGui::PopStyleVar();
    }

    void draw_footer(ImVec2 display, float height) {
        auto* draw = ImGui::GetWindowDrawList();
        const float top = display.y - height;
        draw->AddRectFilled(ImVec2(0, top), ImVec2(display.x, display.y), palette::kHeader);
        draw->AddLine(ImVec2(0, top), ImVec2(display.x, top), palette::kHairline);
        const auto status = game_features::status();
        const char* english = i18n::utf8(i18n::Language::English, status);
        const ImU32 color = status_color(english);
        ImGui::PushFont(nullptr, 13.0f);
        const float line = ImGui::GetTextLineHeight();
        draw->AddCircleFilled(ImVec2(px(18), top + height * 0.5f), px(4), color);
        draw->AddText(ImVec2(px(30), top + (height - line) * 0.5f), palette::kMuted, t(status));
        char right[160]{};
        std::snprintf(right, sizeof(right), "PID %lu   ·   %llu events   ·   %zu natives",
            static_cast<unsigned long>(GetCurrentProcessId()), static_cast<unsigned long long>(trace::event_count()),
            native_invoker::handler_count());
        const ImVec2 rs = ImGui::CalcTextSize(right);
        draw->AddText(ImVec2(display.x - rs.x - px(16), top + (height - line) * 0.5f), palette::kFaint, right);
        ImGui::PopFont();
    }

    void draw_toasts(ImVec2 display, float footer) {
        const double now = ImGui::GetTime();
        while (!toasts_.empty() && now - toasts_.front().born > 4.0) toasts_.pop_front();
        auto* draw = ImGui::GetForegroundDrawList();
        float y = display.y - footer - px(14);
        for (auto it = toasts_.rbegin(); it != toasts_.rend(); ++it) {
            const double age = now - it->born;
            const float appear = static_cast<float>((std::min)(1.0, age / 0.18));
            const float fade = static_cast<float>(age > 3.4 ? (std::max)(0.0, 1.0 - (age - 3.4) / 0.6) : 1.0);
            const float alpha = appear * fade;
            const float max_w = px(360);
            const ImVec2 text_size = ImGui::CalcTextSize(it->text.c_str(), nullptr, false, max_w - px(40));
            const float w = (std::min)(max_w, text_size.x + px(44)), h = text_size.y + px(24);
            const float slide = (1.0f - appear) * px(24);
            const ImVec2 min(display.x - w - px(18) + slide, y - h);
            const ImVec2 max(min.x + w, y);
            draw->AddRectFilled(ImVec2(min.x, min.y + px(4)), ImVec2(max.x, max.y + px(4)), palette::rgb(0, 0, 0, static_cast<int>(90 * alpha)), px(12));
            draw->AddRectFilled(min, max, with_alpha(palette::rgb(20, 27, 43), alpha), px(12));
            draw->AddRect(min, max, with_alpha(it->color, 0.45f * alpha), px(12));
            draw->AddCircleFilled(ImVec2(min.x + px(18), min.y + h * 0.5f), px(4), with_alpha(it->color, alpha));
            draw->AddText(nullptr, 0.0f, ImVec2(min.x + px(32), min.y + px(12)), with_alpha(palette::kText, alpha),
                it->text.c_str(), nullptr, max_w - px(40));
            y = min.y - px(8);
        }
    }

    // -----------------------------------------------------------------------
    // Player
    // -----------------------------------------------------------------------

    void page_player() {
        const auto now = GetTickCount64();
        if (now >= next_health_refresh_) {
            game_features::refresh_player_health();
            next_health_refresh_ = now + 500;
        }
        if (!begin_columns("##player")) return;

        if (begin_card("##vitals", Text::CardVitals)) {
            if (const auto health = game_features::player_health()) {
                char value[64]{};
                std::snprintf(value, sizeof(value), "%d / %d", health->current, health->maximum);
                meter(visible(t(Text::AttributeHealth)).c_str(), static_cast<float>(health->current),
                    static_cast<float>(health->maximum), palette::kGood, value);
                if (health->stamina && health->maximum_stamina) {
                    std::snprintf(value, sizeof(value), "%.0f / %.0f", *health->stamina, *health->maximum_stamina);
                    meter(visible(t(Text::AttributeStamina)).c_str(), *health->stamina, *health->maximum_stamina,
                        palette::kAccent2, value);
                }
            } else {
                help(Text::LocalPlayerNotReady);
            }
            ImGui::BeginDisabled(!game_features::health_available());
            if (button(t(Text::RestoreHealth), Kind::Primary)) act("player.restore_health", game_features::restore_health());
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!trainer_features::armour_available());
            if (button(t(Text::RefillArmour))) act("player.refill_armour", trainer_features::refill_armour());
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!game_features::stamina_available());
            if (button(t(Text::RestoreStamina))) act("player.restore_stamina", game_features::restore_stamina());
            ImGui::EndDisabled();
        }
        end_card();

        if (begin_card("##godmode", Text::CardGodMode)) {
            bool invincible = game_features::invincibility_enabled();
            ImGui::BeginDisabled(!game_features::invincibility_available());
            if (toggle(t(Text::Invincibility), &invincible)) {
                act("player.toggle_invincibility", game_features::toggle_invincibility(), {{"requested", invincible}});
            }
            ImGui::EndDisabled();
            help(Text::InvincibilityHelp);
        }
        end_card();

        if (begin_card("##protection", Text::CardProtection)) {
            using T = trainer_features::Toggle;
            const std::pair<T, Text> toggles[]{
                {T::NoRagdoll, Text::NoRagdoll}, {T::Invisible, Text::Invisible},
                {T::LongBreath, Text::LongBreath}, {T::Noclip, Text::Noclip},
            };
            for (const auto& [feature, label] : toggles) {
                bool enabled = trainer_features::enabled(feature);
                ImGui::BeginDisabled(!trainer_features::available(feature));
                if (toggle(t(label), &enabled)) {
                    act("player.set_toggle", trainer_features::set_enabled(feature, enabled),
                        {{"toggle", visible(i18n::utf8(i18n::Language::English, label))}, {"value", enabled}});
                }
                ImGui::EndDisabled();
            }
            if (trainer_features::enabled(T::Noclip)) {
                if (slider_float(t(Text::NoclipSpeed), &noclip_speed_, 1.0f, 100.0f, "%.1f"))
                    trainer_features::set_noclip_speed(noclip_speed_);
                help(Text::NoclipHelp);
            }
        }
        end_card();

        next_column();

        if (begin_card("##wanted", Text::CardWanted)) {
            ImGui::BeginDisabled(!game_features::wanted_level_available());
            if (button(t(Text::ClearWantedLevel), Kind::Primary)) act("player.clear_wanted", game_features::clear_wanted_level());
            slider_int(t(Text::WantedLevel), &wanted_level_, 0, 6);
            if (button(t(Text::SetWantedLevel))) act("player.set_wanted", game_features::set_wanted_level(wanted_level_), {{"level", wanted_level_}});
            slider_int(t(Text::MaxWantedLevel), &max_wanted_level_, 0, 6);
            if (button(t(Text::ApplyWantedLevel)))
                act("player.set_max_wanted", game_features::set_max_wanted_level(max_wanted_level_), {{"level", max_wanted_level_}});
            ImGui::EndDisabled();
        }
        end_card();

        if (begin_card("##money", Text::CardMoney)) {
            ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(t(Text::CashAmount)).c_str());
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputScalar("##cash", ImGuiDataType_S64, &cash_amount_, nullptr, nullptr, "%lld");
            journal_commit("input.commit", "cash_amount", [&] { return std::to_string(cash_amount_); });
            ImGui::BeginDisabled(!game_features::cash_available());
            if (button(t(Text::SetCash), Kind::Primary)) act("player.set_cash", game_features::set_cash(cash_amount_), {{"amount", static_cast<long long>(cash_amount_)}});
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!player_progress::cash_transactions_available() || player_progress::cash_busy() ||
                cash_amount_ <= 0 || cash_amount_ > 10000000);
            if (button(t(Text::AddCash))) act("player.add_cash", player_progress::add_cash(cash_amount_), {{"amount", static_cast<long long>(cash_amount_)}});
            ImGui::EndDisabled();
        }
        end_card();

        if (begin_card("##travel", Text::CardTravel)) {
            ImGui::BeginDisabled(!game_features::waypoint_teleport_available());
            if (button(t(Text::TeleportToWaypoint), Kind::Primary)) act("player.teleport_waypoint", game_features::teleport_to_waypoint());
            ImGui::EndDisabled();
            if (trainer_features::teleport_busy() && button(t(Text::CancelTeleport), Kind::Danger))
                act("player.cancel_teleport", trainer_features::cancel_teleport());
        }
        end_card();

        if (begin_card("##stamina", Text::CardStamina)) {
            slider_float(t(Text::StaminaDepletion), &stamina_depletion_, 0.0f, 5.0f, "%.2fx");
            slider_float(t(Text::StaminaRecharge), &stamina_recharge_, 0.0f, 5.0f, "%.2fx");
            ImGui::BeginDisabled(!game_features::stamina_modifiers_available());
            if (button(t(Text::ApplyStaminaModifiers), Kind::Primary))
                act("player.set_stamina_modifiers", game_features::set_stamina_modifiers(stamina_depletion_, stamina_recharge_),
                    {{"depletion", stamina_depletion_}, {"recharge", stamina_recharge_}});
            if (button(t(Text::RestoreStaminaModifiers), Kind::Ghost))
                act("player.reset_stamina_modifiers", game_features::reset_stamina_modifiers());
            ImGui::EndDisabled();
        }
        end_card();

        end_columns();
    }

    // -----------------------------------------------------------------------
    // Attributes
    // -----------------------------------------------------------------------

    void segmented(const char* id, int* value, std::initializer_list<const char*> labels) {
        ImGui::PushID(id);
        const float avail = ImGui::GetContentRegionAvail().x;
        const float w = avail / static_cast<float>(labels.size());
        const ImVec2 p = ImGui::GetCursorScreenPos();
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(p, ImVec2(p.x + avail, p.y + px(36)), palette::rgb(24, 32, 50), px(10));
        int index = 0;
        for (const char* label : labels) {
            ImGui::SetCursorScreenPos(ImVec2(p.x + w * index, p.y));
            ImGui::PushID(index);
            if (ImGui::InvisibleButton("##seg", ImVec2(w, px(36))) && *value != index) {
                trace::event(trace::Channel::Ui, "segment.change", {{"control", id}, {"value", label}});
                *value = index;
            }
            const bool active = *value == index;
            const ImVec2 a(p.x + w * index + px(3), p.y + px(3)), b(p.x + w * (index + 1) - px(3), p.y + px(33));
            if (active) draw->AddRectFilled(a, b, palette::rgb(45, 212, 191, 50), px(8));
            const ImVec2 ts = ImGui::CalcTextSize(label);
            draw->AddText(ImVec2((a.x + b.x - ts.x) * 0.5f, (a.y + b.y - ts.y) * 0.5f),
                active ? palette::kText : palette::kMuted, label);
            ImGui::PopID();
            ++index;
        }
        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + px(36)));
        ImGui::Dummy(ImVec2(avail, px(4)));
        ImGui::PopID();
    }

    void page_attributes() {
        if (!begin_columns("##attributes")) return;
        if (begin_card("##character", Text::CardCharacter)) {
            segmented("character", &progress_character_, {t(Text::CharacterLucia), t(Text::CharacterJason)});
            const Text labels[]{Text::AttributeHealth, Text::AttributeStamina, Text::AttributeMelee, Text::AttributeFocus};
            for (int i = 0; i < 4; ++i) slider_int(t(labels[i]), &attribute_ranks_[progress_character_][i], 0, 100);
            ImGui::BeginDisabled(!player_progress::attributes_available());
            if (button(t(Text::ApplyAttributes), Kind::Primary)) {
                const auto* r = attribute_ranks_[progress_character_];
                act("progress.set_attributes", player_progress::set_attributes(progress_character_, r),
                    {{"character", progress_character_ ? "jason" : "lucia"},
                     {"ranks", std::to_string(r[0]) + "," + std::to_string(r[1]) + "," + std::to_string(r[2]) + "," + std::to_string(r[3])}});
            }
            ImGui::EndDisabled();
            help(Text::ProgressHelp);
        }
        end_card();
        next_column();
        if (begin_card("##record", Text::CardRecord)) {
            slider_int(t(Text::CriminalRecord), &criminal_record_[progress_character_], 0, 3);
            ImGui::BeginDisabled(!player_progress::criminal_record_available());
            if (button(t(Text::ApplyCriminalRecord), Kind::Primary))
                act("progress.set_criminal_record", player_progress::set_criminal_record(progress_character_, criminal_record_[progress_character_]),
                    {{"character", progress_character_ ? "jason" : "lucia"}, {"level", criminal_record_[progress_character_]}});
            ImGui::EndDisabled();
        }
        end_card();
        if (begin_card("##relationship", Text::CardRelationship)) {
            slider_int(t(Text::RelationshipPoints), &relationship_points_, 0, 100);
            ImGui::BeginDisabled(!player_progress::relationship_available());
            if (button(t(Text::ApplyRelationship), Kind::Primary))
                act("progress.set_relationship", player_progress::set_relationship(relationship_points_), {{"points", relationship_points_}});
            ImGui::EndDisabled();
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // Vehicle
    // -----------------------------------------------------------------------

    void page_vehicle() {
        if (!begin_columns("##vehicle")) return;
        if (begin_card("##spawner", Text::CardSpawner)) {
            ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(t(Text::SpawnCategory)).c_str());
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##spawncategory", spawn_category_ < 0 ? t(Text::SpawnAllCategories) :
                    t(vehicle_spawn::category_name(static_cast<std::size_t>(spawn_category_))))) {
                if (ImGui::Selectable(t(Text::SpawnAllCategories), spawn_category_ < 0) && spawn_category_ != -1) {
                    spawn_category_ = -1;
                    selected("vehicle.category", "all");
                }
                for (std::size_t i = 0; i < vehicle_spawn::category_count(); ++i) {
                    if (ImGui::Selectable(t(vehicle_spawn::category_name(i)), spawn_category_ == static_cast<int>(i)) &&
                        spawn_category_ != static_cast<int>(i)) {
                        spawn_category_ = static_cast<int>(i);
                        selected("vehicle.category", i18n::utf8(i18n::Language::English, vehicle_spawn::category_name(i)));
                    }
                }
                ImGui::EndCombo();
            }
            input_text(t(Text::SpawnSearch), spawn_search_, sizeof(spawn_search_));
            const auto matches = [this](std::size_t index) {
                return (spawn_category_ < 0 || vehicle_spawn::preset_category(index) == static_cast<std::size_t>(spawn_category_)) &&
                    vehicle_spawn::preset_matches(index, spawn_search_);
            };
            unsigned matching{};
            for (std::size_t i = 1; i < vehicle_spawn::preset_count(); ++i) if (matches(i)) ++matching;
            ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(t(Text::SpawnModel)).c_str());
            ImGui::SameLine();
            ImGui::TextDisabled(t(Text::SpawnModelCount), matching, static_cast<unsigned>(vehicle_spawn::preset_count() - 1));
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##spawnmodel", vehicle_spawn::preset_name(spawn_preset_, language_), ImGuiComboFlags_HeightLarge)) {
                if (ImGui::Selectable(t(Text::SpawnCurrentModel), spawn_preset_ == 0) && spawn_preset_ != 0) {
                    spawn_preset_ = 0;
                    selected("vehicle.model", "copy_current");
                }
                ImGui::Separator();
                for (std::size_t i = 1; i < vehicle_spawn::preset_count(); ++i) {
                    if (!matches(i)) continue;
                    ImGui::PushID(static_cast<int>(i));
                    if (ImGui::Selectable(vehicle_spawn::preset_name(i, language_), spawn_preset_ == i) && spawn_preset_ != i) {
                        spawn_preset_ = i;
                        selected("vehicle.model", vehicle_spawn::preset_internal_name(i));
                    }
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", vehicle_spawn::preset_internal_name(i));
                    if (spawn_preset_ == i) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
                if (!matching) ImGui::TextDisabled("%s", t(Text::SpawnNoMatches));
                ImGui::EndCombo();
            }
            ImGui::PushStyleColor(ImGuiCol_Text, palette::kAccent);
            ImGui::TextWrapped(t(Text::SpawnSelected), vehicle_spawn::preset_name(spawn_preset_, language_));
            ImGui::PopStyleColor();
            ImGui::BeginDisabled(!vehicle_spawn::available() || vehicle_spawn::busy());
            slider_float(t(Text::SpawnDistance), &spawn_distance_, 5.0f, 30.0f, "%.0f m");
            if (button(t(Text::SpawnVehicle), Kind::Primary))
                act("vehicle.spawn", vehicle_spawn::spawn(spawn_preset_, spawn_distance_),
                    {{"preset", static_cast<unsigned long long>(spawn_preset_)},
                     {"model", spawn_preset_ ? vehicle_spawn::preset_internal_name(spawn_preset_) : "copy_current"},
                     {"distance", spawn_distance_}});
            ImGui::EndDisabled();
            if (vehicle_spawn::busy() && button(t(Text::StopVehicleSpawn), Kind::Danger)) act("vehicle.spawn_cancel", vehicle_spawn::cancel());
            help(Text::SpawnHelp);
            help(Text::SpawnSpecialHelp);
        }
        end_card();
        next_column();
        if (begin_card("##vehicleactions", Text::CardVehicleActions)) {
            ImGui::BeginDisabled(!game_features::vehicle_repair_available());
            if (button(t(Text::RepairVehicle), Kind::Primary)) act("vehicle.repair", game_features::repair_current_vehicle());
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!game_features::vehicle_controls_available());
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (button(t(Text::EngineOn), Kind::Secondary, half)) act("vehicle.engine", game_features::set_vehicle_engine(true), {{"on", true}});
            ImGui::SameLine();
            if (button(t(Text::EngineOff), Kind::Secondary, half)) act("vehicle.engine", game_features::set_vehicle_engine(false), {{"on", false}});
            if (button(t(Text::CleanVehicle), Kind::Secondary, half)) act("vehicle.clean", game_features::clean_current_vehicle());
            ImGui::SameLine();
            if (button(t(Text::UprightVehicle), Kind::Secondary, half)) act("vehicle.upright", game_features::upright_current_vehicle());
            ImGui::EndDisabled();
            ImGui::BeginDisabled(!trainer_features::fuel_available());
            if (button(t(Text::RefillFuel))) act("vehicle.refill_fuel", trainer_features::refill_fuel());
            ImGui::EndDisabled();
        }
        end_card();
        if (begin_card("##vehiclemods", Text::CardVehicleMods)) {
            using T = trainer_features::Toggle;
            const std::pair<T, Text> toggles[]{
                {T::BulletproofTyres, Text::BulletproofTyres}, {T::VehicleInvincible, Text::VehicleInvincibility}, {T::Nitro, Text::Nitro},
            };
            for (const auto& [feature, label] : toggles) {
                bool enabled = trainer_features::enabled(feature);
                ImGui::BeginDisabled(!trainer_features::available(feature));
                if (toggle(t(label), &enabled))
                    act("vehicle.set_toggle", trainer_features::set_enabled(feature, enabled),
                        {{"toggle", visible(i18n::utf8(i18n::Language::English, label))}, {"value", enabled}});
                ImGui::EndDisabled();
            }
            help(Text::NitroHelp);
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // Weapons
    // -----------------------------------------------------------------------

    void page_weapons() {
        if (!begin_columns("##weapons")) return;
        if (begin_card("##getweapons", Text::CardGetWeapons)) {
            const auto column = language_ == i18n::Language::English ? 0 : 1;
            ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(t(Text::WeaponCategory)).c_str());
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##weaponcategory", weapon_category_ < 0 ? t(Text::SpawnAllCategories) : weapon_categories[weapon_category_][column])) {
                if (ImGui::Selectable(t(Text::SpawnAllCategories), weapon_category_ < 0) && weapon_category_ != -1) {
                    weapon_category_ = -1;
                    selected("weapon.category", "all");
                }
                for (int i = 0; i < static_cast<int>(std::size(weapon_categories)); ++i) {
                    if (ImGui::Selectable(weapon_categories[i][column], weapon_category_ == i) && weapon_category_ != i) {
                        weapon_category_ = i;
                        selected("weapon.category", weapon_categories[i][0]);
                    }
                }
                ImGui::EndCombo();
            }
            ImGui::TextColored(to_vec(palette::kMuted), "%s", visible(t(Text::WeaponSearch)).c_str());
            if (weapon_filter_.Draw("##weaponsearch", -FLT_MIN))
                trace::event(trace::Channel::Ui, "input.change", {{"label", "weapon_search"}, {"value", std::string(weapon_filter_.InputBuf)}});
            const auto matches = [this](const WeaponPreset& weapon) {
                return (weapon_category_ < 0 || weapon.category == weapon_category_) && weapon_filter_.PassFilter(weapon.name);
            };
            if (selected_weapon_ && !matches(*selected_weapon_)) selected_weapon_ = nullptr;
            // Inline list instead of a combo: faster to browse.
            ImGui::PushStyleColor(ImGuiCol_FrameBg, palette::rgb(13, 18, 30));
            if (ImGui::BeginListBox("##weaponlist", ImVec2(-FLT_MIN, px(240)))) {
                bool found = false;
                for (const auto& weapon : weapon_presets) {
                    if (!matches(weapon)) continue;
                    found = true;
                    ImGui::PushID(&weapon);
                    if (ImGui::Selectable(weapon.name, selected_weapon_ == &weapon) && selected_weapon_ != &weapon) {
                        selected_weapon_ = &weapon;
                        selected("weapon", std::string(weapon.name) + " " + trace::hex(weapon.key, 8));
                    }
                    ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - px(90));
                    ImGui::TextDisabled("%s", weapon_categories[weapon.category][column]);
                    ImGui::PopID();
                }
                if (!found) ImGui::TextDisabled("%s", t(Text::WeaponNoMatches));
                ImGui::EndListBox();
            }
            ImGui::PopStyleColor();
            ImGui::BeginDisabled(!selected_weapon_ || !game_features::weapon_acquisition_available() ||
                game_features::weapon_acquisition_pending());
            if (button(t(Text::AcquireWeapon), Kind::Primary) && selected_weapon_)
                act("weapon.acquire", game_features::acquire_weapon(selected_weapon_->key),
                    {{"weapon", selected_weapon_->name}, {"key", trace::hex(selected_weapon_->key, 8)}});
            ImGui::EndDisabled();
        }
        end_card();
        next_column();
        if (begin_card("##ammo", Text::CardAmmo)) {
            ImGui::BeginDisabled(!game_features::ammo_refill_available());
            if (button(t(Text::RefillCurrentWeapon), Kind::Primary)) act("weapon.refill", game_features::refill_current_weapon());
            ImGui::EndDisabled();
            bool infinite = game_features::infinite_ammo_enabled();
            ImGui::BeginDisabled(!game_features::infinite_ammo_available());
            if (toggle(t(Text::InfiniteAmmoClip), &infinite)) act("weapon.infinite_ammo", game_features::set_infinite_ammo(infinite), {{"value", infinite}});
            ImGui::EndDisabled();
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // Map
    // -----------------------------------------------------------------------

    void page_map() {
        const auto now = GetTickCount64();
        if (now >= next_location_load_) {
            location_file_error_ = !saved_locations::load(locations_);
            next_location_load_ = now + 1000;
        }
        if (!begin_columns("##map")) return;
        if (begin_card("##maptravel", Text::CardTravel)) {
            ImGui::BeginDisabled(!game_features::waypoint_teleport_available());
            if (button(t(Text::TeleportToWaypoint), Kind::Primary)) act("map.teleport_waypoint", game_features::teleport_to_waypoint());
            ImGui::EndDisabled();
            if (trainer_features::teleport_busy() && button(t(Text::CancelTeleport), Kind::Danger))
                act("map.cancel_teleport", trainer_features::cancel_teleport());
        }
        end_card();
        if (begin_card("##savelocation", Text::CardSaveLocation)) {
            input_text(t(Text::LocationName), location_name_, sizeof(location_name_));
            ImGui::BeginDisabled(!game_features::location_controls_available());
            if (button(t(Text::SaveCurrentLocation), Kind::Primary))
                act("map.save_location", game_features::save_current_location(location_name_), {{"name", std::string(location_name_)}});
            ImGui::EndDisabled();
            if (location_file_error_) help(Text::LocationFileFailed);
        }
        end_card();
        next_column();
        if (begin_card("##savedlocations", Text::CardSavedLocations)) {
            ImGui::PushStyleColor(ImGuiCol_FrameBg, palette::rgb(13, 18, 30));
            if (ImGui::BeginListBox("##locations", ImVec2(-FLT_MIN, px(220)))) {
                for (const auto& location : locations_) {
                    if (ImGui::Selectable(location.name.c_str(), selected_location_ == location.name) &&
                        selected_location_ != location.name) {
                        selected_location_ = location.name;
                        selected("map.location", location.name);
                    }
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%.1f, %.1f, %.1f  (%.0f°)", location.x, location.y, location.z, location.heading);
                }
                ImGui::EndListBox();
            }
            ImGui::PopStyleColor();
            const auto chosen = std::find_if(locations_.begin(), locations_.end(),
                [this](const auto& location) { return location.name == selected_location_; });
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            ImGui::BeginDisabled(chosen == locations_.end() || !game_features::location_controls_available());
            if (button(t(Text::TeleportSavedLocation), Kind::Primary, half) && chosen != locations_.end())
                act("map.teleport_location", game_features::teleport_to_location(*chosen),
                    {{"name", chosen->name}, {"x", chosen->x}, {"y", chosen->y}, {"z", chosen->z}, {"heading", chosen->heading}});
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(chosen == locations_.end());
            if (button(t(Text::DeleteSavedLocation), Kind::Danger, half))
                act("map.delete_location", game_features::remove_saved_location(selected_location_), {{"name", selected_location_}});
            ImGui::EndDisabled();
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // World
    // -----------------------------------------------------------------------

    void page_world() {
        const auto now = GetTickCount64();
        if (now >= next_world_refresh_) {
            world_features::refresh();
            next_world_refresh_ = now + 500;
        }
        const auto state = world_features::state();
        if (!begin_columns("##world")) return;
        if (begin_card("##clock", Text::CardClock)) {
            if (state && state->hour >= 0 && state->hour < 24 && state->minute >= 0 && state->minute < 60) {
                ImGui::PushFont(font_bold_, 34.0f);
                ImGui::Text("%02d:%02d", state->hour, state->minute);
                ImGui::PopFont();
            }
            slider_int(t(Text::ClockHour), &clock_hour_, 0, 23, "%02d");
            slider_int(t(Text::ClockMinute), &clock_minute_, 0, 59, "%02d");
            ImGui::BeginDisabled(!world_features::clock_available());
            if (button(t(Text::ApplyClock), Kind::Primary))
                act("world.set_clock", world_features::set_clock(clock_hour_, clock_minute_), {{"hour", clock_hour_}, {"minute", clock_minute_}});
            ImGui::EndDisabled();
        }
        end_card();
        if (begin_card("##timescale", Text::CardTimeScale)) {
            slider_float(t(Text::TimeScale), &time_scale_, 0.1f, 1.0f, "%.2fx");
            ImGui::BeginDisabled(!world_features::time_scale_available());
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            if (button(t(Text::ApplyTimeScale), Kind::Primary, half)) act("world.set_time_scale", world_features::set_time_scale(time_scale_), {{"scale", time_scale_}});
            ImGui::SameLine();
            if (button(t(Text::RestoreTimeScale), Kind::Ghost, half)) act("world.restore_time_scale", world_features::restore_time_scale());
            ImGui::EndDisabled();
        }
        end_card();
        next_column();
        if (begin_card("##weather", Text::CardWeather)) {
            if (state && !state->weather_types.empty()) {
                if (std::find(state->weather_types.begin(), state->weather_types.end(), selected_weather_) == state->weather_types.end())
                    selected_weather_ = state->weather_types.front();
                ImGui::PushStyleColor(ImGuiCol_FrameBg, palette::rgb(13, 18, 30));
                if (ImGui::BeginListBox("##weatherlist", ImVec2(-FLT_MIN, px(260)))) {
                    for (const auto hash : state->weather_types) {
                        ImGui::PushID(static_cast<int>(hash));
                        if (ImGui::Selectable(t(world_features::weather_name(hash)), selected_weather_ == hash) && selected_weather_ != hash) {
                            selected_weather_ = hash;
                            selected("world.weather", trace::hex(hash, 8));
                        }
                        ImGui::SameLine(ImGui::GetContentRegionAvail().x + ImGui::GetCursorPosX() - px(84));
                        ImGui::TextDisabled("0x%08X", hash);
                        ImGui::PopID();
                    }
                    ImGui::EndListBox();
                }
                ImGui::PopStyleColor();
                ImGui::BeginDisabled(!world_features::weather_available());
                if (button(t(Text::ApplyWeather), Kind::Primary))
                    act("world.set_weather", world_features::set_weather(selected_weather_), {{"hash", trace::hex(selected_weather_, 8)}});
                ImGui::EndDisabled();
            } else {
                help(Text::WeatherUnavailable);
            }
            ImGui::BeginDisabled(!world_features::weather_available());
            if (button(t(Text::RestoreWeather), Kind::Ghost)) act("world.restore_weather", world_features::restore_weather());
            ImGui::EndDisabled();
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // Scripts
    // -----------------------------------------------------------------------

    void page_scripts() {
        if (begin_card("##scripts", Text::CardScripts)) lua_scripts::draw_manager_tab(language_);
        end_card();
        if (begin_card("##scriptpages", Text::CardScriptPages)) {
            if (ImGui::BeginTabBar("##scripttabs")) {
                lua_scripts::draw_registered_tabs();
                ImGui::EndTabBar();
            }
        }
        end_card();
    }

    // -----------------------------------------------------------------------
    // Natives (explorer)
    // -----------------------------------------------------------------------

    struct ExplorerEntry {
        std::uint64_t hash;
        std::uintptr_t rva;
        const moddata::NativeSignature* signature;
    };

    void rebuild_explorer_index() {
        explorer_entries_.clear();
        const auto base = native_invoker::cached_image_base();
        for (const auto& [hash, handler] : native_invoker::handlers_snapshot()) {
            explorer_entries_.push_back({hash, base ? handler - base : 0, moddata::native_signature(hash)});
        }
        explorer_filter_key_.clear();
        explorer_index_ready_ = true;
    }

    void refilter_explorer() {
        const auto calls = trace::native_stats();
        std::set<std::uint64_t> called;
        for (const auto& stat : calls) called.insert(stat.hash);
        char key[512]{};
        std::snprintf(key, sizeof(key), "%s|%d|%d|%d|%d|%d|%zu|%zu|%zu", explorer_search_, explorer_namespace_,
            explorer_return_, explorer_named_only_, explorer_favorites_only_, explorer_called_only_, favorites_.size(),
            called.size(), explorer_renames_);
        if (explorer_filter_key_ == key) return;
        explorer_filter_key_ = key;
        explorer_visible_.clear();
        explorer_named_count_ = 0;
        for (const auto& e : explorer_entries_) if (moddata::native_name(e.hash)) ++explorer_named_count_;
        std::string search(explorer_search_);
        std::transform(search.begin(), search.end(), search.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        static constexpr const char* namespaces[]{"", "ENTITY", "PED", "VEHICLE", "PLAYER_MISC", "MISC"};
        static constexpr const char* returns[]{"", "void", "b", "i32", "u32", "f", "i64", "v128"};
        for (std::size_t i = 0; i < explorer_entries_.size(); ++i) {
            const auto& e = explorer_entries_[i];
            if (explorer_namespace_ > 0 && (!e.signature || e.signature->name_space != namespaces[explorer_namespace_])) continue;
            if (explorer_return_ > 0 && (!e.signature || e.signature->returns != returns[explorer_return_])) continue;
            const char* name = moddata::native_name(e.hash);
            if (explorer_named_only_ && !name) continue;
            if (explorer_favorites_only_ && !favorites_.count(e.hash)) continue;
            if (explorer_called_only_ && !called.count(e.hash)) continue;
            if (!search.empty()) {
                std::string hay = trace::hex(e.hash, 16) + " " + trace::hex(e.rva, 8) + " " + (name ? name : "");
                std::transform(hay.begin(), hay.end(), hay.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
                if (hay.find(search) == std::string::npos) continue;
            }
            explorer_visible_.push_back(i);
        }
    }

    void select_native(std::uint64_t hash) {
        explorer_selected_ = hash;
        explorer_args_ = native_explorer::default_args(hash);
        const char* name = moddata::native_name(hash);
        std::snprintf(explorer_rename_, sizeof(explorer_rename_), "%s", name ? name : "");
        explorer_repeat_ = false;
        trace::event(trace::Channel::Ui, "explorer.select", {{"hash", trace::hex(hash, 16)}, {"name", name ? name : "?"}});
    }

    static const char* return_label(const std::string& r) {
        return r == "b" ? "bool" : r == "i32" ? "int" : r == "u32" ? "uint" : r == "f" ? "float" : r == "i64" ? "int64"
            : r == "v128" ? "vec/guid" : r == "void" ? "void" : "?";
    }

    void explorer_call() {
        std::string error;
        if (!native_explorer::invoke(explorer_selected_, explorer_args_, &error)) push_toast(error, palette::kBad);
    }

    void page_natives() {
        if (!native_invoker::ready()) {
            help(Text::ExplorerUnavailable);
            return;
        }
        if (!explorer_index_ready_) rebuild_explorer_index();
        refilter_explorer();
        const auto now = GetTickCount64();
        if (explorer_repeat_ && explorer_selected_ && now >= explorer_next_repeat_ && !native_explorer::busy()) {
            explorer_next_repeat_ = now + static_cast<ULONGLONG>((std::max)(50, explorer_repeat_ms_));
            explorer_call();
        }

        if (!begin_columns("##natives")) return;
        if (begin_card("##nativelist", Text::CardNativeList)) {
            ImGui::TextDisabled(t(Text::ExplorerSignatures), moddata::native_signature_count(), explorer_named_count_);
            ImGui::SetNextItemWidth(-FLT_MIN);
            ImGui::InputTextWithHint("##nativesearch", "name, hash or RVA", explorer_search_, sizeof(explorer_search_));
            const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
            static constexpr const char* namespaces[]{"All", "ENTITY", "PED", "VEHICLE", "PLAYER", "MISC"};
            static constexpr const char* returns[]{"All", "void", "bool", "int", "uint", "float", "int64", "vec/guid"};
            ImGui::SetNextItemWidth(half);
            ImGui::Combo("##ns", &explorer_namespace_, namespaces, IM_ARRAYSIZE(namespaces));
            ImGui::SameLine();
            ImGui::SetNextItemWidth(half);
            ImGui::Combo("##ret", &explorer_return_, returns, IM_ARRAYSIZE(returns));
            ImGui::Checkbox(t(Text::ExplorerNamedOnly), &explorer_named_only_);
            ImGui::SameLine();
            ImGui::Checkbox(t(Text::ExplorerFavoritesOnly), &explorer_favorites_only_);
            ImGui::SameLine();
            ImGui::Checkbox(t(Text::ExplorerCalledOnly), &explorer_called_only_);
            ImGui::TextDisabled(t(Text::ExplorerShowing), explorer_visible_.size(), explorer_entries_.size());
            if (ImGui::BeginTable("##nativerows", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                    ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH, ImVec2(0, px(430)))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Native", ImGuiTableColumnFlags_WidthStretch, 3.2f);
                ImGui::TableSetupColumn("NS", ImGuiTableColumnFlags_WidthStretch, 1.1f);
                ImGui::TableSetupColumn("Args", ImGuiTableColumnFlags_WidthStretch, 0.6f);
                ImGui::TableSetupColumn("Ret", ImGuiTableColumnFlags_WidthStretch, 0.9f);
                ImGui::TableHeadersRow();
                ImGuiListClipper clipper;
                clipper.Begin(static_cast<int>(explorer_visible_.size()));
                while (clipper.Step()) {
                    for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                        const auto& e = explorer_entries_[explorer_visible_[static_cast<std::size_t>(row)]];
                        const char* name = moddata::native_name(e.hash);
                        const auto source = moddata::native_name_source(e.hash);
                        const auto label = (favorites_.count(e.hash) ? std::string("* ") : std::string()) +
                            (name ? std::string(name) : trace::hex(e.hash, 16));
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        ImGui::PushID(row);
                        ImGui::PushStyleColor(ImGuiCol_Text, source == moddata::NameSource::Verified ? palette::kAccent
                            : source == moddata::NameSource::User ? palette::kAccent2 : name ? palette::kText : palette::kMuted);
                        if (ImGui::Selectable(label.c_str(), explorer_selected_ == e.hash, ImGuiSelectableFlags_SpanAllColumns))
                            select_native(e.hash);
                        ImGui::PopStyleColor();
                        ImGui::PopID();
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", e.signature ? e.signature->name_space.c_str() : "?");
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%d", e.signature ? e.signature->argc : -1);
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", e.signature ? return_label(e.signature->returns) : "?");
                    }
                }
                ImGui::EndTable();
            }
        }
        end_card();

        next_column();
        if (begin_card("##nativedetail", Text::CardNativeDetail)) {
            if (!explorer_selected_) {
                help(Text::ExplorerPickNative);
            } else {
                draw_native_detail();
            }
        }
        end_card();
        if (begin_card("##nativehistory", Text::CardNativeHistory)) {
            if (button(t(Text::ExplorerClearHistory), Kind::Ghost)) native_explorer::clear_history();
            const auto history = native_explorer::history();
            if (history.empty()) help(Text::ExplorerNoHistory);
            ImGui::BeginChild("##historylines", ImVec2(0, px(260)), ImGuiChildFlags_None);
            for (const auto& r : history) {
                ImGui::PushID(static_cast<int>(r.id));
                ImGui::TextColored(to_vec(r.ok ? palette::kAccent : palette::kBad), "#%llu  %s(%s)  %.1f us",
                    static_cast<unsigned long long>(r.id), r.name.c_str(), r.args_text.c_str(), r.microseconds);
                ImGui::PushStyleColor(ImGuiCol_Text, palette::kMuted);
                ImGui::PushFont(nullptr, 13.0f);
                ImGui::TextUnformatted(native_explorer::interpret(r).c_str());
                ImGui::PopFont();
                ImGui::PopStyleColor();
                ImGui::PopID();
            }
            ImGui::EndChild();
        }
        end_card();
        end_columns();
    }

    void draw_native_detail() {
        const auto hash = explorer_selected_;
        const auto* signature = moddata::native_signature(hash);
        const char* name = moddata::native_name(hash);
        ImGui::PushFont(font_bold_, 18.0f);
        ImGui::TextUnformatted(name ? name : trace::hex(hash, 16).c_str());
        ImGui::PopFont();
        std::string slots;
        if (signature) for (const auto& a : signature->args) slots += (slots.empty() ? "" : " ") + a;
        ImGui::TextDisabled("%s  ·  %s  ·  rva %s", trace::hex(hash, 16).c_str(),
            signature ? signature->name_space.c_str() : "?", signature ? trace::hex(signature->rva, 8).c_str() : "?");
        ImGui::TextDisabled("slots [%s] -> %s", slots.c_str(), signature ? return_label(signature->returns) : "?");
        if (const char* verified = moddata::native_verified_signature(hash))
            ImGui::TextColored(to_vec(palette::kAccent), "verified: %s", verified);

        bool favorite = favorites_.count(hash) != 0;
        if (toggle(t(Text::ExplorerFavorite), &favorite)) {
            if (favorite) favorites_.insert(hash);
            else favorites_.erase(hash);
            std::string list;
            for (const auto h : favorites_) list += (list.empty() ? "" : ",") + trace::hex(h, 16);
            settings_.set("explorer_favorites", list);
        }
        input_text(t(Text::ExplorerRename), explorer_rename_, sizeof(explorer_rename_));
        if (button(t(Text::ExplorerSaveName))) {
            moddata::set_user_name(hash, explorer_rename_);
            ++explorer_renames_;
        }

        ImGui::SeparatorText(t(Text::ExplorerArguments));
        if (explorer_args_.empty()) help(Text::ExplorerNoArguments);
        int remove = -1;
        for (std::size_t i = 0; i < explorer_args_.size(); ++i) {
            auto& arg = explorer_args_[i];
            ImGui::PushID(static_cast<int>(i));
            ImGui::TextDisabled("%zu", i + 1);
            ImGui::SameLine();
            ImGui::SetNextItemWidth(px(96));
            int kind = static_cast<int>(arg.kind);
            const char* kinds[static_cast<int>(native_explorer::ArgKind::Count)]{};
            for (int k = 0; k < static_cast<int>(native_explorer::ArgKind::Count); ++k)
                kinds[k] = native_explorer::kind_name(static_cast<native_explorer::ArgKind>(k));
            if (ImGui::Combo("##kind", &kind, kinds, static_cast<int>(native_explorer::ArgKind::Count)))
                arg.kind = static_cast<native_explorer::ArgKind>(kind);
            ImGui::SameLine();
            const float width = ImGui::GetContentRegionAvail().x - px(34);
            ImGui::SetNextItemWidth(width);
            switch (arg.kind) {
                case native_explorer::ArgKind::Int: ImGui::InputScalar("##v", ImGuiDataType_S64, &arg.integer); break;
                case native_explorer::ArgKind::Float: ImGui::InputFloat("##v", &arg.real, 0.0f, 0.0f, "%.4f"); break;
                case native_explorer::ArgKind::Bool: ImGui::Checkbox("##v", &arg.boolean); break;
                case native_explorer::ArgKind::Hash:
                    ImGui::InputTextWithHint("##v", "model/weapon name or 0x...", arg.text, sizeof(arg.text));
                    break;
                case native_explorer::ArgKind::Raw: ImGui::InputTextWithHint("##v", "0x... or decimal", arg.text, sizeof(arg.text)); break;
                case native_explorer::ArgKind::String: ImGui::InputText("##v", arg.text, sizeof(arg.text)); break;
                case native_explorer::ArgKind::Entity: {
                    int source = static_cast<int>(arg.entity);
                    const char* names[static_cast<int>(native_explorer::EntitySource::Count)]{};
                    for (int k = 0; k < static_cast<int>(native_explorer::EntitySource::Count); ++k)
                        names[k] = native_explorer::entity_source_name(static_cast<native_explorer::EntitySource>(k));
                    if (ImGui::Combo("##v", &source, names, static_cast<int>(native_explorer::EntitySource::Count)))
                        arg.entity = static_cast<native_explorer::EntitySource>(source);
                    if (arg.entity == native_explorer::EntitySource::Custom) {
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        ImGui::InputTextWithHint("##guid", "0xHIGH:0xLOW", arg.guid, sizeof(arg.guid));
                    }
                    break;
                }
                case native_explorer::ArgKind::Vector3: {
                    int source = static_cast<int>(arg.vector);
                    const char* names[static_cast<int>(native_explorer::VectorSource::Count)]{};
                    for (int k = 0; k < static_cast<int>(native_explorer::VectorSource::Count); ++k)
                        names[k] = native_explorer::vector_source_name(static_cast<native_explorer::VectorSource>(k));
                    if (ImGui::Combo("##v", &source, names, static_cast<int>(native_explorer::VectorSource::Count)))
                        arg.vector = static_cast<native_explorer::VectorSource>(source);
                    if (arg.vector == native_explorer::VectorSource::Custom) {
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        ImGui::InputFloat3("##xyz", arg.xyz, "%.2f");
                    }
                    break;
                }
                case native_explorer::ArgKind::Count: break;
            }
            ImGui::SameLine();
            if (ImGui::Button("x", ImVec2(px(26), 0))) remove = static_cast<int>(i);
            ImGui::PopID();
        }
        if (remove >= 0) explorer_args_.erase(explorer_args_.begin() + remove);
        const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) * 0.5f;
        if (button(t(Text::ExplorerAddArgument), Kind::Ghost, half)) explorer_args_.push_back({});
        ImGui::SameLine();
        if (button(t(Text::ExplorerResetArguments), Kind::Ghost, half)) explorer_args_ = native_explorer::default_args(hash);
        const int used = native_explorer::slots(explorer_args_);
        if (signature && used != signature->argc)
            ImGui::TextColored(to_vec(palette::kWarn), t(Text::ExplorerSlotMismatch), used, signature->argc);

        ImGui::PushStyleColor(ImGuiCol_Text, palette::kWarn);
        ImGui::TextWrapped("%s", t(Text::ExplorerWarning));
        ImGui::PopStyleColor();
        if (button(t(Text::ExplorerInvoke), Kind::Primary)) explorer_call();
        ImGui::TextColored(to_vec(palette::kMuted), "%s", t(Text::ExplorerRepeat));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(px(110));
        ImGui::InputInt("ms##repeatms", &explorer_repeat_ms_, 50, 500);
        explorer_repeat_ms_ = std::clamp(explorer_repeat_ms_, 50, 60000);
        ImGui::SameLine();
        if (ImGui::Checkbox("##repeat", &explorer_repeat_))
            trace::event(trace::Channel::Ui, "explorer.repeat", {{"hash", trace::hex(hash, 16)}, {"on", explorer_repeat_}, {"ms", explorer_repeat_ms_}});
        if (button(t(Text::ExplorerCopyLua), Kind::Secondary, half)) {
            ImGui::SetClipboardText(native_explorer::lua_snippet(hash, explorer_args_).c_str());
            push_toast("Lua call copied to the clipboard", palette::kGood);
        }
        ImGui::SameLine();
        if (button(t(Text::ExplorerCopyHash), Kind::Secondary, half)) ImGui::SetClipboardText(trace::hex(hash, 16).c_str());
    }

    // -----------------------------------------------------------------------
    // Developer
    // -----------------------------------------------------------------------

    void open_folder(const std::wstring& path, const char* what) {
        if (path.empty()) return;
        std::error_code error;
        std::filesystem::create_directories(path, error);
        const auto result = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        trace::event(trace::Channel::Action, "dev.open_folder", {{"what", what}, {"path", utf8(path)}, {"ok", result > 32}});
    }

    void page_developer() {
        if (!begin_columns("##developer")) return;
        if (begin_card("##journal", Text::CardJournal)) {
            ImGui::TextWrapped(t(Text::JournalSession), trace::session_name().c_str());
            ImGui::PushStyleColor(ImGuiCol_Text, palette::kFaint);
            ImGui::TextWrapped("%s", utf8(trace::session_directory()).c_str());
            ImGui::PopStyleColor();
            ImGui::Text(t(Text::JournalCounts), static_cast<unsigned long long>(trace::event_count()),
                static_cast<unsigned long long>(trace::dropped_count()));
            if (button(t(Text::OpenJournalFolder), Kind::Primary)) open_folder(trace::session_directory(), "journal");
            if (button(t(Text::CaptureSnapshot))) {
                moddata::request_state_snapshot("manual", ui_fields(game_));
                trace::event(trace::Channel::Action, "dev.snapshot", {});
            }
            bool verbose = trace::verbose_natives();
            if (toggle(t(Text::TraceVerboseNatives), &verbose)) {
                trace::set_verbose_natives(verbose);
                settings_.set("trace_verbose_natives", verbose);
            }
            ImGui::TextColored(to_vec(palette::kMuted), "%s", t(Text::TraceChannels));
            if (ImGui::BeginTable("##channels", 3, ImGuiTableFlags_SizingStretchSame)) {
                for (int i = 0; i < static_cast<int>(trace::Channel::Count); ++i) {
                    ImGui::TableNextColumn();
                    const auto channel = static_cast<trace::Channel>(i);
                    bool on = trace::enabled(channel);
                    if (ImGui::Checkbox(trace::channel_name(channel), &on)) {
                        trace::event(trace::Channel::Ui, "trace.channel", {{"channel", trace::channel_name(channel)}, {"value", on}});
                        trace::set_enabled(channel, on);
                        settings_.set(std::string("trace_") + trace::channel_name(channel), on);
                    }
                }
                ImGui::EndTable();
            }
        }
        end_card();
        if (begin_card("##moddata", Text::CardModData)) {
            ImGui::Text(t(Text::NativeDatabase), moddata::native_name_count());
            ImGui::BeginDisabled(dump_running_.load());
            if (button(dump_running_.load() ? t(Text::DumpingModData) : t(Text::DumpModData), Kind::Primary))
                start_moddata_dump("manual");
            ImGui::EndDisabled();
            if (button(t(Text::OpenModDataFolder))) open_folder(moddata::latest_directory(), "moddata");
            std::lock_guard lock(dump_mutex_);
            if (!dump_summary_.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, palette::kMuted);
                ImGui::TextUnformatted(dump_summary_.c_str());
                ImGui::PopStyleColor();
            }
        }
        end_card();
        if (begin_card("##livestate", Text::CardLiveState)) {
            const auto snapshot = moddata::latest_snapshot();
            if (snapshot.empty()) {
                help(Text::LiveStateEmpty);
            } else if (ImGui::BeginTable("##live", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                for (const auto& [key, value] : snapshot) {
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextColored(to_vec(palette::kMuted), "%s", key.c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(value.c_str());
                }
                ImGui::EndTable();
            }
        }
        end_card();
        next_column();
        if (begin_card("##natives", Text::CardNatives)) {
            native_filter_.Draw("##nativefilter", -FLT_MIN);
            const auto now = GetTickCount64();
            if (now >= next_stats_refresh_) {
                native_stats_ = trace::native_stats();
                next_stats_refresh_ = now + 750;
            }
            if (native_stats_.empty()) {
                help(Text::NoNativeCalls);
            } else if (ImGui::BeginTable("##nativetable", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                        ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH, ImVec2(0, px(260)))) {
                ImGui::TableSetupScrollFreeze(0, 1);
                ImGui::TableSetupColumn("Native", ImGuiTableColumnFlags_WidthStretch, 3.0f);
                ImGui::TableSetupColumn("Calls", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Avg µs", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableSetupColumn("Origin", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                ImGui::TableHeadersRow();
                for (const auto& stat : native_stats_) {
                    const char* name = moddata::native_name(stat.hash);
                    const auto hash = trace::hex(stat.hash, 16);
                    const std::string label = name ? std::string(name) : hash;
                    if (!native_filter_.PassFilter(label.c_str()) && !native_filter_.PassFilter(hash.c_str())) continue;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(label.c_str());
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("%s\nhandler %s\nlast args %s\nlast return %s", hash.c_str(),
                            trace::hex(stat.handler).c_str(), stat.last_args.c_str(), stat.last_return.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%llu", static_cast<unsigned long long>(stat.calls));
                    ImGui::TableNextColumn();
                    ImGui::Text("%.1f", stat.calls ? stat.total_ns / static_cast<double>(stat.calls) / 1000.0 : 0.0);
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", stat.origins.c_str());
                }
                ImGui::EndTable();
            }
        }
        end_card();
        if (begin_card("##feed", Text::CardFeed)) {
            feed_filter_.Draw("##feedfilter", ImGui::GetContentRegionAvail().x - px(90));
            ImGui::SameLine();
            ImGui::Checkbox(t(Text::FollowFeed), &follow_feed_);
            ImGui::PushStyleColor(ImGuiCol_ChildBg, palette::rgb(9, 12, 20));
            ImGui::BeginChild("##feedlines", ImVec2(0, px(260)), ImGuiChildFlags_Borders, ImGuiWindowFlags_HorizontalScrollbar);
            ImGui::PushFont(nullptr, 12.5f);
            for (const auto& line : trace::recent(300)) {
                if (!feed_filter_.PassFilter(line.c_str())) continue;
                const auto separator = line.find(" | ", 0);
                ImGui::TextColored(to_vec(feed_color(line)), "%s",
                    separator == std::string::npos ? line.c_str() : line.c_str() + (std::min)(line.size(), std::size_t{26}));
            }
            ImGui::PopFont();
            if (follow_feed_) ImGui::SetScrollHereY(1.0f);
            ImGui::EndChild();
            ImGui::PopStyleColor();
        }
        end_card();
        end_columns();
    }

    static ImU32 feed_color(const std::string& line) {
        if (line.find("| ui ") != std::string::npos || line.find("| action ") != std::string::npos) return palette::kAccent;
        if (line.find("| native ") != std::string::npos) return palette::kAccent2;
        if (line.find("| status ") != std::string::npos) return palette::kWarn;
        if (line.find("| state ") != std::string::npos) return palette::rgb(196, 181, 253);
        if (line.find("fail") != std::string::npos || line.find("error") != std::string::npos) return palette::kBad;
        return palette::kMuted;
    }

    // -----------------------------------------------------------------------
    // Session
    // -----------------------------------------------------------------------

    void page_session() {
        if (!begin_columns("##session")) return;
        if (begin_card("##about", Text::CardAbout)) {
            ImGui::TextUnformatted(t(Text::QqGroup));
            ImGui::Text("PID  %lu", GetCurrentProcessId());
            ImGui::TextDisabled(t(Text::BuildInfo), __DATE__ " " __TIME__);
            const auto path = squirtlesviper_log::file_path();
            if (!path.empty()) {
                ImGui::TextColored(to_vec(palette::kMuted), "%s", t(Text::LogFile));
                ImGui::PushStyleColor(ImGuiCol_Text, palette::kFaint);
                ImGui::TextWrapped("%s", utf8(path).c_str());
                ImGui::PopStyleColor();
            }
            ImGui::TextWrapped(t(Text::NativeRuntime), utf8(native_invoker::status()).c_str());
        }
        end_card();
        if (begin_card("##diagnostics", Text::CardDiagnostics)) {
            if (button(t(Text::ExportReport), Kind::Primary)) {
                std::string report;
                const auto exported = diagnostics::export_report(&report);
                if (exported.empty()) {
                    export_state_ = 2;
                    export_path_.clear();
                } else {
                    export_state_ = 1;
                    export_path_ = utf8(exported);
                    ImGui::SetClipboardText(report.c_str());
                    squirtlesviper_log::write("Diagnostic report exported to " + export_path_);
                }
                act("session.export_report", export_state_ == 1, {{"path", export_path_}});
            }
            if (export_state_ == 1) {
                ImGui::TextWrapped("%s", t(Text::ExportReportDone));
                ImGui::PushStyleColor(ImGuiCol_Text, palette::kFaint);
                ImGui::TextWrapped("%s", export_path_.c_str());
                ImGui::PopStyleColor();
            } else if (export_state_ == 2) {
                ImGui::TextColored(to_vec(palette::kBad), "%s", t(Text::ExportReportFailed));
            }
        }
        end_card();
        next_column();
        if (begin_card("##settings", Text::CardSettings)) {
            if (toggle(t(Text::AutoHideFocus), &auto_hide_)) settings_.set("auto_hide_on_focus_loss", auto_hide_);
            help(Text::AutoHideHelp);
        }
        end_card();
        end_columns();
    }

    // -----------------------------------------------------------------------
    // Logs
    // -----------------------------------------------------------------------

    void page_logs() {
        log_filter_.Draw("##logfilter", -FLT_MIN);
        ImGui::PushStyleColor(ImGuiCol_ChildBg, palette::kCard);
        ImGui::PushStyleColor(ImGuiCol_Border, palette::kCardBorder);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(px(14), px(12)));
        ImGui::BeginChild("##logoutput", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AlwaysUseWindowPadding);
        ImGui::PushFont(nullptr, 13.0f);
        for (const auto& line : squirtlesviper_log::recent()) {
            if (!log_filter_.PassFilter(line.c_str())) continue;
            const bool bad = line.find("fail") != std::string::npos || line.find("Fail") != std::string::npos ||
                line.find("error") != std::string::npos;
            ImGui::PushStyleColor(ImGuiCol_Text, bad ? palette::kBad : palette::kMuted);
            ImGui::TextWrapped("%s", line.c_str());
            ImGui::PopStyleColor();
        }
        ImGui::PopFont();
        if (ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 8.0f) ImGui::SetScrollHereY(1.0f);
        ImGui::EndChild();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(2);
    }

public:
    void set_game(HWND game) { game_ = game; }

private:
    HINSTANCE instance_;
    HWND window_{};
    HWND game_{};
    Settings settings_;
    Page page_{Page::Player};
    bool auto_hide_{};
    POINT position_{};
    bool has_position_{};
    ImFont* font_regular_{};
    ImFont* font_bold_{};
    std::deque<Toast> toasts_;
    i18n::Text last_status_{};
    bool status_seen_{};
    bool runtime_was_ready_{};
    ULONGLONG next_snapshot_{};
    ULONGLONG next_availability_{};
    ULONGLONG next_stats_refresh_{};
    std::map<std::string, int> availability_;
    std::vector<trace::NativeStat> native_stats_;
    ImGuiTextFilter native_filter_;
    ImGuiTextFilter feed_filter_;
    ImGuiTextFilter log_filter_;
    bool follow_feed_{true};
    std::vector<ExplorerEntry> explorer_entries_;
    std::vector<std::size_t> explorer_visible_;
    std::string explorer_filter_key_;
    bool explorer_index_ready_{};
    std::size_t explorer_named_count_{};
    char explorer_search_[96]{};
    int explorer_namespace_{};
    int explorer_return_{};
    bool explorer_named_only_{};
    bool explorer_favorites_only_{};
    bool explorer_called_only_{};
    std::size_t explorer_renames_{};
    std::uint64_t explorer_selected_{};
    std::vector<native_explorer::Arg> explorer_args_;
    char explorer_rename_[96]{};
    bool explorer_repeat_{};
    int explorer_repeat_ms_{500};
    ULONGLONG explorer_next_repeat_{};
    std::set<std::uint64_t> favorites_;
    std::thread dump_thread_;
    std::atomic<bool> dump_running_{};
    std::mutex dump_mutex_;
    std::string dump_summary_;
    std::string dump_directory_;

    int wanted_level_{};
    int max_wanted_level_{5};
    std::int64_t cash_amount_{999999};
    int export_state_{};
    std::string export_path_;
    ULONGLONG next_health_refresh_{};
    ULONGLONG next_world_refresh_{};
    ULONGLONG next_location_load_{};
    std::vector<saved_locations::Location> locations_;
    std::string selected_location_;
    char location_name_[128]{};
    bool location_file_error_{};
    int clock_hour_{12};
    int clock_minute_{};
    float time_scale_{1.0f};
    float stamina_depletion_{1.0f};
    float stamina_recharge_{1.0f};
    float noclip_speed_{10.0f};
    int progress_character_{};
    int attribute_ranks_[2][4]{{100, 100, 100, 100}, {100, 100, 100, 100}};
    int criminal_record_[2]{};
    int relationship_points_{50};
    std::size_t spawn_preset_{};
    int spawn_category_{-1};
    char spawn_search_[128]{};
    float spawn_distance_{10.0f};
    const WeaponPreset* selected_weapon_{};
    int weapon_category_{-1};
    ImGuiTextFilter weapon_filter_;
    std::uint32_t selected_weather_{};
    bool class_registered_{};
    bool win32_ready_{};
    bool dx11_ready_{};
    bool chinese_font_available_{};
    i18n::Language language_{i18n::Language::English};
    int width_{};
    int height_{};
    ImGuiContext* context_{};
    ComPtr<IDXGISwapChain> swap_chain_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> device_context_;
    ComPtr<ID3D11RenderTargetView> target_;
};

// ---------------------------------------------------------------------------
// Session lifecycle
// ---------------------------------------------------------------------------

void start_journal(const char* mode) {
    squirtlesviper_log::initialize();
    trace::initialize();
    trace::set_thread_role("ui");
    trace::event(trace::Channel::Lifecycle, "session.start", {
        {"mode", mode}, {"pid", static_cast<unsigned long>(GetCurrentProcessId())},
        {"journal", trace::to_utf8(trace::session_directory())}});
}

void stop_journal(DWORD result) {
    trace::event(trace::Channel::Lifecycle, "session.stop", {{"result", static_cast<unsigned long>(result)}});
    trace::shutdown();
    squirtlesviper_log::shutdown();
}

void runtime_startup() {
    trace::set_thread_role("runtime");
    moddata::load_native_names();
    native_invoker::initialize();
}

#if defined(SQUIRTLES_STANDALONE_MOD)
// Name of the host that loads the DLL without the loader (set per variant in CMake).
#if !defined(SQUIRTLES_HOST_NAME)
#define SQUIRTLES_HOST_NAME "Darner"
#endif
// Set when the DLL was loaded by the host (Darner's mods folder, or the VIper bootstrap
// mod) instead of being injected by the loader. It then stays loaded for the life of the process.
bool g_standalone{};

struct WindowSearch {
    DWORD pid;
    HWND best;
    long long best_area;
};

BOOL CALLBACK find_game_window_proc(HWND window, LPARAM parameter) {
    auto* search = reinterpret_cast<WindowSearch*>(parameter);
    DWORD owner{};
    GetWindowThreadProcessId(window, &owner);
    if (owner != search->pid || !IsWindowVisible(window)) return TRUE;
    if (GetWindow(window, GW_OWNER) != nullptr) return TRUE;
    wchar_t class_name[96]{};
    GetClassNameW(window, class_name, static_cast<int>(std::size(class_name)));
    if (std::wcscmp(class_name, squirtlesviper_window_class) == 0 ||
        std::wcscmp(class_name, L"ConsoleWindowClass") == 0 ||
        std::wcscmp(class_name, L"CASCADIA_HOSTING_WINDOW_CLASS") == 0) return TRUE;
    RECT rect{};
    if (!GetWindowRect(window, &rect)) return TRUE;
    const long width = rect.right - rect.left;
    const long height = rect.bottom - rect.top;
    if (width < 640 || height < 360) return TRUE;
    const long long area = static_cast<long long>(width) * height;
    if (area > search->best_area) {
        search->best = window;
        search->best_area = area;
    }
    return TRUE;
}

// The largest visible top-level window of this process: the host's game window.
HWND wait_for_game_window() {
    for (int attempt = 0; attempt < 600; ++attempt) {
        WindowSearch search{GetCurrentProcessId(), nullptr, 0};
        EnumWindows(find_game_window_proc, reinterpret_cast<LPARAM>(&search));
        if (search.best) return search.best;
        Sleep(1000);
    }
    return nullptr;
}

DWORD run_standalone(HINSTANCE instance) {
    g_standalone = true;
    squirtlesviper_log::write(SQUIRTLES_HOST_NAME " mod mode: waiting for the game window.");
    const HWND game = wait_for_game_window();
    if (!game) {
        squirtlesviper_log::write("Startup failed: no game window appeared in this process within 10 minutes.");
        stop_journal(1);
        return 1;
    }
    trace::event(trace::Channel::Window, "game_window.found", {{"hwnd", trace::hex(reinterpret_cast<std::uintptr_t>(game))}});
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stop) {
        squirtlesviper_log::write("Startup failed: could not create the stop event.");
        stop_journal(1);
        return 1;
    }
    Menu menu(instance);
    menu.set_game(game);
    if (!menu.initialize(game)) {
        squirtlesviper_log::write("Startup failed: menu renderer initialization failed.");
        stop_journal(1);
        return 1;
    }
    squirtlesviper_log::write("squirtlesviper menu initialized (" SQUIRTLES_HOST_NAME " mod).");
    lua_scripts::initialize();
    std::thread runtime_thread([&stop] {
        trace::set_thread_role("runtime");
        moddata::load_native_names();
        // The host may map the game image after mods are loaded, so wait until it shows up.
        for (int attempt = 0; attempt < 400 && WaitForSingleObject(stop.value, 0) == WAIT_TIMEOUT; ++attempt) {
            if (native_invoker::game_image_base()) {
                native_invoker::initialize();
                return;
            }
            WaitForSingleObject(stop.value, 1500);
        }
    });
    menu.run(game, stop.value);
    SetEvent(stop.value);
    lua_scripts::shutdown();
    if (runtime_thread.joinable()) runtime_thread.join();
    if (!game_features::shutdown()) squirtlesviper_log::write("Timed out restoring temporary trainer settings.");
    squirtlesviper_log::write("squirtlesviper menu session is stopping.");
    const bool stopped = native_invoker::shutdown();
    if (!stopped) squirtlesviper_log::write("Native hook shutdown failed.");
    stop_journal(stopped ? 0 : 2);
    return stopped ? 0 : 2;
}
#endif

DWORD run_session(HINSTANCE instance) {
    start_journal("loader");
    squirtlesviper_log::write("squirtlesviper session started in process " + std::to_string(GetCurrentProcessId()) + ".");
    const auto pid = GetCurrentProcessId();
    Handle map(OpenFileMappingW(FILE_MAP_WRITE, FALSE, ipc_name(pid, L".state").c_str()));
    Handle ready(OpenEventW(EVENT_MODIFY_STATE, FALSE, ipc_name(pid, L".ready").c_str()));
    Handle stop(OpenEventW(SYNCHRONIZE, FALSE, ipc_name(pid, L".stop").c_str()));
    if (!map || !ready || !stop) {
#if defined(SQUIRTLES_STANDALONE_MOD)
        // No loader created the IPC objects: this DLL was loaded by the host as a mod.
        trace::event(trace::Channel::Lifecycle, "session.mode", {{"mode", "standalone_mod"}, {"host", SQUIRTLES_HOST_NAME}});
        return run_standalone(instance);
#else
        squirtlesviper_log::write("Startup failed: loader IPC objects could not be opened.");
        stop_journal(1);
        return 1;
#endif
    }
    SessionView session(map.value, FILE_MAP_WRITE);
    if (!session.data) {
        squirtlesviper_log::write("Startup failed: loader IPC memory could not be mapped.");
        stop_journal(1);
        return 1;
    }

    const auto report = [&](Startup status) {
        InterlockedExchange(&session.data->startup, static_cast<LONG>(status));
        SetEvent(ready.value);
        trace::event(trace::Channel::Lifecycle, "loader.report", {{"startup", static_cast<int>(status)}});
    };
    const auto game = reinterpret_cast<HWND>(session.data->game_window);
    DWORD owner{};
    GetWindowThreadProcessId(game, &owner);
    if (owner != pid) {
        squirtlesviper_log::write("Startup failed: game window owner does not match this process.");
        report(Startup::InvalidWindow);
        stop_journal(1);
        return 1;
    }
    Menu menu(instance);
    menu.set_game(game);
    if (!menu.initialize(game)) {
        squirtlesviper_log::write("Startup failed: menu renderer initialization failed.");
        report(Startup::GraphicsError);
        stop_journal(1);
        return 1;
    }
    squirtlesviper_log::write("squirtlesviper menu initialized.");
    lua_scripts::initialize();
    report(Startup::Ready);
    std::thread runtime_thread(runtime_startup);
    menu.run(game, stop.value);
    lua_scripts::shutdown();
    if (runtime_thread.joinable()) runtime_thread.join();
    if (!game_features::shutdown()) squirtlesviper_log::write("Timed out restoring temporary trainer settings before unload.");
    squirtlesviper_log::write("squirtlesviper menu session is stopping.");
    const bool stopped = native_invoker::shutdown();
    if (!stopped) squirtlesviper_log::write("Native hook shutdown failed; the DLL remains pinned.");
    stop_journal(stopped ? 0 : 2);
    return stopped ? 0 : 2;
}

DWORD WINAPI session_thread(void* instance) {
    const auto module = static_cast<HINSTANCE>(instance);
    const auto result = run_session(module);
#if defined(SQUIRTLES_STANDALONE_MOD)
    if (g_standalone) return result;
#endif
    if (result == 2) {
        HMODULE pinned{};
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
            reinterpret_cast<LPCWSTR>(&session_thread), &pinned);
    }
    FreeLibraryAndExitThread(module, result);
}

} // namespace

BOOL APIENTRY DllMain(HINSTANCE instance, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        // Windows calls the worker after DLL_PROCESS_ATTACH returns. Keep all
        // window, graphics and session initialization outside the loader lock.
        const HANDLE thread = CreateThread(nullptr, 0, session_thread, instance, 0, nullptr);
        if (!thread) return FALSE;
        CloseHandle(thread);
    }
    return TRUE;
}

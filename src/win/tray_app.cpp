#include "win/tray_app.hpp"

#include "core/logger.hpp"
#include "win/com_helpers.hpp"
#include "win/process_inspector.hpp"

#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <mutex>
#include <queue>
#include <vector>

namespace calltap::win {
namespace {

constexpr UINT kTrayCallbackMsg = WM_APP + 1;
constexpr UINT kRefreshStatusMsg = WM_APP + 2;
constexpr UINT kBalloonMsg = WM_APP + 3;
constexpr UINT_PTR kStatusTimerId = 1001;
constexpr UINT kTrayIconId = 1;

constexpr UINT kCmdPauseToggle = 2001;
constexpr UINT kCmdOpenRecordings = 2002;
constexpr UINT kCmdEditConfig = 2003;
constexpr UINT kCmdReloadConfig = 2004;
constexpr UINT kCmdAutoStartToggle = 2005;
constexpr UINT kCmdStopAll = 2006;
constexpr UINT kCmdExit = 2007;

constexpr UINT kCmdStopSessionBase = 3000;
constexpr UINT kCmdManualStartBase = 4000;

constexpr wchar_t kWindowClassName[] = L"CallTap_HiddenTrayWindow_v1";
constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValueName[] = L"CallTap";

enum class IconVisualState {
    Idle,
    Recording,
    Paused,
};

struct BalloonPayload {
    std::string title;
    std::string message;
    bool is_warning = false;
};

// Procedurally renders a crisp 32x32 32-bit ARGB tray icon using GDI DIBSection
// with anti-aliased circle background and clear waveform/dot glyph (no external .ico files needed).
HICON CreateStatusTrayIcon(IconVisualState state) {
    constexpr int kSize = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = kSize;
    bi.bV5Height = -kSize; // Top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000u;
    bi.bV5GreenMask = 0x0000FF00u;
    bi.bV5BlueMask = 0x000000FFu;
    bi.bV5AlphaMask = 0xFF000000u;

    void* bits = nullptr;
    HDC screen_dc = GetDC(nullptr);
    HBITMAP color_bmp = CreateDIBSection(screen_dc, reinterpret_cast<BITMAPINFO*>(&bi),
                                         DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screen_dc);
    if (!color_bmp || !bits) {
        return LoadIconW(nullptr, IDI_APPLICATION);
    }

    auto* px = static_cast<uint32_t*>(bits);
    uint8_t bg_r = 45, bg_g = 115, bg_b = 205; // Idle: crisp slate-blue
    if (state == IconVisualState::Recording) {
        bg_r = 220; bg_g = 42; bg_b = 42;      // Recording: vivid red
    } else if (state == IconVisualState::Paused) {
        bg_r = 215; bg_g = 145; bg_b = 28;     // Paused: amber
    }

    auto pack_argb = [](uint8_t a, uint8_t r, uint8_t g, uint8_t b) -> uint32_t {
        return (static_cast<uint32_t>(a) << 24) |
               (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8) |
               static_cast<uint32_t>(b);
    };

    const float cx = 15.5f;
    const float cy = 15.5f;
    const float outer_r = 14.5f;

    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            const float dx = static_cast<float>(x) - cx;
            const float dy = static_cast<float>(y) - cy;
            const float dist = std::sqrt(dx * dx + dy * dy);

            float cov = std::clamp(outer_r + 0.5f - dist, 0.0f, 1.0f);
            if (cov <= 0.0f) {
                px[y * kSize + x] = 0;
                continue;
            }

            // Inner white glyph:
            // Recording -> solid white center circle (record badge)
            // Paused    -> two vertical pause bars
            // Idle      -> stylized dual-channel vertical audio bars (L & R)
            bool white_glyph = false;
            if (state == IconVisualState::Recording) {
                white_glyph = (dist <= 6.0f);
            } else if (state == IconVisualState::Paused) {
                white_glyph = (y >= 9 && y <= 22) &&
                              ((x >= 10 && x <= 13) || (x >= 18 && x <= 21));
            } else {
                const bool bar1 = (x >= 8 && x <= 10 && y >= 13 && y <= 19);
                const bool bar2 = (x >= 13 && x <= 15 && y >= 8 && y <= 23);
                const bool bar3 = (x >= 18 && x <= 20 && y >= 10 && y <= 21);
                const bool bar4 = (x >= 23 && x <= 24 && y >= 14 && y <= 18);
                white_glyph = bar1 || bar2 || bar3 || bar4;
            }

            const uint8_t r = white_glyph ? 255 : bg_r;
            const uint8_t g = white_glyph ? 255 : bg_g;
            const uint8_t b = white_glyph ? 255 : bg_b;
            const uint8_t a = static_cast<uint8_t>(std::lround(cov * 255.0f));
            px[y * kSize + x] = pack_argb(a, r, g, b);
        }
    }

    HBITMAP mask_bmp = CreateBitmap(kSize, kSize, 1, 1, nullptr);
    ICONINFO ii{};
    ii.fIcon = TRUE;
    ii.hbmMask = mask_bmp;
    ii.hbmColor = color_bmp;
    HICON icon = CreateIconIndirect(&ii);

    DeleteObject(color_bmp);
    DeleteObject(mask_bmp);
    return icon ? icon : LoadIconW(nullptr, IDI_APPLICATION);
}

std::string FormatDurationHms(int64_t elapsed_ms) {
    if (elapsed_ms < 0) elapsed_ms = 0;
    const int64_t total_sec = elapsed_ms / 1000;
    const int64_t h = total_sec / 3600;
    const int64_t m = (total_sec % 3600) / 60;
    const int64_t s = total_sec % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld",
                  static_cast<long long>(h),
                  static_cast<long long>(m),
                  static_cast<long long>(s));
    return std::string(buf);
}

} // namespace

struct TrayApp::Impl {
    Impl(RecordingOrchestrator* orch,
         std::filesystem::path cfg_path,
         ReloadConfigCallback reload_cb)
        : orchestrator(orch),
          config_path(std::move(cfg_path)),
          on_reload_config(std::move(reload_cb)) {}

    ~Impl() {
        if (icon_idle) DestroyIcon(icon_idle);
        if (icon_recording) DestroyIcon(icon_recording);
        if (icon_paused) DestroyIcon(icon_paused);
    }

    void AddTrayIcon() {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
        nid.uCallbackMessage = kTrayCallbackMsg;
        nid.hIcon = icon_idle;
        wcsncpy_s(nid.szTip, L"CallTap — 待机监控中", _TRUNCATE);
        Shell_NotifyIconW(NIM_ADD, &nid);

        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        UpdateTrayVisuals();
    }

    void RemoveTrayIcon() {
        if (!hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        Shell_NotifyIconW(NIM_DELETE, &nid);
    }

    void UpdateTrayVisuals() {
        if (!hwnd || !orchestrator) return;
        const OrchestratorStatus st = orchestrator->GetStatus();
        const int64_t now_ms = QpcNowMs();

        HICON icon = icon_idle;
        std::string tip;

        if (!st.active_recordings.empty()) {
            icon = icon_recording;
            const auto& first = st.active_recordings.front();
            const std::string dur = FormatDurationHms(now_ms - first.started_ms);
            if (st.active_recordings.size() == 1) {
                tip = "CallTap — 正在录制: " + first.display_name + " (" + dur + ")";
                if (first.in_grace_period) {
                    tip += " [等待结束]";
                }
            } else {
                tip = "CallTap — 正在并发录制 " + std::to_string(st.active_recordings.size()) +
                      " 路通话 (" + first.display_name + " " + dur + ")";
            }
        } else if (st.paused) {
            icon = icon_paused;
            tip = "CallTap — 已暂停自动触发";
        } else {
            icon = icon_idle;
            tip = "CallTap — 待机监控中 (" + std::to_string(st.monitored_target_count) + " 个目标程序)";
            if (st.pending_post_jobs > 0) {
                tip += " [FLAC 编码中]";
            }
        }

        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_ICON | NIF_TIP;
        nid.hIcon = icon;
        const std::wstring wtip = Utf8ToWide(tip);
        wcsncpy_s(nid.szTip, wtip.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void ShowBalloonNow(const BalloonPayload& p) {
        if (!hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = hwnd;
        nid.uID = kTrayIconId;
        nid.uFlags = NIF_INFO;
        nid.dwInfoFlags = p.is_warning ? NIIF_WARNING : NIIF_INFO;
        const std::wstring wtitle = Utf8ToWide(p.title);
        const std::wstring wmsg = Utf8ToWide(p.message);
        wcsncpy_s(nid.szInfoTitle, wtitle.c_str(), _TRUNCATE);
        wcsncpy_s(nid.szInfo, wmsg.c_str(), _TRUNCATE);
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    void ShowContextMenu() {
        if (!hwnd || !orchestrator) return;

        const OrchestratorStatus st = orchestrator->GetStatus();
        const int64_t now_ms = QpcNowMs();

        HMENU menu = CreatePopupMenu();
        if (!menu) return;

        // Status header (disabled info item)
        std::string status_line;
        if (!st.active_recordings.empty()) {
            const auto& first = st.active_recordings.front();
            status_line = "● 正在录制: " + first.display_name + " (" +
                          FormatDurationHms(now_ms - first.started_ms) + ")";
            if (st.active_recordings.size() > 1) {
                status_line += " 等 " + std::to_string(st.active_recordings.size()) + " 路";
            }
        } else if (st.paused) {
            status_line = "❚❚ 已暂停自动触发";
        } else {
            status_line = "○ 待机监控中 (" + std::to_string(st.monitored_target_count) + " 个白名单程序)";
        }
        AppendMenuW(menu, MF_STRING | MF_DISABLED | MF_GRAYED, 0, Utf8ToWide(status_line).c_str());
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        // Active recordings stop controls
        menu_active_ids.clear();
        if (!st.active_recordings.empty()) {
            if (st.active_recordings.size() == 1) {
                menu_active_ids.push_back(st.active_recordings[0].recording_id);
                const std::wstring lbl = Utf8ToWide("停止录制 (" + st.active_recordings[0].display_name + ")");
                AppendMenuW(menu, MF_STRING, kCmdStopSessionBase, lbl.c_str());
            } else {
                HMENU stop_sub = CreatePopupMenu();
                for (size_t i = 0; i < st.active_recordings.size() && i < 32; ++i) {
                    menu_active_ids.push_back(st.active_recordings[i].recording_id);
                    const std::wstring lbl = Utf8ToWide(
                        st.active_recordings[i].display_name + " (PID " +
                        std::to_string(st.active_recordings[i].root_pid) + ")");
                    AppendMenuW(stop_sub, MF_STRING, kCmdStopSessionBase + static_cast<UINT>(i), lbl.c_str());
                }
                AppendMenuW(stop_sub, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(stop_sub, MF_STRING, kCmdStopAll, L"全部停止");
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(stop_sub), L"停止活跃录制");
            }
        }

        // Manual start submenu listing running windowed processes
        menu_manual_procs = ProcessInspector::EnumerateWindowedProcesses();
        HMENU manual_sub = CreatePopupMenu();
        if (menu_manual_procs.empty()) {
            AppendMenuW(manual_sub, MF_STRING | MF_DISABLED | MF_GRAYED, 0, L"(未检测到可选窗口程序)");
        } else {
            const size_t limit = std::min<size_t>(menu_manual_procs.size(), 25);
            for (size_t i = 0; i < limit; ++i) {
                const auto& p = menu_manual_procs[i];
                std::string label = p.exe_name;
                if (!p.window_title.empty()) {
                    std::string short_title = p.window_title;
                    if (short_title.size() > 36) {
                        short_title.resize(33);
                        short_title += "...";
                    }
                    label += " — " + short_title;
                }
                AppendMenuW(manual_sub, MF_STRING, kCmdManualStartBase + static_cast<UINT>(i),
                            Utf8ToWide(label).c_str());
            }
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(manual_sub), L"手动录制指定程序");

        AppendMenuW(menu, MF_STRING | (st.paused ? MF_CHECKED : MF_UNCHECKED),
                    kCmdPauseToggle, L"暂停自动触发");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        AppendMenuW(menu, MF_STRING, kCmdOpenRecordings, L"打开录音目录");
        AppendMenuW(menu, MF_STRING, kCmdEditConfig, L"编辑配置 (CallTap.toml)");
        AppendMenuW(menu, MF_STRING, kCmdReloadConfig, L"重载配置");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

        const bool autostart = TrayApp::IsAutoStartEnabled();
        AppendMenuW(menu, MF_STRING | (autostart ? MF_CHECKED : MF_UNCHECKED),
                    kCmdAutoStartToggle, L"开机自动启动");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kCmdExit, L"退出 CallTap");

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_BOTTOMALIGN | TPM_LEFTALIGN,
                       pt.x, pt.y, 0, hwnd, nullptr);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);
    }

    void HandleCommand(UINT cmd) {
        if (cmd == kCmdPauseToggle) {
            orchestrator->SetPaused(!orchestrator->IsPaused());
            UpdateTrayVisuals();
            return;
        }
        if (cmd == kCmdOpenRecordings) {
            const auto dir = orchestrator->RecordingsDirectory();
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            ShellExecuteW(hwnd, L"open", dir.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        if (cmd == kCmdEditConfig) {
            ShellExecuteW(hwnd, L"open", config_path.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            return;
        }
        if (cmd == kCmdReloadConfig) {
            std::string err;
            if (on_reload_config && on_reload_config(&err)) {
                ShowBalloonNow({"CallTap", "配置文件 CallTap.toml 已重新加载生效。", false});
            } else {
                ShowBalloonNow({"CallTap — 配置错误", err.empty() ? "重载配置失败" : err, true});
            }
            UpdateTrayVisuals();
            return;
        }
        if (cmd == kCmdAutoStartToggle) {
            const bool next = !TrayApp::IsAutoStartEnabled();
            if (!TrayApp::SetAutoStartEnabled(next)) {
                ShowBalloonNow({"CallTap", "写入开机自启注册表失败。", true});
            }
            return;
        }
        if (cmd == kCmdStopAll) {
            orchestrator->StopAllRecordings();
            UpdateTrayVisuals();
            return;
        }
        if (cmd == kCmdExit) {
            DestroyWindow(hwnd);
            return;
        }
        if (cmd >= kCmdStopSessionBase && cmd < kCmdStopSessionBase + 32) {
            const size_t idx = cmd - kCmdStopSessionBase;
            if (idx < menu_active_ids.size()) {
                orchestrator->StopRecording(menu_active_ids[idx]);
                UpdateTrayVisuals();
            }
            return;
        }
        if (cmd >= kCmdManualStartBase && cmd < kCmdManualStartBase + 64) {
            const size_t idx = cmd - kCmdManualStartBase;
            if (idx < menu_manual_procs.size()) {
                const auto& p = menu_manual_procs[idx];
                std::string disp = p.exe_name;
                const std::string low = ToLowerAscii(disp);
                if (low.size() > 4 && low.ends_with(".exe")) {
                    disp.resize(disp.size() - 4);
                }
                orchestrator->StartManualRecording(p.pid, p.exe_name, disp);
                UpdateTrayVisuals();
            }
            return;
        }
    }

    static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
        auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (msg == WM_NCCREATE) {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
            self = static_cast<Impl*>(cs->lpCreateParams);
            SetWindowLongPtrW(h, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            return DefWindowProcW(h, msg, wp, lp);
        }
        if (!self) {
            return DefWindowProcW(h, msg, wp, lp);
        }

        if (self->taskbar_created_msg != 0 && msg == self->taskbar_created_msg) {
            self->AddTrayIcon();
            return 0;
        }

        switch (msg) {
            case kTrayCallbackMsg: {
                const UINT ev = LOWORD(lp);
                if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
                    self->ShowContextMenu();
                } else if (ev == WM_LBUTTONDBLCLK) {
                    self->HandleCommand(kCmdOpenRecordings);
                }
                return 0;
            }
            case WM_COMMAND:
                self->HandleCommand(LOWORD(wp));
                return 0;
            case WM_TIMER:
                if (wp == kStatusTimerId) {
                    self->UpdateTrayVisuals();
                }
                return 0;
            case kRefreshStatusMsg:
                self->UpdateTrayVisuals();
                return 0;
            case kBalloonMsg: {
                std::queue<BalloonPayload> local;
                {
                    std::lock_guard<std::mutex> lk(self->balloon_mtx);
                    std::swap(local, self->balloons);
                }
                while (!local.empty()) {
                    self->ShowBalloonNow(local.front());
                    local.pop();
                }
                return 0;
            }
            case WM_QUERYENDSESSION:
                return TRUE;
            case WM_ENDSESSION:
                if (wp == TRUE) {
                    ShutdownBlockReasonCreate(h, L"CallTap is finalizing active call recordings...");
                    LogInfo("TrayApp", "Windows session ending; finalizing active recordings");
                    self->orchestrator->Stop();
                    ShutdownBlockReasonDestroy(h);
                }
                return 0;
            case WM_DESTROY:
                KillTimer(h, kStatusTimerId);
                self->RemoveTrayIcon();
                PostQuitMessage(0);
                return 0;
            default:
                return DefWindowProcW(h, msg, wp, lp);
        }
    }

    RecordingOrchestrator* orchestrator = nullptr;
    std::filesystem::path config_path;
    ReloadConfigCallback on_reload_config;

    HWND hwnd = nullptr;
    UINT taskbar_created_msg = 0;
    HICON icon_idle = nullptr;
    HICON icon_recording = nullptr;
    HICON icon_paused = nullptr;

    std::vector<uint64_t> menu_active_ids;
    std::vector<RunningProcessInfo> menu_manual_procs;

    std::mutex balloon_mtx;
    std::queue<BalloonPayload> balloons;
};

TrayApp::TrayApp(RecordingOrchestrator* orchestrator,
                 std::filesystem::path config_path,
                 ReloadConfigCallback on_reload_config)
    : impl_(std::make_unique<Impl>(orchestrator, std::move(config_path), std::move(on_reload_config))) {}

TrayApp::~TrayApp() = default;

int TrayApp::Run() {
    HINSTANCE hinst = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &Impl::WndProc;
    wc.hInstance = hinst;
    wc.lpszClassName = kWindowClassName;
    RegisterClassExW(&wc);

    impl_->icon_idle = CreateStatusTrayIcon(IconVisualState::Idle);
    impl_->icon_recording = CreateStatusTrayIcon(IconVisualState::Recording);
    impl_->icon_paused = CreateStatusTrayIcon(IconVisualState::Paused);
    impl_->taskbar_created_msg = RegisterWindowMessageW(L"TaskbarCreated");

    impl_->hwnd = CreateWindowExW(
        0, kWindowClassName, L"CallTap", WS_OVERLAPPED,
        0, 0, 0, 0, nullptr, nullptr, hinst, impl_.get());
    if (!impl_->hwnd) {
        LogError("TrayApp", "CreateWindowExW failed");
        return 1;
    }

    impl_->AddTrayIcon();
    SetTimer(impl_->hwnd, kStatusTimerId, 1000, nullptr);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return static_cast<int>(msg.wParam);
}

void TrayApp::PostRefreshStatus() {
    if (impl_ && impl_->hwnd) {
        PostMessageW(impl_->hwnd, kRefreshStatusMsg, 0, 0);
    }
}

void TrayApp::PostShowBalloon(const std::string& title, const std::string& message, bool is_warning) {
    if (!impl_ || !impl_->hwnd) return;
    {
        std::lock_guard<std::mutex> lk(impl_->balloon_mtx);
        impl_->balloons.push(BalloonPayload{title, message, is_warning});
    }
    PostMessageW(impl_->hwnd, kBalloonMsg, 0, 0);
}

bool TrayApp::IsAutoStartEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
        return false;
    }
    DWORD type = 0;
    DWORD size = 0;
    const LONG rc = RegQueryValueExW(key, kRunValueName, nullptr, &type, nullptr, &size);
    RegCloseKey(key);
    return (rc == ERROR_SUCCESS) && (type == REG_SZ || type == REG_EXPAND_SZ) && (size > sizeof(wchar_t));
}

bool TrayApp::SetAutoStartEnabled(bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) !=
        ERROR_SUCCESS) {
        return false;
    }

    LONG rc = ERROR_SUCCESS;
    if (enable) {
        wchar_t exe_path[MAX_PATH * 4]{};
        const DWORD len = GetModuleFileNameW(nullptr, exe_path, static_cast<DWORD>(std::size(exe_path)));
        if (len == 0) {
            RegCloseKey(key);
            return false;
        }
        const std::wstring quoted = L"\"" + std::wstring(exe_path, len) + L"\"";
        rc = RegSetValueExW(key, kRunValueName, 0, REG_SZ,
                            reinterpret_cast<const BYTE*>(quoted.c_str()),
                            static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    } else {
        rc = RegDeleteValueW(key, kRunValueName);
        if (rc == ERROR_FILE_NOT_FOUND) {
            rc = ERROR_SUCCESS;
        }
    }

    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

} // namespace calltap::win

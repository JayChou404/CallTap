#include "core/logger.hpp"
#include "core/toml_parser.hpp"
#include "win/com_helpers.hpp"
#include "win/recording_orchestrator.hpp"
#include "win/session_monitor.hpp"
#include "win/tray_app.hpp"

#include <shellapi.h>
#include <shlobj.h>

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

std::filesystem::path GetExecutableDirectory() {
    wchar_t buf[MAX_PATH * 4]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(std::wstring(buf, len)).parent_path();
}

bool IsDirectoryWritable(const std::filesystem::path& dir) {
    const auto probe = dir / L".calltap_write_probe.tmp";
    std::ofstream f(probe, std::ios::binary | std::ios::trunc);
    if (!f.is_open()) {
        return false;
    }
    f.close();
    std::error_code ec;
    std::filesystem::remove(probe, ec);
    return true;
}

std::filesystem::path GetLocalAppDataCallTapDir() {
    PWSTR path_raw = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path_raw)) && path_raw) {
        std::filesystem::path p(path_raw);
        CoTaskMemFree(path_raw);
        return p / L"CallTap";
    }
    return GetExecutableDirectory();
}

void AttachConsoleForCli() {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        AllocConsole();
    }
    FILE* dummy = nullptr;
    freopen_s(&dummy, "CONOUT$", "w", stdout);
    freopen_s(&dummy, "CONOUT$", "w", stderr);
    SetConsoleOutputCP(CP_UTF8);
}

} // namespace

int WINAPI wWinMain(HINSTANCE /*hInstance*/, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool cli_list_devices = false;
    bool cli_recover_only = false;
    std::filesystem::path custom_config_path;

    for (int i = 1; i < argc; ++i) {
        const std::wstring arg = argv[i];
        if (arg == L"--list-devices") {
            cli_list_devices = true;
        } else if (arg == L"--recover-only") {
            cli_recover_only = true;
        } else if (arg == L"--config" && (i + 1) < argc) {
            custom_config_path = std::filesystem::path(argv[++i]);
        }
    }
    if (argv) {
        LocalFree(argv);
    }

    if (cli_list_devices) {
        AttachConsoleForCli();
        const auto devices = calltap::win::SessionMonitor::EnumerateCaptureEndpoints();
        std::cout << "Active Windows Capture (Microphone) Endpoints (" << devices.size() << "):\n\n";
        for (const auto& d : devices) {
            std::cout << "  Name: " << d.friendly_name;
            if (d.is_default_comms) std::cout << " [Default Communications]";
            if (d.is_default_console) std::cout << " [Default Console]";
            std::cout << "\n  ID:   " << d.id << "\n\n";
        }
        return 0;
    }

    // Portable-first config & base directory resolution:
    // Prefer directory next to CallTap.exe; fall back to %LOCALAPPDATA%\CallTap if read-only (e.g. Program Files).
    std::filesystem::path base_dir = GetExecutableDirectory();
    if (custom_config_path.empty() && !IsDirectoryWritable(base_dir)) {
        base_dir = GetLocalAppDataCallTapDir();
        std::error_code ec;
        std::filesystem::create_directories(base_dir, ec);
    }

    const std::filesystem::path config_path =
        custom_config_path.empty() ? (base_dir / L"CallTap.toml") : custom_config_path;
    if (!custom_config_path.empty() && custom_config_path.has_parent_path()) {
        base_dir = custom_config_path.parent_path();
    }

    std::string cfg_err;
    if (!calltap::WriteDefaultConfigIfMissing(config_path, &cfg_err)) {
        MessageBoxW(nullptr, calltap::win::Utf8ToWide("无法创建默认配置文件: " + cfg_err).c_str(),
                    L"CallTap 启动错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    auto parsed = calltap::LoadAppConfigFile(config_path);
    if (!parsed.ok) {
        MessageBoxW(nullptr,
                    calltap::win::Utf8ToWide("CallTap.toml 解析失败:\n" + parsed.error).c_str(),
                    L"CallTap 配置错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    calltap::Logger::Instance().Configure(base_dir / L"CallTap.log", parsed.config.log_level);
    calltap::LogInfo("Main", "CallTap v1.0.0 starting; config=" + calltap::PathToUtf8(config_path));

    if (cli_recover_only) {
        calltap::win::RecordingOrchestrator orchestrator(base_dir, parsed.config);
        orchestrator.Start(nullptr, nullptr);
        orchestrator.Stop();
        return 0;
    }

    // Enforce single instance per interactive user session
    calltap::win::UniqueHandle single_mutex(CreateMutexW(nullptr, TRUE, L"Local\\CallTap_SingleInstance_Mutex"));
    if (!single_mutex || GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"CallTap 已在系统托盘运行中。", L"CallTap", MB_OK | MB_ICONINFORMATION);
        return 0;
    }

    // Sync Windows HKCU Run registry if auto_start was explicitly enabled in CallTap.toml
    if (parsed.config.auto_start && !calltap::win::TrayApp::IsAutoStartEnabled()) {
        calltap::win::TrayApp::SetAutoStartEnabled(true);
    }

    calltap::win::ScopedComInit sta_com(COINIT_APARTMENTTHREADED);
    calltap::win::RecordingOrchestrator orchestrator(base_dir, parsed.config);

    calltap::win::TrayApp tray(
        &orchestrator,
        config_path,
        [&](std::string* err_out) -> bool {
            auto reloaded = calltap::LoadAppConfigFile(config_path);
            if (!reloaded.ok) {
                if (err_out) *err_out = reloaded.error;
                return false;
            }
            return orchestrator.ReloadConfig(reloaded.config);
        });

    orchestrator.Start(
        [&]() { tray.PostRefreshStatus(); },
        [&](const std::string& title, const std::string& msg, bool is_warn) {
            tray.PostShowBalloon(title, msg, is_warn);
        });

    const int exit_code = tray.Run();

    orchestrator.Stop();
    calltap::LogInfo("Main", "CallTap exited cleanly");
    return exit_code;
}

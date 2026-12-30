#pragma once

#include "core/types.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace calltap::win {

struct ProcessMatchResult {
    bool matched = false;
    uint32_t root_pid = 0;   // Highest whitelisted ancestor PID (target for Process Loopback Tree)
    std::string root_exe;    // Executable basename of root_pid (e.g. "CiscoJabber.exe")
    std::string session_exe; // Executable basename of the direct session PID
};

struct RunningProcessInfo {
    uint32_t pid = 0;
    uint32_t parent_pid = 0;
    std::string exe_name;
    std::string window_title;
};

// Inspects Windows process trees (CreateToolhelp32Snapshot + QueryFullProcessImageNameW)
// to resolve child audio-worker PIDs back to their root whitelisted application PID,
// and retrieves visible main window titles for AI call metadata.
class ProcessInspector {
public:
    // Resolve `session_pid` by walking up the parent process chain until finding the highest
    // ancestor matching `is_whitelisted_exe`.
    static ProcessMatchResult ResolveWhitelistedRoot(
        uint32_t session_pid,
        const std::function<bool(const std::string&)>& is_whitelisted_exe);

    // Get executable basename (UTF-8) for a PID, e.g. "Zoom.exe".
    static std::string GetProcessBasename(uint32_t pid);

    // Find the best visible top-level window title owned by `root_pid` or its descendants.
    static std::string GetBestWindowTitleForProcessTree(uint32_t root_pid,
                                                        const std::vector<uint32_t>& extra_pids = {});

    // Enumerate user processes that have visible top-level windows (for Tray manual recording menu).
    static std::vector<RunningProcessInfo> EnumerateWindowedProcesses();
};

} // namespace calltap::win

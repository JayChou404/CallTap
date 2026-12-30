#include "win/process_inspector.hpp"
#include "win/com_helpers.hpp"

#include <tlhelp32.h>

#include <algorithm>
#include <set>
#include <unordered_map>

namespace calltap::win {
namespace {

struct SnapEntry {
    uint32_t parent_pid = 0;
    std::string exe_name;
};

std::unordered_map<uint32_t, SnapEntry> SnapshotProcessTable() {
    std::unordered_map<uint32_t, SnapEntry> table;
    UniqueHandle snap(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snap) {
        return table;
    }

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap.Get(), &pe)) {
        do {
            SnapEntry entry;
            entry.parent_pid = pe.th32ParentProcessID;
            entry.exe_name = WideToUtf8(pe.szExeFile);
            table.emplace(pe.th32ProcessID, std::move(entry));
        } while (Process32NextW(snap.Get(), &pe));
    }
    return table;
}

std::string QueryBasenameFromHandle(uint32_t pid) {
    UniqueHandle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!proc) {
        return {};
    }
    wchar_t buf[1024];
    DWORD len = static_cast<DWORD>(std::size(buf));
    if (!QueryFullProcessImageNameW(proc.Get(), 0, buf, &len) || len == 0) {
        return {};
    }
    std::wstring_view full(buf, len);
    const size_t slash = full.find_last_of(L"\\/");
    if (slash != std::wstring_view::npos) {
        full.remove_prefix(slash + 1);
    }
    return WideToUtf8(full);
}

struct WindowTitleQuery {
    std::set<uint32_t> target_pids;
    std::string best_title;
    int best_score = -1;
};

BOOL CALLBACK EnumWindowsForTitleProc(HWND hwnd, LPARAM lparam) {
    auto* q = reinterpret_cast<WindowTitleQuery*>(lparam);
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid == 0 || q->target_pids.find(pid) == q->target_pids.end()) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }

    const int text_len = GetWindowTextLengthW(hwnd);
    if (text_len <= 0) {
        return TRUE;
    }
    std::wstring wtitle(static_cast<size_t>(text_len) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, wtitle.data(), text_len + 1);
    if (copied <= 0) {
        return TRUE;
    }
    wtitle.resize(static_cast<size_t>(copied));

    // Score unowned visible top-level windows with longer descriptive titles higher
    int score = std::min(copied, 120);
    if (GetWindow(hwnd, GW_OWNER) == nullptr) {
        score += 100;
    }
    if (score > q->best_score) {
        q->best_score = score;
        q->best_title = WideToUtf8(wtitle);
    }
    return TRUE;
}

} // namespace

std::string ProcessInspector::GetProcessBasename(uint32_t pid) {
    if (pid == 0) {
        return {};
    }
    std::string name = QueryBasenameFromHandle(pid);
    if (!name.empty()) {
        return name;
    }
    auto table = SnapshotProcessTable();
    auto it = table.find(pid);
    return (it != table.end()) ? it->second.exe_name : std::string{};
}

ProcessMatchResult ProcessInspector::ResolveWhitelistedRoot(
    uint32_t session_pid,
    const std::function<bool(const std::string&)>& is_whitelisted_exe) {
    ProcessMatchResult res;
    if (session_pid == 0) {
        return res;
    }

    const auto table = SnapshotProcessTable();

    auto get_name = [&](uint32_t pid) -> std::string {
        auto it = table.find(pid);
        if (it != table.end() && !it->second.exe_name.empty()) {
            return it->second.exe_name;
        }
        return QueryBasenameFromHandle(pid);
    };

    res.session_exe = get_name(session_pid);

    // Walk up the ancestor chain (max depth 16, cycle-protected) and pick the HIGHEST
    // whitelisted ancestor so PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE covers
    // the entire multi-process application (e.g. Electron / VoIP media worker subtrees).
    std::set<uint32_t> visited;
    uint32_t curr = session_pid;
    for (int depth = 0; depth < 16 && curr != 0; ++depth) {
        if (!visited.insert(curr).second) {
            break;
        }
        const std::string exe = get_name(curr);
        if (!exe.empty() && is_whitelisted_exe(exe)) {
            res.matched = true;
            res.root_pid = curr;
            res.root_exe = exe;
        }
        auto it = table.find(curr);
        if (it == table.end() || it->second.parent_pid == 0 || it->second.parent_pid == curr) {
            break;
        }
        // Stop ascending past OS shell/service roots
        const uint32_t parent = it->second.parent_pid;
        auto pit = table.find(parent);
        if (pit != table.end()) {
            const std::string plow = ToLowerAscii(pit->second.exe_name);
            if (plow == "explorer.exe" || plow == "services.exe" || plow == "svchost.exe" ||
                plow == "wininit.exe" || plow == "system") {
                break;
            }
        }
        curr = parent;
    }

    return res;
}

std::string ProcessInspector::GetBestWindowTitleForProcessTree(
    uint32_t root_pid,
    const std::vector<uint32_t>& extra_pids) {
    WindowTitleQuery q;
    if (root_pid != 0) {
        q.target_pids.insert(root_pid);
    }
    for (uint32_t p : extra_pids) {
        if (p != 0) {
            q.target_pids.insert(p);
        }
    }

    // Include direct/indirect child processes of root_pid
    if (root_pid != 0) {
        const auto table = SnapshotProcessTable();
        bool changed = true;
        for (int pass = 0; pass < 4 && changed; ++pass) {
            changed = false;
            for (const auto& [pid, entry] : table) {
                if (q.target_pids.count(entry.parent_pid) && q.target_pids.insert(pid).second) {
                    changed = true;
                }
            }
        }
    }

    if (q.target_pids.empty()) {
        return {};
    }

    EnumWindows(EnumWindowsForTitleProc, reinterpret_cast<LPARAM>(&q));
    return q.best_title;
}

std::vector<RunningProcessInfo> ProcessInspector::EnumerateWindowedProcesses() {
    const auto table = SnapshotProcessTable();
    const DWORD self_pid = GetCurrentProcessId();

    struct Collector {
        DWORD self_pid;
        std::unordered_map<uint32_t, std::string> best_title;
    } col{self_pid, {}};

    EnumWindows(
        [](HWND hwnd, LPARAM lparam) -> BOOL {
            auto* c = reinterpret_cast<Collector*>(lparam);
            if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid == 0 || pid == c->self_pid) {
                return TRUE;
            }
            const int len = GetWindowTextLengthW(hwnd);
            if (len <= 0) {
                return TRUE;
            }
            std::wstring wt(static_cast<size_t>(len) + 1, L'\0');
            const int got = GetWindowTextW(hwnd, wt.data(), len + 1);
            if (got <= 0) {
                return TRUE;
            }
            wt.resize(static_cast<size_t>(got));
            std::string utf8 = WideToUtf8(wt);
            auto it = c->best_title.find(pid);
            if (it == c->best_title.end() || utf8.size() > it->second.size()) {
                c->best_title[pid] = std::move(utf8);
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&col));

    std::vector<RunningProcessInfo> list;
    list.reserve(col.best_title.size());
    for (auto& [pid, title] : col.best_title) {
        auto it = table.find(pid);
        if (it == table.end()) {
            continue;
        }
        const std::string low = ToLowerAscii(it->second.exe_name);
        if (low == "explorer.exe" || low == "textinputhost.exe" ||
            low == "applicationframehost.exe" || low == "shellexperiencehost.exe") {
            continue;
        }
        RunningProcessInfo info;
        info.pid = pid;
        info.parent_pid = it->second.parent_pid;
        info.exe_name = it->second.exe_name;
        info.window_title = std::move(title);
        list.push_back(std::move(info));
    }

    std::sort(list.begin(), list.end(), [](const RunningProcessInfo& a, const RunningProcessInfo& b) {
        return ToLowerAscii(a.exe_name) < ToLowerAscii(b.exe_name);
    });
    return list;
}

} // namespace calltap::win

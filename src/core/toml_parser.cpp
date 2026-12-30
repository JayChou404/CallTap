#include "core/toml_parser.hpp"

#include <charconv>
#include <cmath>
#include <fstream>
#include <sstream>
#include <variant>

namespace calltap {
namespace {

using TomlValue = std::variant<std::string, int64_t, double, bool>;

std::string_view Trim(std::string_view sv) {
    while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
        sv.remove_suffix(1);
    }
    return sv;
}

// Strip comments starting with '#' outside of single or double quotes.
std::string_view StripComment(std::string_view line) {
    bool in_double = false;
    bool in_single = false;
    bool escaped = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (in_double) {
            if (escaped) {
                escaped = false;
            } else if (c == '\\') {
                escaped = true;
            } else if (c == '"') {
                in_double = false;
            }
        } else if (in_single) {
            if (c == '\'') {
                in_single = false;
            }
        } else {
            if (c == '"') {
                in_double = true;
            } else if (c == '\'') {
                in_single = true;
            } else if (c == '#') {
                return line.substr(0, i);
            }
        }
    }
    return line;
}

bool ParseValue(std::string_view raw, TomlValue& out, std::string& err) {
    raw = Trim(raw);
    if (raw.empty()) {
        err = "empty value";
        return false;
    }

    // Double-quoted basic string
    if (raw.front() == '"') {
        if (raw.size() < 2 || raw.back() != '"') {
            err = "unterminated double-quoted string";
            return false;
        }
        std::string s;
        s.reserve(raw.size() - 2);
        for (size_t i = 1; i + 1 < raw.size(); ++i) {
            const char c = raw[i];
            if (c == '\\') {
                if (i + 2 >= raw.size()) {
                    err = "dangling escape in string";
                    return false;
                }
                const char next = raw[++i];
                switch (next) {
                    case '"':  s.push_back('"'); break;
                    case '\\': s.push_back('\\'); break;
                    case 'n':  s.push_back('\n'); break;
                    case 'r':  s.push_back('\r'); break;
                    case 't':  s.push_back('\t'); break;
                    default:
                        err = std::string("unsupported escape sequence \\") + next;
                        return false;
                }
            } else {
                s.push_back(c);
            }
        }
        out = std::move(s);
        return true;
    }

    // Single-quoted literal string (no escaping — ideal for Windows paths)
    if (raw.front() == '\'') {
        if (raw.size() < 2 || raw.back() != '\'') {
            err = "unterminated single-quoted literal string";
            return false;
        }
        out = std::string(raw.substr(1, raw.size() - 2));
        return true;
    }

    if (raw == "true") {
        out = true;
        return true;
    }
    if (raw == "false") {
        out = false;
        return true;
    }

    // Numeric (int or float; strip TOML digit separator '_')
    std::string cleaned;
    cleaned.reserve(raw.size());
    bool is_float = false;
    for (char c : raw) {
        if (c == '_') {
            continue;
        }
        if (c == '.' || c == 'e' || c == 'E') {
            is_float = true;
        }
        cleaned.push_back(c);
    }

    if (!is_float) {
        int64_t v = 0;
        auto [ptr, ec] = std::from_chars(cleaned.data(), cleaned.data() + cleaned.size(), v);
        if (ec == std::errc{} && ptr == cleaned.data() + cleaned.size()) {
            out = v;
            return true;
        }
    }

    char* end_ptr = nullptr;
    const double d = std::strtod(cleaned.c_str(), &end_ptr);
    if (end_ptr != nullptr && *end_ptr == '\0' && std::isfinite(d)) {
        out = d;
        return true;
    }

    err = "invalid value syntax: " + std::string(raw);
    return false;
}

bool GetDouble(const TomlValue& val, double& out) {
    if (const auto* d = std::get_if<double>(&val)) {
        out = *d;
        return true;
    }
    if (const auto* i = std::get_if<int64_t>(&val)) {
        out = static_cast<double>(*i);
        return true;
    }
    return false;
}

bool ParseTriggerMode(const std::string& s, TriggerMode& out) {
    const std::string low = ToLowerAscii(s);
    if (low == "capture") { out = TriggerMode::Capture; return true; }
    if (low == "render")  { out = TriggerMode::Render; return true; }
    if (low == "both")    { out = TriggerMode::Both; return true; }
    return false;
}

bool ParseLogLevel(const std::string& s, LogLevel& out) {
    const std::string low = ToLowerAscii(s);
    if (low == "debug") { out = LogLevel::Debug; return true; }
    if (low == "info")  { out = LogLevel::Info; return true; }
    if (low == "warn" || low == "warning") { out = LogLevel::Warn; return true; }
    if (low == "error") { out = LogLevel::Error; return true; }
    return false;
}

bool ParseMicProcessing(const std::string& s, MicProcessingMode& out) {
    const std::string low = ToLowerAscii(s);
    if (low == "raw")            { out = MicProcessingMode::Raw; return true; }
    if (low == "default")        { out = MicProcessingMode::Default; return true; }
    if (low == "communications") { out = MicProcessingMode::Communications; return true; }
    return false;
}

bool ParseFlacEncoder(const std::string& s, FlacEncoderMode& out) {
    const std::string low = ToLowerAscii(s);
    if (low == "builtin")  { out = FlacEncoderMode::Builtin; return true; }
    if (low == "external") { out = FlacEncoderMode::External; return true; }
    if (low == "none")     { out = FlacEncoderMode::None; return true; }
    return false;
}

std::string DeriveDisplayName(const std::string& exe) {
    const size_t slash = exe.find_last_of("\\/");
    std::string base = (slash == std::string::npos) ? exe : exe.substr(slash + 1);
    const std::string low = ToLowerAscii(base);
    if (low.size() > 4 && low.compare(low.size() - 4, 4, ".exe") == 0) {
        base.resize(base.size() - 4);
    }
    return base.empty() ? "UnknownApp" : base;
}

} // namespace

ConfigParseResult ParseAppConfigToml(std::string_view toml_text) {
    ConfigParseResult res;
    AppConfig& cfg = res.config;

    // Strip UTF-8 BOM if present (common on Windows editors)
    if (toml_text.size() >= 3 &&
        static_cast<unsigned char>(toml_text[0]) == 0xEF &&
        static_cast<unsigned char>(toml_text[1]) == 0xBB &&
        static_cast<unsigned char>(toml_text[2]) == 0xBF) {
        toml_text.remove_prefix(3);
    }

    std::string current_section;
    bool in_target_entry = false;
    size_t line_no = 0;

    size_t pos = 0;
    while (pos <= toml_text.size()) {
        size_t nl = toml_text.find('\n', pos);
        std::string_view raw_line = (nl == std::string_view::npos)
                                        ? toml_text.substr(pos)
                                        : toml_text.substr(pos, nl - pos);
        ++line_no;
        pos = (nl == std::string_view::npos) ? toml_text.size() + 1 : nl + 1;

        std::string_view line = Trim(StripComment(raw_line));
        if (line.empty()) {
            continue;
        }

        // [[array_of_tables]]
        if (line.size() >= 4 && line.substr(0, 2) == "[[" && line.substr(line.size() - 2) == "]]") {
            std::string_view sec = Trim(line.substr(2, line.size() - 4));
            if (sec == "targets") {
                current_section = "targets";
                in_target_entry = true;
                cfg.targets.emplace_back();
            } else {
                res.error = "Line " + std::to_string(line_no) + ": unknown array table [[" + std::string(sec) + "]]";
                return res;
            }
            continue;
        }

        // [table]
        if (line.size() >= 2 && line.front() == '[' && line.back() == ']') {
            current_section = std::string(Trim(line.substr(1, line.size() - 2)));
            in_target_entry = false;
            continue;
        }

        // key = value
        const size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            res.error = "Line " + std::to_string(line_no) + ": expected 'key = value'";
            return res;
        }
        const std::string key = std::string(Trim(line.substr(0, eq)));
        const std::string_view val_str = Trim(line.substr(eq + 1));

        TomlValue val;
        std::string val_err;
        if (!ParseValue(val_str, val, val_err)) {
            res.error = "Line " + std::to_string(line_no) + " (" + key + "): " + val_err;
            return res;
        }

        auto type_err = [&](const char* expected) -> ConfigParseResult {
            res.error = "Line " + std::to_string(line_no) + " (" + key + "): expected " + expected;
            return res;
        };

        if (current_section == "general") {
            if (key == "recordings_dir") {
                if (auto* s = std::get_if<std::string>(&val)) cfg.recordings_dir = *s;
                else return type_err("string");
            } else if (key == "log_level") {
                if (auto* s = std::get_if<std::string>(&val); s && ParseLogLevel(*s, cfg.log_level)) {}
                else return type_err("debug|info|warn|error");
            } else if (key == "auto_start") {
                if (auto* b = std::get_if<bool>(&val)) cfg.auto_start = *b;
                else return type_err("boolean");
            } else if (key == "low_disk_warn_gb") {
                if (auto* i = std::get_if<int64_t>(&val); i && *i >= 0 && *i <= 100000)
                    cfg.low_disk_warn_gb = static_cast<uint32_t>(*i);
                else return type_err("non-negative integer");
            } else if (key == "min_duration_sec") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 3600.0) cfg.min_duration_sec = d;
                else return type_err("number in [0, 3600]");
            } else if (key == "grace_period_sec") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 600.0) cfg.grace_period_sec = d;
                else return type_err("number in [0, 600]");
            }
        } else if (current_section == "audio") {
            if (key == "sample_rate") {
                if (auto* i = std::get_if<int64_t>(&val); i && (*i == 16000 || *i == 24000 || *i == 44100 || *i == 48000))
                    cfg.sample_rate = static_cast<uint32_t>(*i);
                else return type_err("16000|24000|44100|48000");
            } else if (key == "mic_processing") {
                if (auto* s = std::get_if<std::string>(&val); s && ParseMicProcessing(*s, cfg.mic_processing)) {}
                else return type_err("raw|default|communications");
            } else if (key == "mic_device_id") {
                if (auto* s = std::get_if<std::string>(&val)) cfg.mic_device_id = *s;
                else return type_err("string");
            } else if (key == "follow_target_mic") {
                if (auto* b = std::get_if<bool>(&val)) cfg.follow_target_mic = *b;
                else return type_err("boolean");
            }
        } else if (current_section == "output") {
            if (key == "flac_encoder") {
                if (auto* s = std::get_if<std::string>(&val); s && ParseFlacEncoder(*s, cfg.flac_encoder)) {}
                else return type_err("builtin|external|none");
            } else if (key == "external_flac_path") {
                if (auto* s = std::get_if<std::string>(&val)) cfg.external_flac_path = *s;
                else return type_err("string");
            } else if (key == "flac_compression_level") {
                if (auto* i = std::get_if<int64_t>(&val); i && *i >= 0 && *i <= 8)
                    cfg.flac_compression_level = static_cast<int>(*i);
                else return type_err("integer 0..8");
            } else if (key == "keep_wav") {
                if (auto* b = std::get_if<bool>(&val)) cfg.keep_wav = *b;
                else return type_err("boolean");
            } else if (key == "write_metadata_json") {
                if (auto* b = std::get_if<bool>(&val)) cfg.write_metadata_json = *b;
                else return type_err("boolean");
            } else if (key == "capture_window_title") {
                if (auto* b = std::get_if<bool>(&val)) cfg.capture_window_title = *b;
                else return type_err("boolean");
            }
        } else if (current_section == "hooks") {
            if (key == "post_record_command") {
                if (auto* s = std::get_if<std::string>(&val)) cfg.post_record_command = *s;
                else return type_err("string");
            }
        } else if (current_section == "targets" && in_target_entry && !cfg.targets.empty()) {
            TargetRule& target = cfg.targets.back();
            if (key == "exe") {
                if (auto* s = std::get_if<std::string>(&val)) target.exe = *s;
                else return type_err("string");
            } else if (key == "display_name") {
                if (auto* s = std::get_if<std::string>(&val)) target.display_name = *s;
                else return type_err("string");
            } else if (key == "trigger") {
                if (auto* s = std::get_if<std::string>(&val); s && ParseTriggerMode(*s, target.trigger)) {}
                else return type_err("capture|render|both");
            } else if (key == "min_duration_sec") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 3600.0) target.min_duration_sec = d;
                else return type_err("number in [0, 3600]");
            } else if (key == "grace_period_sec") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 600.0) target.grace_period_sec = d;
                else return type_err("number in [0, 600]");
            } else if (key == "render_onset_sec") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 60.0) target.render_onset_sec = d;
                else return type_err("number in [0, 60]");
            } else if (key == "render_rms_threshold") {
                double d = 0.0;
                if (GetDouble(val, d) && d >= 0.0 && d <= 1.0) target.render_rms_threshold = static_cast<float>(d);
                else return type_err("number in [0, 1]");
            }
        } else {
            res.error = "Line " + std::to_string(line_no) + ": unexpected key '" + key + "' outside known section";
            return res;
        }
    }

    // Validate target rules
    for (size_t i = 0; i < cfg.targets.size(); ++i) {
        if (cfg.targets[i].exe.empty()) {
            res.error = "[[targets]] entry #" + std::to_string(i + 1) + " is missing required field 'exe'";
            return res;
        }
        if (cfg.targets[i].display_name.empty()) {
            cfg.targets[i].display_name = DeriveDisplayName(cfg.targets[i].exe);
        }
    }

    res.ok = true;
    return res;
}

ConfigParseResult LoadAppConfigFile(const std::filesystem::path& path) {
    ConfigParseResult res;
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        res.error = "Unable to open config file: " + PathToUtf8(path);
        return res;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    return ParseAppConfigToml(ss.str());
}

std::string GenerateDefaultConfigToml() {
    return R"(# CallTap — Windows 11 系统级进程定向双声道自动通话录音器配置文件
# 修改后可在托盘菜单点击「重载配置 (Reload Config)」立即生效。
# Windows 路径建议使用单引号（字面量字符串，无需转义反斜杠），例如：'D:\CallRecordings'

[general]
recordings_dir = "recordings"       # 录音归档根目录（相对 CallTap.exe 或绝对路径，按 YYYY/YYYY-MM 自动分层）
log_level = "info"                  # debug | info | warn | error
auto_start = false                  # 是否随 Windows 登录自动启动（HKCU\...\Run）
low_disk_warn_gb = 5                # 磁盘剩余低于此 GB 时托盘弹窗告警（永不自动删除历史录音）
min_duration_sec = 3.0              # 短于该秒数的极短误触自动丢弃（设为 0 则全部保留）
grace_period_sec = 10.0             # 通话挂断后等待宽限期（秒），期间若重连则无缝合并为同一份录音

[audio]
sample_rate = 48000                 # 输出采样率（支持 16000 / 24000 / 44100 / 48000，默认 48000 Hz 16-bit 立体声）
mic_processing = "raw"              # raw（绕过系统音效纯原声，不支持时自动降级）| default | communications（启用系统通信 AEC/降噪）
mic_device_id = ""                  # 留空 = 自动跟随目标程序正在使用的麦克风，其次默认通信设备（运行 CallTap.exe --list-devices 可查 ID）
follow_target_mic = true            # 为 true 时优先录制目标通话程序实际打开的 eCapture 麦克风端点

[output]
flac_encoder = "builtin"            # builtin（零依赖内置无损 FLAC）| external（调用外部 flac.exe）| none（仅保留 WAV）
external_flac_path = "flac.exe"     # 仅当 flac_encoder = "external" 时生效
flac_compression_level = 5          # 0..8，默认 5（内置模式下控制 LPC 预测与 Rice 分区搜索深度）
keep_wav = false                    # 转为无损 FLAC 后是否同时保留原始 .wav 文件
write_metadata_json = true          # 输出同名 .json 元数据伴生文件（供后续 AI 转写与归档）
capture_window_title = true         # 元数据中记录目标程序主窗口标题（会议主题/联系人信息）

[hooks]
# 录音封口并生成 FLAC/JSON 后异步执行的命令，留空禁用。
# 可用占位符：{audio_path} {json_path} {app_name} {duration_sec}
post_record_command = ""

# ==============================================================================
# 目标通话/会议程序白名单（不区分大小写，自动涵盖其完整子进程树）
# trigger 说明：
#   "capture" (推荐默认) — 目标进程树激活麦克风采集会话时触发（彻底屏蔽来电铃声与消息提示音，软件静音不断录）
#   "render"             — 目标进程树持续渲染音频超过 render_onset_sec 秒时触发（适合纯旁听不开麦场景）
#   "both"               — 同时存在活跃麦克风与渲染会话时触发
# ==============================================================================

[[targets]]
exe = "CiscoJabber.exe"
display_name = "CiscoJabber"
trigger = "capture"

[[targets]]
exe = "3CXDesktopApp.exe"
display_name = "3CX"
trigger = "capture"

[[targets]]
exe = "Bria.exe"
display_name = "Bria"
trigger = "capture"

[[targets]]
exe = "Zoom.exe"
display_name = "Zoom"
trigger = "capture"

[[targets]]
exe = "ms-teams.exe"
display_name = "Teams"
trigger = "capture"

[[targets]]
exe = "wemeetapp.exe"
display_name = "TencentMeeting"
trigger = "capture"

[[targets]]
exe = "Feishu.exe"
display_name = "Feishu"
trigger = "capture"

[[targets]]
exe = "Lark.exe"
display_name = "Lark"
trigger = "capture"
)";
}

bool WriteDefaultConfigIfMissing(const std::filesystem::path& path, std::string* error_out) {
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        return true;
    }
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        if (error_out) {
            *error_out = "Cannot create default config file: " + PathToUtf8(path);
        }
        return false;
    }
    const std::string content = GenerateDefaultConfigToml();
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.flush();
    return out.good();
}

} // namespace calltap

# CallTap — Windows 11 系统级进程定向双声道自动通话录音器

**CallTap** 是一款面向 Windows 11（Build 22000+）的**零第三方依赖、纯现代 C++20 + Windows SDK** 系统级后台通话录音工具。专为办公场景打造，在后台以原生 Win32 托盘静默运行，自动捕获白名单 VoIP 软电话与会议软件的原始音频，为后续 AI 转写、说话人分离与会议纪要提供高保真、物理分离的双声道无损原音素材。

## 核心技术特性

- **进程级定向内录（零内核驱动 / 兼容企业安全策略）**：基于 Windows 11 原生 WASAPI Process Loopback (`ActivateAudioInterfaceAsync` + `VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK` + `PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE`)，直接从 `audiodg.exe` 精准捕获目标进程树音频流，彻底屏蔽音乐、浏览器视频与系统通知音，无需内核驱动签名或管理员权限。
- **双声道物理分离与 QPC 时钟漂移对齐**：
  - **左声道 (L)**：本地麦克风近端语音（优先锁定目标软件实际使用的 `eCapture` 端点，支持蓝牙 HFP 16kHz↔48kHz 及 USB 耳机热插拔无缝续录，支持 `RAW` 纯原声与 `Communications` 系统 AEC 模式）。
  - **右声道 (R)**：目标进程树定向内录远端语音。
  - **统一 QPC 时间轴 + PI 晶振漂移控制器**：使用 Kaiser 窗多相 Sinc 重采样器消除麦克风 ADC 与回环 DAC 之间的独立晶振漂移，长时间会议左右声道严格保持亚毫秒级对齐。
- **事件驱动自动触发与多路并发**：
  - 全端点监听 `IAudioSessionManager2` + 进程树父子溯源，默认以 `eCapture` 激活为主触发（彻底免疫来电响铃与聊天提示音误触，软件静音不断录），支持按进程覆写为 `render`（含 onset 防抖）或 `both`。
  - 支持多个白名单通话程序**独立并发录制**（单麦克风通过无锁 SPSC 环形缓冲扇出共享），空闲时自动释放麦克风句柄不点亮系统隐私红点。
  - 内置 10 秒挂断宽限期（中途重连自动合并）、极短误触自动丢弃（默认 < 3 秒）。
- **断电零丢数据 + 零依赖内置 RFC 9639 无损 FLAC**：
  - 录音中实时流式写入 48kHz / 16-bit 立体声 WAV（超过 4GB 自动原地零拷贝升级为 **RF64 / `ds64`**，每 2 秒刷头），异常断电或强杀后下次启动自动修复并转码。
  - 通话结束后后台采用内置零依赖 **RFC 9639 无损 FLAC 编码器**（固定阶数 LPC + 自适应 Rice + 立体声去相关 + CRC-8/16 + MD5）无损压缩，节省 ~60–75% 空间（亦可切换为外部 `flac.exe` 或纯 WAV）。
- **AI 友好的伴生元数据与后处理钩子**：每条录音同步原子输出同名 `.json`（含 UTC 起止时间、进程树 PID、窗口标题、声道映射、设备切换与时钟漂移统计、SHA-256），并支持配置 `post_record_command` 自动触发下游 AI 转写脚本。

---

## 快速上手

### 方式一：直接下载预编译产物（推荐）

从本仓库的 **GitHub Actions** 工作流产物下载 `CallTap-win64.zip`（单文件静态链接 `/MT`，无需安装 VC++ 运行库），解压后直接双击运行 `CallTap.exe`。

### 方式二：Windows 11 本地编译

前置条件：Windows 11 + Visual Studio 2022（或 MSVC Build Tools + Windows 11 SDK 10.0.22000+）+ CMake 3.22+。

```powershell
# 使用 Ninja + MSVC Developer Command Prompt (x64)
cmake --preset windows-release
cmake --build --preset windows-release
ctest --preset windows-release --output-on-failure

# 或生成 Visual Studio 2022 工程
cmake --preset windows-vs2022
cmake --build --preset windows-vs2022-release
```

编译产物位于 `build/windows-release/CallTap.exe`（零外部 DLL 依赖）。

### 命令行辅助选项

```powershell
CallTap.exe --list-devices             # 列出所有活动麦克风端点及设备 ID（用于 mic_device_id）
CallTap.exe --config D:\CallTap.toml   # 指定自定义配置文件路径
CallTap.exe --recover-only             # 仅扫描修复遗留的 *.wav.recording 并转码 FLAC 后退出
```

---

## 配置说明 (`CallTap.toml`)

首次运行会在 `CallTap.exe` 同目录（若不可写则回退至 `%LOCALAPPDATA%\CallTap\`）自动生成带完整注释的 `CallTap.toml`（参考 [config/CallTap.example.toml](config/CallTap.example.toml)）。

修改配置后，右键系统托盘图标点击 **「重载配置」** 即可热生效。

---

## 面向 AI 的双声道拆分示例（Whisper / FunASR / Gemini）

CallTap 产出的 `.flac` 文件采用严格的物理双声道分离：
- **左声道 (`ch 0`)** = 本地麦克风（“我”）
- **右声道 (`ch 1`)** = 目标程序内录（“对方 / 会议远端”）

使用 Python 拆轨送入 ASR 模型即可获得零混淆的说话人标注：

```python
import json, soundfile as sf

audio, sr = sf.read("recordings/2026/2026-12/20261230_171502_CiscoJabber.flac")
meta = json.load(open("recordings/2026/2026-12/20261230_171502_CiscoJabber.json", encoding="utf-8"))

local_me = audio[:, 0]       # 左声道：我
remote_others = audio[:, 1]  # 右声道：对方

sf.write("me_16k.wav", local_me, sr)         # 或重采样至 16kHz 喂给 Whisper / FunASR
sf.write("others_16k.wav", remote_others, sr)
```

---

## 项目结构

```text
CallTap/
├── CMakeLists.txt
├── CMakePresets.json
├── config/CallTap.example.toml
├── src/
│   ├── core/                      # 跨平台纯 C++20 零依赖核心库 (calltap_core)
│   │   ├── spsc_ring.hpp          # 无锁 SPSC 环形缓冲
│   │   ├── resampler.{hpp,cpp}    # Kaiser 窗 Sinc 重采样 + QPC PI 时钟漂移对齐器
│   │   ├── wav_rf64.{hpp,cpp}     # 流式 RF64 WAV 写入器 + 断电崩溃修复器
│   │   ├── flac_encoder.{hpp,cpp} # 零依赖 RFC 9639 无损 FLAC 编码器
│   │   ├── trigger_engine.*       # 多路并发自动触发状态机
│   │   ├── toml_parser.*          # 轻量 TOML 配置解析器
│   │   ├── json_writer.*          # RFC 8259 原子 JSON 元数据写入器
│   │   ├── archive_planner.*      # 年月归档路径、UUID v4 与 Hook 展开
│   │   ├── hash.*                 # 流式 SHA-256 & MD5
│   │   └── logger.*               # 线程安全滚动日志器
│   └── win/                       # Windows 11 原生 WASAPI / Win32 层 (calltap_win)
│       ├── process_loopback.*     # VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK 进程树内录
│       ├── mic_capture.*          # 共享麦克风采集 + SPSC 扇出 + HFP/USB 热插拔恢复
│       ├── session_monitor.*      # 全端点 IAudioSessionManager2 + IMMNotificationClient
│       ├── process_inspector.*    # 进程树父子溯源 + 窗口标题抓取
│       ├── recording_orchestrator.* # 并发会话调度 + 崩溃自愈 + 后台 FLAC/JSON/Hook
│       ├── tray_app.*             # 原生 Win32 托盘 UI + 开机自启 + WM_ENDSESSION
│       ├── main_win.cpp           # wWinMain 入口
│       └── CallTap.{rc,manifest}  # PerMonitorV2 DPI + UTF-8 清单与版本资源
└── tests/test_main.cpp            # 核心层自动化单元测试套件
```

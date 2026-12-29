# Wingpin

**Wingpin（WPin）** 是面向 **macOS（Apple Silicon，macOS 14 及以上）** 与 **Windows x64** 的原生桌面助手，不再仅面向 Apple Silicon Mac。输入任务、按住快捷键说话，或从 MCP 客户端发出指令。你选择共享的应用或显示器，Wingpin 观察当前画面、执行动作，再用新画面核对结果。

- **Windows x64（安装包 · `1.3.25`）**：**[下载 Setup EXE（7.0 MB）](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-Setup-x64.exe)**　[SHA-256 校验文件](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-Setup-x64.exe.sha256)　[发行说明](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.25)　[Windows 源码分支](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23)
- **macOS（Apple Silicon · `1.3.25` / 构建 29）**：**[下载 DMG（22.9 MB）](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-macOS-arm64.dmg)**　[SHA-256 校验文件](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-macOS-arm64.dmg.sha256)　[发行说明](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.25)

macOS 端采用 Swift 原生客户端、自研 C++20 后端与 WebRTC 实时视觉通道；Windows x64 端采用自研 `WPinGfx`、Win32/UIA 原生客户端、WebRTC 与同一套 C++20 后端。两端运行时均无需 Python。

<p align="center">
  <picture>
    <source media="(prefers-color-scheme: light)" srcset="docs/images/glass-light.png">
    <img src="docs/images/glass-dark.png" width="540" alt="Wingpin 任务浮窗，按回车发送，按 Shift 加回车换行">
  </picture>
</p>

## 这一版有什么变化（`1.3.25`）

- **操作准确性修复（双端通用）**　修复中文智能引号解析与 `open` 路径反斜杠保留；补齐宏内回执串联、`stale_*`/`wait` 后强制刷新画面（`require_new_frame`），消除旧帧死循环；加入连续 3 次无变化重复动作熔断（FNV-1a）；优化 `ecu-hub` 日志脱敏与 `stream_complete` 连接回收。
- **macOS 专项修复（`1.3.25` / 构建 29）**　Chrome 159 地址栏改走 `kAXValueAttribute`（`via=ax-value`），修复写入网址后回车失效；放宽 AppKit TextEdit 与 Microsoft Word 可选 `AXDescription` 错误及无子节点的滚动/分隔容器校验（Word 控件表从 `0` 恢复到 `97` 项）；`Commands.swift` 保留文本内部中文弯引号；反馈等待预算调至 `320 ms`。
- **Windows x64 专项修复（`1.3.25`）**　统一 `rect_within_shared_display`（允许单屏非最大化窗口轻微超出空边缘，同时严格隔离多屏边界）；修复瞬态竞态误触发 `no verified display window order` 与已销毁窗口引起的 `uia_password_scan_failed`；加固 `set_auto_drive_allowed`、Shift 修饰键、递归 `deepest_child_at` 与 `ControlViewWalker` 身份核验；瞬态重连复用 DXGI 并调高 `screen` 模式等待预算；统一应用/Hub/MCP/清单/安装器版本至 `1.3.25`。
- **保留原有安全边界**　单应用共享、密码框黑遮罩、`AXSecureTextField` 整表拦截、`SafetyGate`、人工接管、双击 `Esc` 急停与 `stale_*` 检查均未削弱。

<p align="center">
  <img src="docs/images/settings.png" width="980" alt="Wingpin 深浅色控制台和共享预览，使用合成画面">
</p>

[安装](#安装) · [使用指南](docs/guide.md) · [延迟对照与复测](benchmarks/latency.md) · [从源码构建](#从源码构建) · [测试与验证](docs/testing.md) · [通信协议](protocol/ex_c_use-protocol.v1.json) · [上一版更新](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.24)

<details>
<summary>查看任务浮窗和清理确认框</summary>

<p align="center">
  <img src="docs/images/glass-expanded.png" width="380" alt="展开后的任务进度、模式与停止按钮，使用示例数据">
</p>
<p align="center">
  <img src="docs/images/history.png" width="980" alt="使用合成记录展示任务卡片和当前窗口内的删除确认，两条已结束任务可删除，其余任务保留">
</p>

</details>

## 安装

### macOS（Apple Silicon · macOS 14+ · `1.3.25` / 构建 29）

1. 升级前先停止任务并退出旧版。打开[安装镜像](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-macOS-arm64.dmg)，将 **Wingpin** 拖入 **Applications（应用程序）**，从「应用程序」启动。
2. 应用更名后沿用原有偏好、钥匙串服务标识和 MCP 工具名。请在「接入中心」检查已有客户端的启动路径，重新接入仍指向旧名称的客户端，然后重启对应的 MCP 会话。
3. 本版使用本机临时签名，未经 Apple 公证。请先核对来源和校验值。首次启动或升级时 macOS 可能要求重新授权屏幕录制和辅助功能。

<details>
<summary>在终端核对下载文件（macOS）</summary>

将同一版本的 DMG 和 `.sha256` 文件放在同一目录，再在终端进入该目录。结果应为 `OK`。

```sh
shasum -a 256 -c Wingpin-1.3.25-macOS-arm64.dmg.sha256
```

镜像的 SHA-256 为 `7128518fe553ff98aa6a4e45ad6f736fe31ac1aa43b83aab9945e08dc8cdd7a6`。

</details>

### Windows x64（安装包 · `1.3.25`）

1. 下载 [Wingpin-1.3.25-Setup-x64.exe](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.25/Wingpin-1.3.25-Setup-x64.exe) 与 `.sha256` 文件并核对校验值（`5a49ce4fc3b48dd53bbee063c7e7fa8167e98d7c0eeb6c4c0f014990f2c1945f`）：

```powershell
Get-FileHash .\Wingpin-1.3.25-Setup-x64.exe -Algorithm SHA256
```

2. 双击运行原生安装向导（默认安装至 `%LOCALAPPDATA%\Programs\Wingpin`，无需管理员权限，自动保留原有配置与 API 密钥，支持在「应用与功能」中卸载）。安装包暂未经过代码签名，Windows SmartScreen 可能会提示，请先核对来源与校验值。连按两次 `Esc` 可全局急停。
3. 本版在 `1.3.24` 基础上集中修复误操作与卡死问题：统一单屏边缘悬空窗口边界判定、瞬态抓帧竞态、已销毁窗口导致的密码扫描报错、`stale_*`/`wait` 后强制刷新画面、中文智能引号与 `open` 路径反斜杠、连续 3 次无变化重复动作熔断及 UIA 身份核验，并统一全部核心组件与安装器版本至 `1.3.25`。安装包（共 25 个载荷文件）已在 Windows 10 22H2 实机完成静默升级验收（`DisplayVersion=1.3.25`、`Session 1` 正常启动），静态链接零外部运行时依赖；Windows 11 及独显环境待验收。更多说明与构建方式见 [`codex/windows-1.3.23`](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23)。

## 第一次使用

1. 从菜单栏打开控制台，先用「模拟」熟悉任务界面和停止按钮。
2. 在「接入中心」连接 MCP 客户端，或在「任务模型」选择模型。选择你愿意共享的窗口，按需授予屏幕录制、辅助功能和麦克风权限。
3. 在浮窗中输入任务。展开后可以选择模拟、自动、后台、前台或引导。**连按两次 Esc 可停止控制。**

自动模式从后台开始。只有用户允许前台输入、接管监听可用且服务确认支持时，模型才可以切换到前台。单窗口共享仍然受共享边界限制。网页焦点或密码框无法核实时，应用会暂停画面传输，详见[隐私暂停与恢复](docs/guide.md#网页隐私暂停与恢复)。

使用云模型时，任务文字、共享画面和启用的语音数据可能会发给所选服务。请核对数据接收方，优先只共享必要的窗口。避免在公开问题或提交里粘贴密钥、完整日志或真实任务截图。

## 从源码构建

Windows x64 源码与交叉编译说明位于 [`codex/windows-1.3.23`](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23/windows/README.md) 分支。下面为 macOS 构建步骤；基础构建默认不包含 WebRTC。要构建与下载版相同的实时视觉功能，请在完成 ONNX Runtime 构建后改用 [WebRTC 构建步骤](docs/testing.md#启用-webrtc)。液态玻璃需要 Swift 6.2 和 macOS 26 或更新的 SDK。

准备一台 Apple Silicon Mac，安装含 Swift 6 和 Clang 的 Xcode 或 Command Line Tools，以及 Python 3.13。首次构建需要联网下载依赖。可在 GitHub Desktop 中克隆本仓库，再从仓库根目录执行下面的命令。

```sh
python3.13 -m venv .venv
source .venv/bin/activate
python -m pip install -r app/scripts/requirements-build.txt
./cpp/vendor/onnxruntime/build-static.sh
./app/scripts/build-native.sh
open "dist/Wingpin.app"
```

首次编译 ONNX Runtime 需要一些时间和磁盘空间。构建脚本会核对下载源码的 SHA-256 和本仓库的接口头文件。静态库可复用，日常开发不用重复构建。可以用 `JOBS=4` 降低并行编译数。

`build-native.sh` 会运行六组 C++ 测试、接入演练和 Swift 测试，编译 Swift Release 客户端，生成本机临时签名并演练安装。默认输出 `dist/Wingpin.app`，保留已有应用。再次构建时可以指定新目录，例如 `./app/scripts/build-native.sh "$PWD/dist/next"`。重新签名可能需要重新授权。

`ecu-hub` 负责模型规划、本机语音和控制，`ecu-mcp` 连接客户端，`ecu-connect` 管理接入。应用中没有 Python 解释器、脚本或旧服务回退路径。仓库中的 Python 文件仅供打包、测试和性能测量使用。离线听写模型可在「设置 → 语音」中按需下载。

## 开发与测试

```sh
python -m pip install --require-hashes --only-binary=:all: -r app/scripts/requirements-tests.txt
./app/scripts/test.sh -j 6
python -I -B app/scripts/test-native-session.py
python -I -B app/scripts/test-archive-mcp.py
python -I -B app/scripts/test-archive-native.py
python -I -B app/scripts/test-planner-integration.py
python -I -B app/scripts/test-planner-frames.py
python -I -B benchmarks/check.py
```

更多测试命令、临时安装演练和 DMG 打包方法见[测试与验证](docs/testing.md)。

| 目录 | 用途 |
| --- | --- |
| [app/Sources](app/Sources) | Swift 客户端、权限、窗口采集、指针、输入执行和原生接口 |
| [cpp](cpp) | C++20 本地服务、规划器、语音、MCP 网关与接入工具 |
| [app/scripts](app/scripts) | 原生构建、DMG 打包及隔离测试 |
| [protocol](protocol) | 客户端与本地服务之间的消息格式 |
| [benchmarks](benchmarks) | 隔离测试窗口、数值样本、测量方法和复算脚本 |

应用标识为 `local.ex-c-use`，当前构建号为 `29`。MCP 服务名为 `ex_c_use`，服务端版本为 `1.3.25-cpp20`，提供 14 个工具。工具注册后，应用仍需建立共享会话才能访问选定窗口。

## 许可

本项目按 [MIT 许可证](LICENSE) 开源。版权声明见许可文件。第三方组件沿用各自的许可证。

- Microsoft ONNX Runtime 1.23.2 的[许可](cpp/vendor/onnxruntime/LICENSE)与[第三方声明](cpp/vendor/onnxruntime/ThirdPartyNotices.txt)
- [toml++ 许可](cpp/vendor/tomlplusplus/LICENSE)
- [onnx-asr 0.13.0 声学预处理器许可](app/Resources/Speech/onnx-asr-LICENSE.txt)
- [WebRTC M159 版权声明与许可](docs/licenses/WebRTC-LICENSE.txt)

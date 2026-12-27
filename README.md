# Wingpin 1.3.23（macOS & Windows x64）

Wingpin（WPin）现已支持 **Apple Silicon Mac（macOS 14 及以上）** 与 **Windows x64（安装版 `1.3.23.29` / R29）**，不再仅面向 Apple Silicon Mac。两端均基于自研 C++20 后端与原生客户端，运行时无需另装 Python。

## macOS（Apple Silicon · 构建 27）

**[下载 Wingpin · 22.6 MB](https://raw.githubusercontent.com/HaoyeShen/Wingpin/refs/heads/codex/downloads/v1.3.23/Wingpin-1.3.23-macOS-arm64.dmg)**　[SHA-256 校验文件](https://raw.githubusercontent.com/HaoyeShen/Wingpin/refs/heads/codex/downloads/v1.3.23/Wingpin-1.3.23-macOS-arm64.dmg.sha256)　[发行说明](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.23)　[对应源码](https://github.com/HaoyeShen/Wingpin/tree/v1.3.23)　[使用指南](https://github.com/HaoyeShen/Wingpin/blob/v1.3.23/docs/guide.md)

本版修复了确认删除任务记录时的点击问题。新增控制台共享预览，改进多指针显示、浏览器操作与实时协作。

## Windows x64（安装包 · `1.3.23.29` / 修订 R29）

原生 Win32 C++20 自解压安装程序，默认安装至 `%LOCALAPPDATA%\Programs\Wingpin`（无需管理员权限），自动创建桌面与开始菜单快捷方式并注册「应用与功能」卸载项，升级时保留原有偏好与已保存的 API 密钥。内含自研 `WPinGfx`、隐私遮罩、Win32/UIA 客户端、WebRTC 实时视觉通道与 C++20 后端，无需另装 Python。

**[下载 Wingpin 1.3.23.29 Windows x64 安装包 · 7.8 MB](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r29/Wingpin-1.3.23.29-Setup-x64.exe)**　[SHA-256 校验文件](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r29/Wingpin-1.3.23.29-Setup-x64.exe.sha256)　[Windows 说明与验收范围](v1.3.23-windows/)　[对应源码分支](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23)

SHA-256：`53bcc1ae6572b085fc338a4992b278904817c870127662ab64fcf705b46b02c8`。在 R28（默认 TurboJPEG、x264 `CQP=22`、精确 512 项 HWND 映射与跨进程销毁归因、4K 前缀比较）基础上，合入 macOS 视觉风格对齐（`LiquidBackdrop`、`SettingsGlass`、`SettingsPalette`、`SettingsButtonSurface`、`CanopySwitch`）、点击反馈与指针特效（`ConsolePressFeedback`、`AzurePointer`、`CometTrail`、`ClickSparkView`）、UX4 修复与实时协作/捕获路径更新。已在 **Windows 10 Home（Build 19045，8 核，Intel UHD Graphics `D3D11-HW`）** 完成全量实机验收：隔离安装/卸载（`file_count=26`、`FileVersion=1.3.23.29`、`iso_removed=true`）、`--self-test`（`D3D11-HW`、`render_p50=6.70 ms`、`55` 截图）、10 组单测/边界/安全测试（`security_guard_test ok=true`）、`microbench`、`--screen`（`Display-GDI 1280×802`）全过；4× 交错非模型延迟 **`160/160 = 100.0% < 50 ms`**、**`157/160 = 98.1% < 20 ms`**（后台 `10.07–15.09 / 14.21–17.64 ms`，实时 `jpeg` `9.99–16.38 / 10.89–18.22 ms`）。Windows 11 及独显实机待验收；Build 19045 不支持单应用音频隔离。

## 安装与升级（macOS）

1. 下载镜像和同名的 `.sha256` 文件，在所在目录执行下面的命令。校验结果应为 `OK`。
2. 停止当前任务并退出旧版，打开镜像，将 Wingpin 拖入「应用程序」后启动。
3. 应用沿用原有偏好、钥匙串服务标识和 MCP 工具名。旧客户端若仍使用旧版路径，请在「接入中心」重新接入并重启会话。

```sh
shasum -a 256 -c Wingpin-1.3.23-macOS-arm64.dmg.sha256
```

镜像的 SHA-256 为 `efb3221e51961259c77e6904bda29e17fa7a3ff1b65bbd074f6fb805e0d780a5`。

本版使用本机临时签名，未经 Apple 公证。首次启动或升级后，macOS 可能要求重新授权屏幕录制和辅助功能。

## 源码和许可

[Wingpin（WPin）](https://github.com/HaoyeShen/Wingpin) 采用 [MIT 许可证](LICENSE)。[WebRTC 许可](v1.3.23/WebRTC-LICENSE.txt) 随包提供。其他第三方组件与版权声明见[源码许可清单](https://github.com/HaoyeShen/Wingpin/blob/v1.3.23/README.md#许可)。

[1.3.22（构建 26）](v1.3.22/) · [1.3.21（构建 25）](v1.3.21/) · [1.3.20（构建 24）](v1.3.20/)

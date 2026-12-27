# Wingpin 1.3.23.29（Windows x64 安装包，修订 R29）

原生 Win32 C++20 自解压安装程序，内含 `Wingpin.exe`、`ecu-hub.exe`、`ecu-mcp.exe`、`Uninstall.exe`、自研 `WPinGfx` 渲染与隐私遮罩组件、协议文件与第三方许可声明（含 `x264`、`libjpeg-turbo` 及 WebRTC 许可）。无需另装 Python，无需管理员权限。

**[下载 Wingpin Windows x64 安装包 · 7.8 MB](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r29/Wingpin-1.3.23.29-Setup-x64.exe)**　[SHA-256 校验文件](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r29/Wingpin-1.3.23.29-Setup-x64.exe.sha256)　[对应源码分支](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23)　[发行说明](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.23-windows-r29)

## 主要更新（R29）

- **macOS 视觉风格对齐**：还原 `LiquidBackdrop` 四组径向光池、`SettingsGlass` 毛玻璃卡片与内高光边、`SettingsPalette` 深/浅色板、`SettingsButtonSurface` 主按钮渐变与 `CanopySwitch` 开关。
- **点击反馈与指针特效**：新增 `ConsolePressFeedback` 0.23s 按压缩放与胶囊波纹扩散，对齐 `AzurePointer`、`CometTrail` 与 `ClickSparkView`（Full / Subtle）配色。
- **UX4 与实时协作改进**：合入整屏共享稳定性改进、Chrome 输入法/按键多带 `a` 修复、自动拉取模型列表、控制台页面优化，以及 `wpin_shortcuts.hpp`、`win_live_queue.hpp`、`win_live_tools.hpp`、`WPIN_DIRECT_DIB` 共享租约路径、`window_masks_current` 编码后隐私复核与配套 C++ 后端更新。
- **保留 R28 全部核心优化**：默认线程局部 `TurboJPEG`（`TJPF_BGRX`）、软件 `x264` `CQP=22`、精确 512 项 HWND 映射与跨进程销毁归因、4K+ 分块前缀比较，以及完整第三方许可声明（共 25 个载荷文件）。

## 安装与校验

1. 下载 `Wingpin-1.3.23.29-Setup-x64.exe` 和 `.sha256` 文件，在所在目录校验 SHA-256：

```powershell
Get-FileHash .\Wingpin-1.3.23.29-Setup-x64.exe -Algorithm SHA256
```

安装包 SHA-256：`53bcc1ae6572b085fc338a4992b278904817c870127662ab64fcf705b46b02c8`（`8,231,424` 字节）。

2. 双击运行安装向导，升级时自动保留配置与 API 密钥。安装包暂未经过代码签名，Windows SmartScreen 可能会提示，请先核对来源与校验值。连按两次 `Esc` 可全局急停。

> 说明：安装包与可执行文件的 `FileVersion` / `ProductVersion` 为 `1.3.23.29`；`--self-test` 内部 JSON 的 `version` 字段仍显示主版本 `"1.3.23"`。

## 验证范围（Windows 10 Home 22H2，Build 19045，8 核，Intel UHD Graphics `D3D11-HW`）

- 交叉编译：`llvm-mingw` + `-DECU_WARNINGS_AS_ERRORS=ON` 全目标 `[78/78]` 通过。
- 隔离安装与卸载：`setup_sha_ok=true`、`iso_install_rc=0`、`file_count=26`（含清单）、`FileVersion=1.3.23.29`、`iso_wing_sha_ok=true`、`iso_uninstall_rc=0`、`iso_removed=true`、`iso_leftover=[]`（未覆盖测试机现有安装）。
- `--self-test`：`EXIT=0`、`ok=true`、`gfx_backend=D3D11-HW`、`hotkey_conflict_test=passed`、`screenshots=55`、`render_p50_ms=6.703`。
- 单元测试、边界与安全回归（全部 `rc=0`）：`test_windows_boundary`、`security_guard_test`（`ok=true`、`nc_diff=0`、`title_nc_diff=0`、密码遮罩/解除/标题/移动/非法 provider 拦截全过）、`live_queue_test`、`live_tools_test`、`test_ecu_commands`、`test_ecu_fast`、`test_ecu_json`、`test_ecu_speech`、`test_ecu_planner`、`test_ecu_hub_mcp`。
- `wpin_capture_microbench`（`rc=0`、`ok=true`）：720p TurboJPEG `1.80 / 2.47 ms`（`15,026 B`）；4K `D3D11-HARDWARE` 全纹理读回 `3.95 / 4.06 ms`、ROI `0.64 / 0.74 ms`（`same_pixels=true`）；4K 前缀比较 `last_row_alpha` `5.18 → 3.40 ms`、`late_change` `5.21 → 3.37 ms`。
- `--screen`（`Display-GDI 1280×802`）：`rc=0`、`ok=true`、`phase=finished`、`second_click_detail="click 68 81 (ok)"`。
- 480×320 交错延迟回归（`def1 → low1 → low2 → def2`，各 `N=20`，**`160/160 = 100.0% < 50 ms`**、**`157/160 = 98.1% < 20 ms`**，`miss=0`，`tj=40/40`）：
  - `PrintWindow`（`def1` / `def2`）：后台 P50/P95 **`12.93/14.86`、`15.09/17.64 ms`**（max `19.64` / `26.21 ms`，`20/20`、`19/20 < 20 ms`），实时 `jpeg` **`9.99/10.89`、`16.38/18.22 ms`**（max `12.93` / `18.51 ms`，均为 **`20/20 < 20 ms`**）
  - `PrintWindow-Legacy`（`low1` / `low2`）：后台 P50/P95 **`10.07/14.38`、`11.39/14.21 ms`**（max `21.22` / `22.82 ms`，均为 `19/20 < 20 ms`），实时 `jpeg` **`10.43/11.63`、`10.91/12.66 ms`**（max `13.86` / `14.72 ms`，均为 **`20/20 < 20 ms`**）
- 已知限制：Build 19045 不支持单应用音频隔离（需 Build 20348+ / Windows 11）；Windows 11 及独显 Win10 实机待验收。

## 许可

[Wingpin（WPin）](https://github.com/HaoyeShen/Wingpin) 采用 [MIT 许可证](../LICENSE)。

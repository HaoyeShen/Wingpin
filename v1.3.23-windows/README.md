# Wingpin 1.3.23.28（Windows x64 安装包，修订 R28）

原生 Win32 C++20 自解压安装程序，内含 `Wingpin.exe`、`ecu-hub.exe`、`ecu-mcp.exe`、`Uninstall.exe`、自研 `WPinGfx` 渲染与隐私遮罩组件、协议文件与第三方许可声明（含 `x264`、`libjpeg-turbo` 及 WebRTC 许可）。无需另装 Python，无需管理员权限。

**[下载 Wingpin Windows x64 安装包 · 7.8 MB](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r28/Wingpin-1.3.23.28-Setup-x64.exe)**　[SHA-256 校验文件](https://github.com/HaoyeShen/Wingpin/releases/download/v1.3.23-windows-r28/Wingpin-1.3.23.28-Setup-x64.exe.sha256)　[对应源码分支](https://github.com/HaoyeShen/Wingpin/tree/codex/windows-1.3.23)　[发行说明](https://github.com/HaoyeShen/Wingpin/releases/tag/v1.3.23-windows-r28)

## 主要改进（R28）

- **默认启用线程局部 `TurboJPEG`（`TJPF_BGRX`）**：覆盖普通、显示器、ROI 与实时 JPEG 编码路径，失败或设 `WPIN_JPEG_CODEC=wic` 时自动回退 WIC。Win10 19045 实测相对 WIC 提速 **1.8×–2.3×**（720p `15,026 B` 字节完全一致：`5.312 / 6.265 ms → 2.269 / 3.390 ms`；4K 微基准：`53.855 → 27.935 ms`；480×320 E2E `jpeg_ms` `1.26–1.37 → 0.62–0.70 ms`）。
- **软件 `x264` 切换至 `CQP=22`（支持 `WPIN_X264_RC=abr` 回退）**：经 Win10 19045 真实 Media Foundation 解码与 2× 放大图核验，`CQP 22` 小字清晰度与 `ABR` 无肉眼差异（小字 PSNR `27.45 vs 27.43 dB`、遮罩内部最大残差 `1` 同 `ABR`），10 帧总体积 `-17%`（P 帧 `1,567 B vs 24,462 B`），编码快 **1.58×**（`0.914 vs 1.443 ms`）。
- **WinEvent 精确 512 项 `HWND` 映射与跨进程销毁归因修复**：
  - 以精确 512 项映射表 + `overflow_epoch` 全局下界替代原 256 桶碰撞表，新增无标题/无凭据的 `debug_event_stats_json()`。
  - 经多进程实测验证（120 次无关顶层窗口创建/销毁 `240/240` 存活且 `TID` 匹配，目标子密码框 `Edit`/同 PID 兄弟窗/顶层窗 100% 命中），仅在目标与事件源均存活、实时 `TID` 匹配、顶层 `root == hwnd`、非目标 PID 且不在 `cached_roots_` 时跳过全局 `destroy_epoch_` 递增；死句柄、不匹配 TID、子窗与同 PID 仍保守失效。可通过 `WPIN_GUARD_STRICT_DESTROY=1` 恢复最保守全局模式。
- **保留 4K+ 分块前缀比较优化（R30）**：3840×2160 及以上帧复用已比较行，4K 末尾/底部变化 P50 `9.61–9.89 → 6.39–6.44 ms`。
- **随包补齐 `x264-COPYING.txt` 与 `libjpeg-turbo` 许可声明**（安装包共 25 个载荷文件）。

## 安装与校验

1. 下载 `Wingpin-1.3.23.28-Setup-x64.exe` 和 `.sha256` 文件，在所在目录校验 SHA-256：

```powershell
Get-FileHash .\Wingpin-1.3.23.28-Setup-x64.exe -Algorithm SHA256
```

安装包 SHA-256：`0d7ddb0b38d198e8a0a0d616d8475e29c7d6b1594a2859570689a160a5d9560a`（`8,163,328` 字节，以 Release 实际资产为准）。

2. 双击运行安装向导，升级时自动保留配置与 API 密钥。安装包暂未经过代码签名，Windows SmartScreen 可能会提示，请先核对来源与校验值。连按两次 `Esc` 可全局急停。

## 验证范围（Windows 10 Pro 22H2，Build 19045 软件渲染）

- 隔离安装与卸载：`install_rc=0`、`file_count=26`（含清单）、`FileVersion=1.3.23.28`、`uninstall_rc=0`、`iso_removed=true`、`leftover=[]`
- 默认升级安装（R27 → R28）：`install_rc=0`、`FileVersion=1.3.23.28`、已装 `Wingpin.exe` SHA-256 完全匹配
- `test_windows_boundary`：`PASS`；`security_guard_test`：`rc=0`；`wpin_capture_microbench`：`rc=0`
- `--screen`（`Display-GDI 1280×720`）：`ok=true`、`exit_code=0`、`phase=finished`
- 480×320 交错延迟回归（`def1 → low1 → low2 → def2`，各 `N=20`，**`160/160 = 100.0% < 50 ms`**，`11/160 < 20 ms`，`miss_destroy=0`，`tj_sum=40/40`）：
  - `PrintWindow`（`def1` / `def2`）：后台 P50/P95 **`26.40/32.79`、`22.41/33.46 ms`**（max `34.46 ms`），WebRTC **`32.14/39.56`、`29.76/43.10 ms`**（max `48.75 ms`）
  - `PrintWindow-Legacy`（`low1` / `low2`）：后台 P50/P95 **`23.97/30.24`、`24.76/33.52 ms`**（max `43.26 ms`），WebRTC **`28.06/33.28`、`27.31/33.68 ms`**（max `37.97 ms`）
- 已知限制：Build 19045 不支持单应用音频隔离（需 Build 20348+ / Windows 11）；Windows 11 及独显 Win10 实机待验收。

## 许可

[Wingpin（WPin）](https://github.com/HaoyeShen/Wingpin) 采用 [MIT 许可证](../LICENSE)。

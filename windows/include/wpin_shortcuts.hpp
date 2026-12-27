#pragma once

namespace wpin::shortcuts {

// Action prompts use Wingpin command syntax. Voice mode only explains keys.
inline constexpr char edit[] =
    "先核对授权窗口和焦点。编辑框内 press ctrl+a 全选，press home 或 press end 移到行首或行尾。"
    "press tab 到下一项，press shift+tab 回上一项。切换焦点后先看新图。"
    "仅在剪贴板内容已知且获授权时用 press ctrl+c 复制、press ctrl+v 粘贴。直接输入优先用 type。";
inline constexpr char app[] =
    "应用支持时用 press ctrl+f 查找。仅按用户要求用 press ctrl+z 撤销、press ctrl+s 保存。"
    "press escape 只按一次，双 Esc 会急停。快捷键未生效时先核对画面，勿盲目重发。";
inline constexpr char voice[] =
    "需要时可说明 Windows 窗口内快捷键。先确认焦点，Ctrl+A 全选，Ctrl+F 查找，"
    "Tab 和 Shift+Tab 前后切换，Ctrl+Z 撤销，Ctrl+S 保存。连续两次 Esc 会急停。";

}  // namespace wpin::shortcuts

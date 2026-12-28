import AppKit
import ArchiveClient
import ArchiveCore
import SwiftUI

struct RecordingToolbarButton: View {
    let state: AppState
    @ObservedObject var control: WindowRecordingControl

    var body: some View {
        Button { control.toggle(in: state) } label: {
            Label(control.phase.action, systemImage: control.phase.busy ? "stop.circle.fill" : "record.circle")
        }
        .buttonStyle(SkyButton(danger: control.phase.busy))
        .disabled(control.phase == .saving)
        .help(control.phase.busy ? control.phase.indicator :
            ECUL10n.choose("选择一个窗口，录制到本机「影片」文件夹。", "Choose one window to record to your Movies folder."))
        .accessibilityIdentifier("recording.toggle")
    }
}

struct RecordingPane: View {
    static let size = CGSize(width: 496, height: 354)
    @ObservedObject var control: WindowRecordingControl
    @ObservedObject var state: AppState

    var body: some View {
        RecordingSheet(phase: control.phase, choices: control.choices, loading: control.loading,
                       selected: $control.selected, showPointer: state.showBuddy,
                       recordPointer: $state.recordPointer, refresh: control.choose,
                       start: control.start, dismiss: control.dismiss)
    }
}

/// A value view so UI snapshots need neither screen permission nor actual window names.
struct RecordingSheet: View {
    let phase: WindowRecordingControl.Phase
    let choices: [WindowRecordingControl.Choice]
    let loading: Bool
    @Binding var selected: RecordingTarget?
    let showPointer: Bool
    @Binding var recordPointer: Bool
    let refresh: () -> Void
    let start: () -> Void
    let dismiss: () -> Void
    private let tr = ECUL10n.choose

    var body: some View {
        let shape = RoundedRectangle(cornerRadius: 22, style: .continuous)
        VStack(alignment: .leading, spacing: 14) {
            HStack(spacing: 10) {
                Image(systemName: "record.circle").foregroundStyle(Color.red).font(.system(size: 21))
                Text(tr("单窗口录制", "Record a window")).font(.system(size: 19, weight: .bold))
                Spacer()
                if phase == .choosing {
                    Button(action: refresh) {
                        Label(tr("刷新", "Refresh"), systemImage: "arrow.clockwise")
                    }.buttonStyle(SkyButton()).disabled(loading)
                }
                Button(action: dismiss) {
                    Image(systemName: "xmark").frame(width: 12)
                }.buttonStyle(SkyButton()).accessibilityLabel(tr("关闭", "Close"))
                    .keyboardShortcut(.cancelAction)
            }
            switch phase {
            case .choosing:
                picker
            case .saved(let file, let audio, let interrupted):
                saved(file, audio: audio, interrupted: interrupted)
            case .failed(let error):
                problem(error)
            default:
                Spacer()
            }
        }
        .padding(20)
        .frame(width: RecordingPane.size.width, height: RecordingPane.size.height)
        .background { SettingsBackdrop() }
        .clipShape(shape)
        .overlay(shape.strokeBorder(.white.opacity(0.38), lineWidth: 1).allowsHitTesting(false))
    }

    private var picker: some View {
        Group {
            Text(tr("只录所选窗口和该应用的声音，不录麦克风。同一应用其他窗口和标签页也可能录入声音。右键菜单栏图标可停止。",
                    "One window and its app’s audio, including other windows and tabs. No microphone. Right-click the menu bar icon to stop."))
                .font(.system(size: 13, weight: .medium)).fixedSize(horizontal: false, vertical: true)
            ZStack {
                if loading {
                    ProgressView().controlSize(.small)
                } else if choices.isEmpty {
                    Text(tr("打开要录制的窗口，然后点「刷新」。", "Open a window, then click Refresh."))
                        .font(.system(size: 15, weight: .medium))
                } else {
                    ScrollView {
                        LazyVGrid(columns: [.init(.flexible()), .init(.flexible())], spacing: 9) {
                            ForEach(choices) { choice in tile(choice) }
                        }.padding(2)
                    }
                }
            }.frame(maxWidth: .infinity, maxHeight: .infinity)
            HStack {
                Toggle(tr("录屏显示指针", "Include Wingpin pointer"), isOn: $recordPointer)
                    .toggleStyle(.switch).controlSize(.small).disabled(!showPointer)
                    .font(.system(size: 14, weight: .semibold))
                    .help(showPointer ?
                        tr("仅合成彩色指针和动效，不含提示及回复框。此开关也影响系统录屏。",
                           "Include the pointer and effects only, without messages or replies. Also affects system recordings.") :
                        tr("请先在「操作体验」中打开「显示指针」。", "First turn on Show pointer in Controls."))
                Spacer()
                Button(action: start) {
                    Label(tr("开始录制", "Start recording"), systemImage: "record.circle")
                }.buttonStyle(SkyButton(main: true, width: 112))
                    .disabled(selected == nil || loading)
                    .help(tr("保存到「影片 → Wingpin」，右键菜单栏图标可停止。", "Save to Movies → Wingpin. Right-click the menu bar icon to stop."))
                    .accessibilityIdentifier("recording.start")
            }
        }
    }

    private func tile(_ choice: WindowRecordingControl.Choice) -> some View {
        let active = selected == choice.id
        return Button { selected = choice.id } label: {
            HStack(spacing: 7) {
                Image(systemName: active ? "checkmark.circle.fill" : "macwindow")
                    .font(.system(size: 17, weight: .medium))
                    .foregroundStyle(active ? Color.accentColor : Color.primary.opacity(0.75))
                Text(verbatim: choice.label).font(.system(size: 13, weight: .semibold))
                    .lineLimit(2).truncationMode(.middle).multilineTextAlignment(.leading)
            }.padding(.horizontal, 10).frame(maxWidth: .infinity, minHeight: 55, alignment: .leading)
                .background { SettingsGlass(radius: 13, over: active) }
                .overlay(RoundedRectangle(cornerRadius: 13, style: .continuous)
                    .strokeBorder(Color.accentColor.opacity(active ? 0.95 : 0), lineWidth: 2))
                .contentShape(Rectangle())
        }.buttonStyle(.plain)
            .accessibilityAddTraits(active ? .isSelected : [])
    }

    @ViewBuilder private func saved(_ url: URL, audio: Bool, interrupted: Bool) -> some View {
        VStack(spacing: 10) {
            Image(systemName: "checkmark.circle.fill").font(.system(size: 34)).foregroundStyle(.green)
            Text(interrupted ? tr("录制中断，已保存现有片段", "Recording interrupted. Clip saved.") :
                tr("录像已保存", "Recording saved")).font(.system(size: 18, weight: .bold))
            Text(tr("影片 → Wingpin", "Movies → Wingpin")).font(.system(size: 14, weight: .medium))
            Text(verbatim: url.lastPathComponent).font(.system(size: 13)).lineLimit(1).truncationMode(.middle)
            if !audio {
                Text(tr("未检测到应用声音，已保存静音视频。", "No app audio detected. Saved without sound.")).font(.system(size: 14, weight: .medium))
            }
        }.frame(maxWidth: .infinity, maxHeight: .infinity)
            .background { SettingsGlass() }
        HStack {
            Button(tr("再录一次", "Record again"), action: refresh).buttonStyle(SkyButton())
            Spacer()
            Button(tr("在访达中显示", "Show in Finder")) {
                NSWorkspace.shared.activateFileViewerSelecting([url])
                dismiss()
            }.buttonStyle(SkyButton(main: true))
        }
    }

    @ViewBuilder private func problem(_ error: WindowMovieError) -> some View {
        VStack(spacing: 14) {
            Image(systemName: "exclamationmark.triangle").font(.system(size: 28, weight: .medium))
            Text(message(error)).font(.system(size: 15, weight: .medium)).multilineTextAlignment(.center)
        }.padding(22).frame(maxWidth: .infinity, maxHeight: .infinity)
            .background { SettingsGlass() }
        HStack {
            if error == .screenAccess || error == .accessibility {
                Button(tr("打开系统设置", "Open System Settings")) {
                    PermissionsModel.open(error == .screenAccess ? "Privacy_ScreenCapture" : "Privacy_Accessibility")
                }.buttonStyle(SkyButton())
            }
            Spacer()
            Button(tr("重新选择窗口", "Choose window"), action: refresh).buttonStyle(SkyButton(main: true))
        }
    }

    private func message(_ error: WindowMovieError) -> String {
        switch error {
        case .screenAccess: return tr("请允许 Wingpin 录制屏幕和系统音频，然后重新选择窗口。",
                                      "Allow Wingpin to record the screen and system audio, then choose a window again.")
        case .accessibility: return tr("需要辅助功能权限来检查和遮挡密码框。授权后请重新选择窗口。",
                                       "Allow Accessibility so Wingpin can detect and mask password fields. Then choose a window again.")
        case .closed: return tr("窗口已关闭或不可见，请重新选择。", "The window closed or is no longer visible. Choose another window.")
        case .sharedAudio: return tr("无法单独识别该应用的声音。请从访达启动目标应用后重试。",
                                     "App audio cannot be isolated. Open the app from Finder and try again.")
        case .noFrames: return tr("没有可安全保存的画面。请确认窗口可见且允许录制。", "No safe frames to save. Make sure the window is visible and can be recorded.")
        case .audioFailed: return tr("应用音频录制失败，请检查录屏权限后重试。", "App audio could not be recorded. Check screen recording access and try again.")
        case .saveFailed: return tr("保存失败。请检查「影片」文件夹的写入权限和磁盘空间。", "Cannot save. Check free space and write access to Movies.")
        case .unavailable: return tr("暂时无法录制这个窗口，请重试或选择其他窗口。", "This window cannot be recorded right now. Retry or choose another window.")
        }
    }
}

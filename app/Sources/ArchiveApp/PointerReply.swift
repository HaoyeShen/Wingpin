import AppKit
import ArchiveClient
import ArchiveCore
import SwiftUI

/// Model conversation has its own lifetime. It is never an approval prompt
/// and must not keep the pointer or the control notice alive.
struct PointerMessage: Identifiable {
    let id = UUID()
    let taskID: String
    let kind: TaskUpdated.ReplyKind
    let text: String
    let tip: CGPoint
    let route: Route
    var vision: VisionDialogue? = nil

    struct Route: Equatable {
        let session: String
        let model: String
        let mode: String
        let capture: CaptureMode
        let app: String?
    }

    static func displayText(_ raw: String, kind: TaskUpdated.ReplyKind) -> String? {
        let value = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !value.isEmpty else { return nil }
        if kind == .answer {
            let short = value.lowercased().trimmingCharacters(in: CharacterSet(charactersIn: "。.!！"))
            if ["完成", "已完成", "任务已完成", "done", "ok", "completed", "task completed"].contains(short) { return nil }
        }
        return value
    }

    /// Use Quartz coordinates for the tip and AppKit coordinates for the panel.
    static func placement(tip: CGPoint, fallback: CGPoint, primaryTop: CGFloat,
                          visible: [CGRect], size: CGSize) -> CGRect {
        let point = tip != .zero && tip.x.isFinite && tip.y.isFinite
            ? CGPoint(x: tip.x, y: primaryTop - tip.y) : fallback
        let anchor = visible.contains(where: { $0.contains(point) }) ? point : fallback
        let screen = visible.first(where: { $0.contains(anchor) }) ?? visible.first ?? CGRect(origin: .zero, size: size)
        let bounds = screen.insetBy(dx: 10, dy: 10)
        let width = min(size.width, max(1, bounds.width)), height = min(size.height, max(1, bounds.height))
        let x = anchor.x + 24 + width <= bounds.maxX ? anchor.x + 24 : anchor.x - width - 24
        let y = anchor.y + 26 - height >= bounds.minY ? anchor.y + 26 - height : anchor.y + 24
        return CGRect(x: min(max(bounds.minX, x), bounds.maxX - width),
                      y: min(max(bounds.minY, y), bounds.maxY - height), width: width, height: height).integral
    }
}

extension AppState {
    private var replyRoute: PointerMessage.Route? {
        guard let session, let sessionID = session.sessionID, sessionID == brainSession,
              status == .connected, !inputPaused, !session.isExecuting, !needsDisclosure,
              disclosureAccepted, showBuddy, !listening, !live, !firstLook, forcedMode == nil,
              !quietSessions, overlay.model.confirm == nil else { return nil }
        let spec: String
        if provider == "MCP" {
            guard let personal = activePersonalTaskSpec, personalDisclosureAccepted else { return nil }
            spec = personal
        } else { spec = providerSpec }
        return .init(session: sessionID, model: spec, mode: automaticInput ? "auto" : effectiveMode.rawValue,
                     capture: captureMode, app: sharedApp)
    }

    func offerPointerMessage(_ raw: String, kind: TaskUpdated.ReplyKind, task: String, vision: VisionDialogue? = nil) {
        guard let text = PointerMessage.displayText(raw, kind: kind), forcedMode == nil else { return }
        if vision == nil { showAnswer(text) }
        guard let route = replyRoute, realtimeVisual == (vision != nil) else { return }
        pointerMessage = PointerMessage(taskID: task, kind: kind, text: text,
                                        tip: overlay.model.pose.tip, route: route, vision: vision)
    }

    func dismissPointerMessage(_ id: UUID? = nil) {
        guard let current = pointerMessage, id == nil || current.id == id else { return }
        pointerMessage = nil
    }

    /// Nil means the reply was submitted. On failure the draft stays in its
    /// own panel. It is never sent as a new command, even after reconnect.
    func answerPointerMessage(_ id: UUID, text: String) -> String? {
        let expired = ECUL10n.choose("会话或共享状态已变化，回复未发送。", "Session or sharing changed. Reply not sent.")
        let text = text.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let message = pointerMessage, message.id == id, let session,
              message.route == replyRoute, !text.isEmpty, pendingText.isEmpty,
              realtimeVisualTaskID == nil, pendingRealtimeTask == nil else { return expired }
        if let problem = checkReadiness(for: .typed) { return problem.short }
        if let vision = message.vision {
            guard realtimeVisual, !session.busy, realtimeGateNotice() == nil,
                  executeRealtimeVisualTask(text, dialogue: vision) else { return expired }
        } else {
            guard !realtimeVisual, session.replyTaskID == message.taskID,
                  session.replyToTask(message.taskID, text: text) else { return expired }
        }
        dismissPointerMessage(id)
        return nil
    }
}

private final class PointerReplyPanel: NSPanel {
    var closeReply: () -> Void = {}
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
    override func cancelOperation(_ sender: Any?) { closeReply() }
    override func performClose(_ sender: Any?) { closeReply() }
}

@MainActor
final class PointerReplyController: NSObject, NSWindowDelegate {
    private var panel: PointerReplyPanel?
    private var timeout: DispatchWorkItem?

    func present(_ message: PointerMessage?, in state: AppState) {
        timeout?.cancel()
        timeout = nil
        if let prior = panel {
            prior.delegate = nil
            prior.orderOut(nil)
            prior.contentView = nil
            panel = nil
            OwnWindows.setReplyPanel(nil)
        }
        guard let message, let primary = NSScreen.screens.first else { return }
        let close = { [weak state] in state?.dismissPointerMessage(message.id) }
        let size = PointerReplyCard.size(for: message.text)
        let frame = PointerMessage.placement(tip: message.tip, fallback: NSEvent.mouseLocation,
                                             primaryTop: primary.frame.maxY,
                                             visible: NSScreen.screens.map(\.visibleFrame), size: size)
        let window = PointerReplyPanel(contentRect: frame, styleMask: [.borderless, .nonactivatingPanel],
                                       backing: .buffered, defer: false)
        window.closeReply = { close() }
        window.isOpaque = false
        window.backgroundColor = .clear
        window.hasShadow = true
        window.isReleasedWhenClosed = false
        window.hidesOnDeactivate = false
        window.isMovable = false
        window.isExcludedFromWindowsMenu = true
        window.sharingType = .none
        window.level = .popUpMenu
        window.collectionBehavior = [.canJoinAllSpaces, .fullScreenAuxiliary, .transient, .ignoresCycle]
        window.title = ECUL10n.choose("Wingpin 模型消息", "Wingpin model message")
        let card = PointerReplyCard(message: message, close: { close() }, interact: { [weak self] in
            self?.timeout?.cancel()
        }, submit: { [weak state] text in
            guard let state else { return ECUL10n.choose("会话已结束", "Session ended") }
            return state.answerPointerMessage(message.id, text: text)
        })
        let host = NSHostingView(rootView: card)
        host.sizingOptions = []
        host.frame = CGRect(origin: .zero, size: frame.size)
        window.contentView = host
        window.setFrame(frame, display: false)
        window.delegate = self
        panel = window
        protect(window)
        // Never activate the app, make key or take focus until a real click.
        window.orderFrontRegardless()
        if message.kind == .answer {
            let item = DispatchWorkItem { [weak window] in
                guard let window, !window.isKeyWindow else { return }
                close()
            }
            timeout = item
            DispatchQueue.main.asyncAfter(deadline: .now() + 12, execute: item)
        }
    }

    private func protect(_ window: NSWindow) {
        guard let primary = NSScreen.screens.first else { return }
        let f = window.frame
        OwnWindows.set(window.windowNumber, ignoresMouseEvents: false)
        OwnWindows.setReplyPanel(CGRect(x: f.minX, y: primary.frame.maxY - f.maxY,
                                        width: f.width, height: f.height).insetBy(dx: -3, dy: -3))
    }

    func windowDidMove(_ notification: Notification) { if let panel { protect(panel) } }
    func windowDidResize(_ notification: Notification) { if let panel { protect(panel) } }
    func windowDidChangeScreen(_ notification: Notification) { if let panel { protect(panel) } }
    func windowDidBecomeKey(_ notification: Notification) { timeout?.cancel() }
}

struct PointerReplyCard: View {
    let message: PointerMessage
    let close: () -> Void
    let interact: () -> Void
    let submit: (String) -> String?
    @SwiftUI.State private var draft = ""
    @SwiftUI.State private var focused = false
    @SwiftUI.State private var error: String?
    @Environment(\.colorScheme) private var scheme

    static func size(for text: String) -> CGSize {
        let rect = (text as NSString).boundingRect(with: CGSize(width: 304, height: 186),
            options: [.usesLineFragmentOrigin, .usesFontLeading], attributes: [.font: NSFont.systemFont(ofSize: 16)])
        return CGSize(width: 344, height: 128 + min(184, max(28, ceil(rect.height * 1.18))))
    }

    var body: some View {
        let question = message.kind == .question
        let title = question ? ECUL10n.choose("需要你回答", "Your input is needed")
                             : ECUL10n.choose("模型回复", "Model reply")
        let hint = question ? ECUL10n.choose("在这里回答，回车发送", "Reply here, Return to send")
                            : ECUL10n.choose("继续追问，回车发送", "Follow up, Return to send")
        VStack(alignment: .leading, spacing: 10) {
            HStack(spacing: 7) {
                Image(systemName: question ? "bubble.left.and.text.bubble.right.fill" : "text.bubble.fill")
                    .foregroundStyle(SettingsPalette.accent)
                Text(verbatim: title).font(.system(size: 14, weight: .semibold))
                Spacer()
                Button(action: close) {
                    Image(systemName: "xmark").font(.system(size: 12, weight: .bold))
                        .frame(width: 25, height: 25)
                        .background(SettingsPalette.selection, in: Circle())
                }.buttonStyle(.plain).accessibilityLabel(ECUL10n.choose("关闭消息", "Dismiss message"))
            }
            ScrollView {
                Text(verbatim: message.text).font(.system(size: 16, weight: .medium))
                    .lineSpacing(3).textSelection(.enabled)
                    .frame(maxWidth: .infinity, alignment: .leading)
            }.frame(maxWidth: .infinity, maxHeight: .infinity)
            if let error {
                Text(verbatim: error).font(.system(size: 13, weight: .medium))
                    .foregroundStyle(SettingsPalette.danger).lineLimit(2)
            }
            TaskComposer(text: $draft, focused: $focused, placeholder: hint) { value in
                interact()
                error = submit(value)
            }
            .frame(maxHeight: 46).fixedSize(horizontal: false, vertical: true)
            .padding(.vertical, 9).padding(.horizontal, 11)
            .background(scheme == .dark ? Color.black.opacity(0.24) : Color.white.opacity(0.65),
                        in: RoundedRectangle(cornerRadius: 13, style: .continuous))
            .overlay(RoundedRectangle(cornerRadius: 13, style: .continuous)
                .stroke(focused ? SettingsPalette.accent : SettingsPalette.divider, lineWidth: focused ? 1.5 : 1))
        }
        .foregroundStyle(SettingsPalette.ink).padding(15)
        .background(SettingsGlass(radius: 22))
        .background((scheme == .dark ? SettingsSurface.night : .light).background)
        .clipShape(RoundedRectangle(cornerRadius: 22, style: .continuous))
        .onHover { if $0 { interact() } }
    }
}

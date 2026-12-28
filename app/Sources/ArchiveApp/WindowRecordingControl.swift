import AppKit
import ArchiveClient
import ArchiveCore
import SwiftUI

/// A manual, local recording. No preference can arm a future recording,
/// and selecting an app for a task never selects a window here.
final class WindowRecordingControl: ObservableObject {
    enum Phase: Equatable {
        case idle, choosing, starting, recording, held, saving
        case saved(URL, audio: Bool, interrupted: Bool)
        case failed(WindowMovieError)

        var busy: Bool {
            switch self {
            case .starting, .recording, .held, .saving: return true
            default: return false
            }
        }
        var action: String {
            switch self {
            case .saving: return ECUL10n.choose("正在保存…", "Saving…")
            case .starting: return ECUL10n.choose("取消录制", "Cancel recording")
            case .held: return ECUL10n.choose("隐私暂停 · 停止", "Paused · Stop")
            case .recording: return ECUL10n.choose("停止录制", "Stop recording")
            default: return ECUL10n.choose("单窗口录制", "Record window")
            }
        }

        var indicator: String {
            switch self {
            case .recording: return ECUL10n.choose("正在录制单个窗口", "Recording one window")
            case .held: return ECUL10n.choose("隐私保护中，画面已遮黑且已静音", "Privacy hold · Video blacked out and audio muted")
            case .starting: return ECUL10n.choose("正在准备录制", "Preparing to record")
            case .saving: return action
            default: return ""
            }
        }
    }

    struct Choice: Identifiable {
        var id: RecordingTarget
        var label: String
    }

    @Published private(set) var phase: Phase = .idle {
        didSet { if oldValue != phase { phaseChanged?() } }
    }
    @Published private(set) var choices: [Choice] = []
    @Published var selected: RecordingTarget?
    @Published private(set) var loading = false
    var phaseChanged: (() -> Void)?
    private var recorder: WindowMovieRecorder?
    private var generation = UUID()
    private var panel: RecordingPanel?
    private weak var host: AppState?
    private var sleepObservers: [NSObjectProtocol] = []
    private var pendingQuit: (() -> Void)?
    private var startingCancelled = false

    static func canOpen(input: InjectedInput = .shared) -> Bool {
        !InjectedInput.isOurs(NSApp?.currentEvent?.cgEvent) && !input.posting
    }

    func toggle(in state: AppState) {
        if phase.busy { stop(); return }
        guard Self.canOpen() else { return }
        host = state
        choose()
    }

    func choose() {
        guard let host, !phase.busy else { return }
        generation = UUID()
        let id = generation
        choices = []
        selected = nil
        loading = false
        phase = .choosing
        showPanel(in: host)
        guard CGPreflightScreenCaptureAccess() else { phase = .failed(.screenAccess); return }
        guard AXIsProcessTrusted() else { phase = .failed(.accessibility); return }
        loading = true
        Task { @MainActor [weak self] in
            do {
                let options = try await RecordingTarget.choices()
                guard let self, self.generation == id, self.phase == .choosing else { return }
                self.choices = options.map { Choice(id: $0.target, label: $0.label) }
                self.loading = false
            } catch {
                guard let self, self.generation == id else { return }
                self.loading = false
                self.phase = .failed((error as? WindowMovieError) ?? .unavailable)
            }
        }
    }

    func start() {
        guard phase == .choosing, let host, let selected, choices.contains(where: { $0.id == selected }),
              Self.canOpen(), let root = FileManager.default.urls(for: .moviesDirectory, in: .userDomainMask).first
        else { return }
        generation = UUID()
        let id = generation
        let movie = WindowMovieRecorder(target: selected, directory: root.appendingPathComponent("Wingpin", isDirectory: true),
                                        overlay: host.overlay) { [weak self] message in
            guard let self, self.generation == id else { return }
            self.handle(message)
        }
        recorder = movie
        startingCancelled = false
        phase = .starting
        hidePanel()
        let center = NSWorkspace.shared.notificationCenter
        sleepObservers = [NSWorkspace.willSleepNotification, NSWorkspace.screensDidSleepNotification,
                          NSWorkspace.sessionDidResignActiveNotification].map { name in
            center.addObserver(forName: name, object: nil, queue: .main) { [weak self] _ in self?.stop() }
        }
        movie.start()
    }

    func stop() {
        guard phase.busy, phase != .saving else { return }
        startingCancelled = phase == .starting
        phase = .saving
        recorder?.stop()
    }

    /// Keep the process alive until the MP4 index and audio track are sealed.
    func finishBeforeQuitting(_ done: @escaping () -> Void) -> Bool {
        guard phase.busy else { return false }
        pendingQuit = done
        stop()
        return true
    }

    private func handle(_ message: WindowMovieEvent) {
        switch message {
        case .running:
            if phase != .saving { phase = .recording }
            return
        case .privacyHold:
            if phase != .saving { phase = .held }
            return
        case let .saved(url, audio, interrupted):
            phase = .saved(url, audio: audio, interrupted: interrupted)
        case let .failed(reason):
            phase = startingCancelled && reason == .noFrames ? .idle : .failed(reason)
        }
        generation = UUID()
        recorder = nil
        let center = NSWorkspace.shared.notificationCenter
        sleepObservers.forEach { center.removeObserver($0) }
        sleepObservers.removeAll()
        if let done = pendingQuit {
            pendingQuit = nil
            done()
        } else if let host, phase != .idle {
            showPanel(in: host, activate: false)
        }
    }

    func dismiss() {
        guard !phase.busy else { return }
        generation = UUID()
        hidePanel()
        host = nil
        phase = .idle
    }

    private func hidePanel() {
        choices = []
        selected = nil
        loading = false
        panel?.orderOut(nil)
        panel?.contentView = nil
        panel = nil
        OwnWindows.setRecordingPanel(nil)
    }

    private func showPanel(in state: AppState, activate: Bool = true) {
        if let panel {
            if activate { panel.makeKeyAndOrderFront(nil) }
            return
        }
        let size = RecordingPane.size
        let window = RecordingPanel(contentRect: CGRect(origin: .zero, size: size),
                                    styleMask: [.borderless, .nonactivatingPanel], backing: .buffered, defer: false)
        window.dismiss = { [weak self] in self?.dismiss() }
        window.backgroundColor = .clear
        window.isOpaque = false
        window.isReleasedWhenClosed = false
        window.isRestorable = false
        window.isMovable = false
        window.hidesOnDeactivate = false
        window.hasShadow = true
        window.level = .floating
        window.sharingType = .none
        window.isExcludedFromWindowsMenu = true
        window.collectionBehavior = [.moveToActiveSpace, .fullScreenAuxiliary, .ignoresCycle]
        window.title = ECUL10n.choose("Wingpin 单窗口录制", "Wingpin window recording")
        window.contentView = NSHostingView(rootView: RecordingPane(control: self, state: state))
        window.center()
        panel = window
        window.publishBounds()
        if activate { window.makeKeyAndOrderFront(nil) } else { window.orderFrontRegardless() }
    }
}

private final class RecordingPanel: NSPanel {
    var dismiss: () -> Void = {}
    override var canBecomeKey: Bool { true }
    override var canBecomeMain: Bool { false }
    override func cancelOperation(_ sender: Any?) { dismiss() }
    override func performClose(_ sender: Any?) { dismiss() }
    override func sendEvent(_ event: NSEvent) {
        switch event.type {
        case .leftMouseDown, .leftMouseUp, .rightMouseDown, .rightMouseUp,
             .otherMouseDown, .otherMouseUp, .keyDown, .keyUp, .scrollWheel:
            if InjectedInput.isOurs(event.cgEvent) { return }
        default: break
        }
        super.sendEvent(event)
    }

    override func setFrame(_ frameRect: NSRect, display flag: Bool) {
        super.setFrame(frameRect, display: flag)
        if isVisible { publishBounds() }
    }

    func publishBounds() {
        let h = CGDisplayBounds(CGMainDisplayID()).height
        OwnWindows.setRecordingPanel(.init(x: frame.minX, y: h - frame.maxY, width: frame.width, height: frame.height))
    }
}

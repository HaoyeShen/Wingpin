import AppKit
import ArchiveClient
import ArchiveCore
import SwiftUI
import Testing
@testable import ArchiveApp

@MainActor
struct PointerReplyTests {
    @Test func placementRespectsMenuBarDockAndSecondaryScreens() {
        let screens = [CGRect(x: 0, y: 50, width: 1512, height: 902),
                       CGRect(x: -1920, y: -100, width: 1920, height: 1050)]
        let size = CGSize(width: 344, height: 210)
        let mouse = CGPoint(x: 700, y: 322)
        for anchor in [CGPoint(x: 1, y: 52), CGPoint(x: 1511, y: 951), CGPoint(x: -1919, y: -98),
                       CGPoint(x: -1, y: 932), CGPoint(x: 1200, y: 210)] {
            let frame = PointerMessage.placement(tip: CGPoint(x: anchor.x, y: 982 - anchor.y), fallback: mouse,
                                                 primaryTop: 982, visible: screens, size: size)
            #expect(screens[anchor.x < 0 ? 1 : 0].contains(frame))
            #expect(!frame.contains(anchor))
        }
        let fallback = PointerMessage.placement(tip: .zero, fallback: mouse, primaryTop: 982, visible: screens, size: size)
        #expect(fallback.minX == mouse.x + 24)
    }

    @Test func questionStaysDistinctFromRoutineCompletion() {
        #expect(PointerMessage.displayText("  ", kind: .question) == nil)
        #expect(PointerMessage.displayText("已完成。", kind: .answer) == nil)
        #expect(PointerMessage.displayText("DONE", kind: .answer) == nil)
        #expect(PointerMessage.displayText(" 如何选择？ ", kind: .question) == "如何选择？")
        #expect(PointerMessage.displayText("蓝色和绿色可用", kind: .answer) == "蓝色和绿色可用")
        #expect(PointerReplyCard.size(for: String(repeating: "内容\n", count: 400)).height <= 320)
    }

    /// Optional loopback fixture. No screenshots, real key, tap or system input.
    @Test(.enabled(if: ProcessInfo.processInfo.environment["WINGPIN_REPLY_FIXTURE_PORT"] != nil))
    func authenticatedCardRoundTrip() async throws {
        _ = NSApplication.shared
        let env = ProcessInfo.processInfo.environment
        let port = try #require(UInt16(env["WINGPIN_REPLY_FIXTURE_PORT"] ?? ""))
        let root = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        try FileManager.default.createDirectory(at: root, withIntermediateDirectories: true)
        let name = "local.wingpin.test." + UUID().uuidString
        let store = try #require(UserDefaults(suiteName: name))
        let state = AppState(store: store, memory: MemoryStore(directory: root), rehearsal: true,
                             historyStore: HistoryStore(file: root.appendingPathComponent("test.json")))
        let controller = PointerReplyController()
        state.presentPointerMessage = { [weak state] message in
            if let state { controller.present(message, in: state) }
        }
        state.provider = "DeepSeek"
        state.model = "deepseek-flash"
        state.showBuddy = true
        state.recordReadiness = { _ in }
        state.readPermissions = { .init(screenRecording: true, accessibility: true, microphone: .denied) }
        state.consent.accept(state.shownRecipients)
        var cfg = AppState.withoutCapture(SessionConfig(), drawOnScreen: false)
        cfg.ownerToken = try #require(env["WINGPIN_REPLY_FIXTURE_TOKEN"])
        cfg.brainURL = try #require(URL(string: "ws://127.0.0.1:\(port)/v1/session"))
        cfg.mode = .dryRun
        let session = ClientSession(config: cfg)
        state.wire(session)
        state.session = session
        state.status = .connecting
        session.events.disconnected = { _ in }
        defer {
            state.dismissPointerMessage()
            session.close()
            store.removePersistentDomain(forName: name)
            try? FileManager.default.removeItem(at: root)
        }
        func eventually(_ check: () -> Bool) async throws {
            for _ in 0..<250 {
                if check() { return }
                try await Task.sleep(for: .milliseconds(20))
            }
            try #require(check())
        }
        session.start()
        try await eventually { state.status == .connected }
        session.sendText("选择颜色")
        try await eventually { state.pointerMessage?.kind == .question }
        let result = try #require(state.pointerMessage)
        #expect(result.text == "想用哪种颜色？")
        #expect(!session.isExecuting && !session.stopped)
        func card() throws -> NSWindow {
            try #require(NSApp.windows.first { $0.isVisible && $0.contentView is NSHostingView<PointerReplyCard> })
        }
        let panel = try card()
        #expect(!panel.isKeyWindow && panel.sharingType == .none)
        #expect(!OwnWindows.snapshot().takingClicks.isEmpty)
        func editor(_ view: NSView) -> TaskTextView? {
            if let text = view as? TaskTextView { return text }
            for sub in view.subviews { if let match = editor(sub) { return match } }
            return nil
        }
        let content = try #require(panel.contentView)
        try await eventually { editor(content) != nil }
        let input = try #require(editor(content))
        #expect(input.bounds.width > 140 && input.bounds.height > 10)
        if let folder = env["WINGPIN_REPLY_FIXTURE_IMAGES"] {
            for light in [false, true] {
                panel.appearance = NSAppearance(named: light ? .aqua : .darkAqua)
                try await Task.sleep(for: .milliseconds(160))
                let bitmap = try #require(content.bitmapImageRepForCachingDisplay(in: content.bounds))
                content.cacheDisplay(in: content.bounds, to: bitmap)
                let image = try #require(bitmap.representation(using: .png, properties: [:]))
                try image.write(to: URL(fileURLWithPath: folder).appendingPathComponent(light ? "day.png" : "night.png"))
            }
        }
        // Address this synthetic editor only. No posted system event and no focus steal.
        input.string = "蓝色"
        input.didChangeText()
        let key = try #require(NSEvent.keyEvent(with: .keyDown, location: .zero, modifierFlags: [],
            timestamp: 0, windowNumber: panel.windowNumber, context: nil, characters: "\r",
            charactersIgnoringModifiers: "\r", isARepeat: false, keyCode: 36))
        input.keyDown(with: key)
        #expect(state.pointerMessage == nil && !panel.isVisible)
        #expect(state.answerPointerMessage(result.id, text: "不可重发") != nil)
        try await eventually { state.pointerMessage?.kind == .answer }
        #expect(state.pointerMessage?.text == "已选蓝色")
        #expect(state.answer == "已选蓝色")
        #expect(state.tasks.allSatisfy { $0.steps.isEmpty })
        #expect(!state.tasks.contains { $0.title == "蓝色" })
        state.dismissPointerMessage(result.id)
        #expect(state.pointerMessage != nil)
        let second = try card()
        state.showBuddy = false
        #expect(!second.isVisible && state.pointerMessage == nil)
        #expect(OwnWindows.snapshot().takingClicks.isEmpty)
    }
}

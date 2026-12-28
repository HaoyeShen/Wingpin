import AppKit
import ArchiveCore
import SwiftUI
import Testing
@testable import ArchiveClient
@testable import ArchiveApp

@MainActor
struct WindowRecordingTests {
    @Test func inactiveOnLaunchEvenIfPointerSharingIsEnabled() throws {
        let name = "local.wingpin.tests.local-movie." + UUID().uuidString
        let store = try #require(UserDefaults(suiteName: name))
        defer { store.removePersistentDomain(forName: name) }
        store.set(true, forKey: "recordPointer")
        let state = AppState(store: store, rehearsal: true)
        let control = state.windowRecording
        #expect(state.recordPointer && control.phase == .idle)
        #expect(control.selected == nil && control.choices.isEmpty && !control.loading)
        control.start()
        control.stop()
        #expect(!control.finishBeforeQuitting({ Issue.record("Quit should not be deferred") }))
        #expect(control.phase == .idle)
        #expect(!state.letModelSeeArchive)
    }

    @Test func indicatorIsPresentUntilFinalization() {
        typealias P = WindowRecordingControl.Phase
        for phase in [P.starting, .recording, .held, .saving] {
            #expect(phase.busy)
            #expect(!phase.indicator.isEmpty)
            #expect(phase.action != P.idle.action)
        }
        let file = URL(fileURLWithPath: "synthetic.mp4")
        for phase in [P.idle, .choosing, .saved(file, audio: true, interrupted: true), .failed(.sharedAudio)] {
            #expect(!phase.busy)
            #expect(phase.indicator.isEmpty)
        }
        for variant in BrandIcon.allCases {
            let idle = StatusIcon.image(running: false, variant: variant)
            let busy = StatusIcon.image(running: false, variant: variant, recording: true)
            let active = StatusIcon.image(running: true, variant: variant)
            let both = StatusIcon.image(running: true, variant: variant, recording: true)
            #expect(idle.isTemplate && !busy.isTemplate && !both.isTemplate)
            #expect(busy.tiffRepresentation != idle.tiffRepresentation)
            #expect(both.tiffRepresentation != active.tiffRepresentation)
        }
    }

    @Test func injectedInputCannotGrantRecordingConsent() {
        _ = NSApplication.shared
        let input = InjectedInput()
        input.begin()
        defer { input.end() }
        #expect(!WindowRecordingControl.canOpen(input: input))
    }
}

// Pure, opt-in UI fixtures. This does not ask the system to list any windows.
@MainActor
@Test(.enabled(if: ProcessInfo.processInfo.environment["WPIN_MOVIE_FIXTURES"] != nil))
func renderWindowMovieFixtures() throws {
    _ = NSApplication.shared
    let env = ProcessInfo.processInfo.environment
    let folder = URL(fileURLWithPath: try #require(env["WPIN_MOVIE_FIXTURES"]), isDirectory: true)
    let old = ECUL10n.language
    let english = env["ECU_GLASS_LANGUAGE"] == "en"
    if english { ECUL10n.set(.english) }
    defer { if english { ECUL10n.set(old) } }
    let identity = ProcessIdentity(pid: 12345, startSec: 1, startUsec: 2)
    let titles = english ? ["Demo Player · Coral Reef", "Notes · A summer in Lisbon", "Sound Studio · Piano",
                            "Demo Player · A long title that should wrap instead of pushing other controls aside"]
                         : ["演示播放器 · 珊瑚海", "笔记 · 旅行计划", "音乐工作室 · 钢琴练习",
                            "演示播放器 · 这是一条用来验证换行和截断的超长窗口标题，其他控件不应该受到影响"]
    let choices = titles.enumerated().map { index, title in
        WindowRecordingControl.Choice(id: .init(windowID: UInt32(index + 1), owner: identity), label: title)
    }
    let file = URL(fileURLWithPath: "Wingpin-2026-12-24-123456-012ABC.mp4")
    let phases: [(String, WindowRecordingControl.Phase)] = [
        ("select", .choosing), ("saved", .saved(file, audio: true, interrupted: false)),
        ("error", .failed(.sharedAudio)), ("access", .failed(.screenAccess)),
        ("interrupted", .saved(file, audio: false, interrupted: true))
    ]
    for scheme in [ColorScheme.light, .dark] {
        for (name, phase) in phases {
            let size = RecordingPane.size
            let view = RecordingSheet(phase: phase, choices: choices, loading: false,
                selected: .constant(choices[0].id), showPointer: true, recordPointer: .constant(true),
                refresh: {}, start: {}, dismiss: {})
                .environment(\.colorScheme, scheme).environment(\.controlActiveState, .key)
            let path = (scheme == .light ? "light-" : "dark-") + name + ".png"
            try cachedRender(view, size: size, url: folder.appendingPathComponent(path))
        }
    }
}

import Foundation
import Testing
@testable import ArchiveApp

@MainActor
struct PointerRecordingPreferenceTests {
    @Test func optInIsLocalPersistentAndIndependentOfModelSharing() throws {
        let name = "local.wingpin.tests.recording." + UUID().uuidString
        let store = try #require(UserDefaults(suiteName: name))
        defer { store.removePersistentDomain(forName: name) }
        func launch() -> AppState { AppState(store: store, rehearsal: true) }

        let state = launch()
        #expect(!state.recordPointer && !state.overlay.recordsPointer)
        #expect(store.object(forKey: "recordPointer") == nil)
        let original = store.persistentDomain(forName: name) ?? [:]
        state.recordPointer = true
        #expect(state.overlay.recordsPointer)
        #expect(!state.letModelSeeArchive && !state.overlay.visibleToCapture)
        var after = store.persistentDomain(forName: name) ?? [:]
        #expect(after.removeValue(forKey: "recordPointer") as? Bool == true)
        #expect(NSDictionary(dictionary: after).isEqual(to: original))

        let again = launch()
        #expect(again.recordPointer && again.overlay.recordsPointer)
        again.showBuddy = false
        #expect(!again.overlay.model.visible)
        again.recordPointer = false
        #expect(!again.overlay.recordsPointer && !again.showBuddy)
        #expect(!launch().recordPointer)
        #expect(store.object(forKey: "seeArchive") == nil)
    }
}

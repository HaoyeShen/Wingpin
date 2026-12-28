import ApplicationServices
import Foundation
import Testing
@testable import ArchiveClient
import ArchiveCore

@MainActor
@Suite struct ElementRefreshTests {
    @Test func discardsReadsAcrossPrivacyHoldsAndCaptureReplacement() throws {
        var config = SessionConfig()
        config.captureMode = .app
        config.targetApp = "Isolated fixture"
        let session = ClientSession(config: config)
        let display = DisplayGeometry(id: 1, x: 0, y: 0, widthPt: 640, heightPt: 480, scale: 1)
        let mapping = Mapping(shotW: 640, shotH: 480, display: display)
        let source = ScreenCapturer(options: session.configCapture(), clock: session.clock) { _ in }
        session.capturer = source
        source.bound = ProcessIdentity(pid: 123, startSec: 100, startUsec: 0)
        session.lastFrameSeq = 1
        session.recordMapping(mapping, seq: 1)
        let original = try #require(session.elementTableRequest(seq: 1, mapping: mapping))

        session.heldFrames(.focusedUnknown, since: 0)
        #expect(session.elementTableRequest(seq: 1, mapping: mapping) == nil)
        #expect(!session.elementTableRequestIsCurrent(original))
        session.heldFrames(nil, since: 0)
        #expect(!session.elementTableRequestIsCurrent(original))

        let resumed = try #require(session.elementTableRequest(seq: 1, mapping: mapping))
        let replacement = ScreenCapturer(options: session.configCapture(), clock: session.clock) { _ in }
        replacement.bound = source.bound
        session.capturer = replacement
        #expect(!session.elementTableRequestIsCurrent(resumed))
        #expect(session.elementTableRequest(seq: 1, mapping: mapping) != nil)
    }

    @Test func returningToAnOldGeometryDoesNotReviveQueuedReads() throws {
        var config = SessionConfig()
        config.captureMode = .app
        config.targetApp = "Isolated fixture"
        let session = ClientSession(config: config)
        let source = ScreenCapturer(options: session.configCapture(), clock: session.clock) { _ in }
        source.bound = ProcessIdentity(pid: 123, startSec: 100, startUsec: 0)
        session.capturer = source
        let area = DisplayGeometry(id: 1, x: 0, y: 0, widthPt: 640, heightPt: 480, scale: 1)
        let original = Mapping(shotW: 640, shotH: 480, display: area)
        let moved = Mapping(shotW: 320, shotH: 240, display: area)
        session.lastFrameSeq = 1
        session.recordMapping(original, seq: 1)
        let waiting = try #require(session.elementTableRequest(seq: 1, mapping: original))

        session.lastFrameSeq = 2
        session.recordMapping(original, seq: 2)
        #expect(session.elementTableRequestIsCurrent(waiting))
        session.lastFrameSeq = 3
        session.recordMapping(moved, seq: 3)
        session.lastFrameSeq = 4
        session.recordMapping(original, seq: 4)
        #expect(!session.elementTableRequestIsCurrent(waiting))
        #expect(session.elementTableRequest(seq: 4, mapping: original) != nil)
    }

    @Test func equalWireRowsDoNotReuseDifferentControlReferences() {
        let role = "AXButton"
        let info = AXElementInfo(role: role, title: "Fixture", x: 0, y: 0, w: 20, h: 20)
        let snapshot = ElementSnapshot(role: role, name: "Fixture", frame: [0, 0, 20, 20], enabled: true, pid: getpid())
        let first = ElementEntry(info: info, actionable: true, snapshot: snapshot, ref: AXNode.application(pid: getpid()))
        var replaced = first
        replaced.ref = AXNode.systemWide
        #expect(ClientSession.sameAXTableTargets([first], [first]))
        #expect(!ClientSession.sameAXTableTargets([first], [replaced]))
        #expect(ElementOrdering.sameTable([first], [replaced]))
    }
}

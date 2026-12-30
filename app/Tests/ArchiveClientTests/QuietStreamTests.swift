import CoreVideo
import ScreenCaptureKit
import Foundation
import Testing
@testable import ArchiveClient
@testable import ArchiveCore

/// Public #1307: on a quiet 1x external display ScreenCaptureKit sent no
/// callbacks for 8.9 s, and the heartbeat ran only inside a callback. A
/// watchdog now asks for one fresh screenshot when the stream is silent for
/// a whole heartbeat, and handles it like a stream frame.
@Suite struct QuietStreamTests {
    final class Box: @unchecked Sendable {
        var frames: [CapturedFrame] = []
        var asked = 0
        var pending: ((CVPixelBuffer?) -> Void)?
    }

    /// A capturer on SecureFieldMaskTests' 80x60 pt area, nothing to mask,
    /// whose stream and last frame are both `quiet` seconds old.
    func capturer(quiet: Double, answer: Bool = true) throws -> (ScreenCapturer, Box) {
        let box = Box()
        let c = ScreenCapturer(options: CaptureOptions(), clock: SessionClock()) { box.frames.append($0) }
        c.display = SecureFieldMaskTests.area
        c.fullDisplay = SecureFieldMaskTests.area
        c.secureFields = { _ in .mask([]) }
        let now = c.clock.now()
        c.lastCallback = now - quiet
        c.lastSent = now - quiet
        let pb = try SecureFieldMaskTests.white()
        c.snapshot = { cfg, done in
            box.asked += 1
            #expect(cfg.width == 160 && cfg.height == 120)  // the stream's own configuration
            if answer { done(pb) } else { box.pending = done }
        }
        return (c, box)
    }

    /// Wait until what the capture queue was given has run.
    func drain(_ c: ScreenCapturer) { c.queue.sync {} }

    @Test func liveVideoAcceptsOnlyItsConfiguredSizeAndRestoresStillSize() throws {
        var options = CaptureOptions()
        options.mode = .app
        options.targetApp = String(getpid())
        let box = Box()
        let c = ScreenCapturer(options: options, clock: SessionClock()) { box.frames.append($0) }
        let area = DisplayGeometry(id: 1, x: 0, y: 0, widthPt: 640, heightPt: 360, scale: 2)
        c.display = area
        c.fullDisplay = area
        c.bound = try #require(ProcessIdentity.of(getpid()))
        c.displays = { [area] }
        c.appWindows = { _ in [.init(number: 1, frame: CGRect(x:0,y:0,width:640,height:360))] }
        c.secureFields = { _ in .mask([]) }

        func buffer(_ w: Int, _ h: Int) throws -> CVPixelBuffer {
            var pixels: CVPixelBuffer?
            #expect(CVPixelBufferCreate(nil, w, h, kCVPixelFormatType_32BGRA, nil, &pixels) == kCVReturnSuccess)
            return try #require(pixels)
        }

        let still = try buffer(1280, 720)
        let video = try buffer(1024, 576)
        let published = DispatchSemaphore(value: 0)
        let feed = ScreenVideoFeed(marksSequence: true, onFrame: { frame in
            #expect(frame.jpegSequence == 2)
            #expect(frame.mapping.shotW == 1024)
            published.signal()
        }, onEnd: { _ in })
        defer { c.stop() }
        #expect(c.geometry(of: still, displayTime: nil) == area)
        #expect(c.geometry(of: video, displayTime: nil) == nil)
        c.queue.sync {
            c.process(still, status: .complete, displayTime: nil, captured: c.clock.now(), force: true)
        }
        c.setVideoFeed(feed)
        drain(c)
        #expect(c.configuration(for: area).width == 1024)
        #expect(c.configuration(for: area).height == 576)
        #expect(c.geometry(of: video, displayTime: nil) == area)
        #expect(c.geometry(of: still, displayTime: nil) == nil)
        c.queue.sync {
            c.emit(video, width: 1024, height: 576, changed: nil, area: area, captured: c.clock.now(),
                   sendJPEG: false, sendVideo: true)
        }
        #expect(published.wait(timeout: .now() + 2) == .success)
        #expect(box.frames.map(\.width) == [1280, 1024])
        c.regionSince = 100
        #expect(c.geometry(of: video, displayTime: 99) == nil)
        c.setVideoFeed(nil)
        drain(c)
        #expect(c.geometry(of: video, displayTime: 100) == nil)
        #expect(c.geometry(of: still, displayTime: 100) == area)
    }

    @Test func feedbackRetriesOnlyTheMissingPictureAndStopsOnSuccess() throws {
        let (c, box) = try capturer(quiet: 0.1)
        let pb = try SecureFieldMaskTests.white()
        let received = DispatchSemaphore(value: 0)
        c.snapshot = { _, done in
            box.asked += 1
            done(box.asked > 1 ? pb : nil)
            if box.asked == 2 { received.signal() }
        }
        let posted = c.clock.now()
        c.requestFeedbackFrame(after: posted)
        #expect(received.wait(timeout: .now() + 2) == .success)
        drain(c)
        #expect(box.frames.count == 1 && box.asked == 2)
        #expect((box.frames.first?.captured ?? -1) > posted)
    }

    @Test func aStoppedRequestCannotProduceDelayedFeedback() throws {
        let (c, box) = try capturer(quiet: 0.1)
        let barrier = DispatchSemaphore(value: 0)
        c.requestFeedbackFrame(after: c.clock.now() + 0.01)
        c.finishFeedback()
        c.queue.asyncAfter(deadline: .now() + 0.09) { barrier.signal() }
        #expect(barrier.wait(timeout: .now() + 2) == .success)
        #expect(box.asked == 0 && box.frames.isEmpty)
    }

    @Test func aSilentStreamGetsAFreshPictureAsAHeartbeat() throws {
        let (c, box) = try capturer(quiet: 1.5)
        let before = c.clock.now()
        c.quietTick()
        drain(c)
        #expect(box.asked == 1)
        let frame = try #require(box.frames.first)
        // Dated no earlier than the request: new pixels, not an old frame re-stamped.
        let captured = try #require(frame.captured)
        #expect(captured >= before && captured <= frame.ts)
        #expect(c.framesSeen == 1 && c.framesSent == 1)
        // Sent just now: no second request until another heartbeat passes.
        c.quietTick()
        drain(c)
        #expect(box.asked == 1 && box.frames.count == 1)
    }

    @Test func aStreamThatCallsBackOrJustSentNeedsNoSnapshot() throws {
        let (c, box) = try capturer(quiet: 1.5)
        c.lastCallback = c.clock.now()  // idle callbacks keep coming
        c.quietTick()
        let (d, dbox) = try capturer(quiet: 1.5)
        d.lastSent = d.clock.now()  // a frame just went out
        d.quietTick()
        let (e, ebox) = try capturer(quiet: 0.2)  // under a heartbeat
        e.quietTick()
        drain(c); drain(d); drain(e)
        #expect(box.asked == 0 && dbox.asked == 0 && ebox.asked == 0)
    }

    @Test func oneRequestAtATimeAndACallbackMeanwhileWins() throws {
        let (c, box) = try capturer(quiet: 1.5, answer: false)
        c.quietTick()
        c.quietTick()  // still waiting for the first
        #expect(box.asked == 1)
        let pb = try SecureFieldMaskTests.white()
        c.lastCallback = c.clock.now()  // the stream spoke while the snapshot was taken
        box.pending?(pb)
        drain(c)
        #expect(box.frames.isEmpty && !c.snapshotPending)
    }

    @Test func theSnapshotGoesThroughTheSameMaskAndHolds() throws {
        let (c, box) = try capturer(quiet: 1.5)
        c.secureFields = { _ in .hold(.focusedUnknown) }
        c.quietTick()
        drain(c)
        #expect(box.asked == 1 && box.frames.isEmpty)  // held like any frame
        let (s, sbox) = try capturer(quiet: 1.5)
        s.stop()
        s.quietTick()
        drain(s)
        #expect(sbox.asked == 0 && sbox.frames.isEmpty)
        // A snapshot that failed sends nothing and allows the next try.
        let (f, fbox) = try capturer(quiet: 1.5)
        f.snapshot = { _, done in fbox.asked += 1; done(nil) }
        f.quietTick()
        drain(f)
        #expect(fbox.asked == 1 && fbox.frames.isEmpty && !f.snapshotPending)
    }
}

extension QuietStreamTests {
    @Test func stepSendsOneFreshMaskedFrameEvenIfTinyChangesEscapeTheGate() throws {
        let (c, box) = try capturer(quiet: 0.01)
        let posted = c.clock.now()
        c.takeSnapshot(after: posted)
        drain(c)
        #expect(box.asked == 1 && box.frames.count == 1)
        #expect((box.frames.first?.captured ?? -1) >= posted)
        c.takeSnapshot(after: posted)
        drain(c)
        #expect(box.asked == 1)
        c.takeSnapshot(after: c.clock.now())
        drain(c)
        #expect(box.frames.count == 2)
    }

    @Test func stepRespectsHoldsAndChangingDisplay() throws {
        let (c, box) = try capturer(quiet: 0.02)
        c.secureFields = { _ in .hold(.focusedUnknown) }
        c.takeSnapshot(after: c.clock.now())
        drain(c)
        #expect(box.asked == 1 && box.frames.isEmpty)
        let (d, pending) = try capturer(quiet: 0.05, answer: false)
        d.takeSnapshot(after: d.clock.now())
        d.filterGeneration += 1
        pending.pending?(try SecureFieldMaskTests.white())
        drain(d)
        #expect(pending.frames.isEmpty)
    }
}

extension QuietStreamTests {
    @Test func interruptedStreamsDropOldSnapshotsUntilARealFrameArrives() throws {
        for status: SCFrameStatus in [.blank, .suspended, .stopped] {
            let (c, box) = try capturer(quiet: 2, answer: false)
            let pb = try SecureFieldMaskTests.white()
            defer { c.stop() }
            var invalidated = 0
            c.onPreviewInvalidated = { invalidated += 1 }
            c.process(pb, status: .complete, displayTime: nil, captured: 0, force: true)
            let issued = try #require(c.inputRevision)
            c.takeSnapshot(after: 0.01)
            try #require(box.pending != nil)
            c.process(pb, status: status, displayTime: nil, captured: 0.02, force: true)
            #expect(c.inputRevision != issued && invalidated == 1)
            box.pending?(pb)
            drain(c)
            c.process(pb, status: .idle, displayTime: nil, captured: 0.025, force: true)
            c.takeSnapshot()
            #expect(box.frames.count == 1 && box.asked == 1 && !c.snapshotPending)
            c.process(pb, status: .complete, displayTime: nil, captured: 0.03, force: true)
            #expect(box.frames.count == 2 && box.frames.last?.inputRevision != issued)
        }
    }

    @Test func queuedImageCannotSurvivePrivacyHoldOrEqualSizedCropMove() throws {
        for hold in [false, true] {
            let (c, box) = try capturer(quiet: 2, answer: false)
            defer { c.stop() }
            let pb = try SecureFieldMaskTests.white()
            c.takeSnapshot(after: 0.01)
            try #require(box.pending != nil)
            if hold {
                c.secureFields = { _ in .hold(.focusedUnknown) }
                #expect(c.maskFields(.app(123)) == nil)
                c.secureFields = { _ in .mask([]) }
            } else {
                c.display.x += 32
            }
            box.pending?(pb)
            drain(c)
            #expect(box.frames.isEmpty && !c.snapshotPending)
            c.takeSnapshot(after: 0.02)
            box.pending?(pb)
            drain(c)
            #expect(box.frames.count == 1)
        }
    }

    @Test func interruptedStreamRequestsRestartAfterDelayUnlessCompleteFrameArrives() throws {
        let (c, _) = try capturer(quiet: 2)
        defer { c.stop() }
        c.interruptedRecoveryDelay = 0.05
        let stopped = DispatchSemaphore(value: 0)
        var reasons: [String] = []
        c.onStreamStopped = { reasons.append($0); stopped.signal() }
        let pb = try SecureFieldMaskTests.white()
        c.queue.sync { c.process(pb, status: .stopped, displayTime: nil, captured: 0.02, force: true) }
        #expect(stopped.wait(timeout: .now() + 1) == .success)
        #expect(c.needsRestart && reasons.count == 1)

        // When a complete frame arrives before the delay expires, no restart is requested.
        let (recovered, _) = try capturer(quiet: 2)
        defer { recovered.stop() }
        recovered.interruptedRecoveryDelay = 0.08
        var unexpectedRestart = 0
        recovered.onStreamStopped = { _ in unexpectedRestart += 1 }
        recovered.queue.sync {
            recovered.process(pb, status: .suspended, displayTime: nil, captured: 0.02, force: true)
            recovered.process(pb, status: .complete, displayTime: nil, captured: 0.03, force: true)
        }
        let barrier = DispatchSemaphore(value: 0)
        recovered.queue.asyncAfter(deadline: .now() + 0.14) { barrier.signal() }
        #expect(barrier.wait(timeout: .now() + 1) == .success)
        #expect(!recovered.needsRestart && unexpectedRestart == 0)
    }

    @Test func refreshRequestWhileInterruptedTriggersImmediateRestart() throws {
        let (c, _) = try capturer(quiet: 2)
        defer { c.stop() }
        c.interruptedRecoveryDelay = 10
        let restarted = DispatchSemaphore(value: 0)
        var reason = ""
        c.onStreamStopped = { reason = $0; restarted.signal() }
        let pb = try SecureFieldMaskTests.white()
        c.queue.sync { c.process(pb, status: .suspended, displayTime: nil, captured: 0.02, force: true) }
        #expect(!c.needsRestart)
        c.requestFeedbackFrame(after: c.clock.now(), fallback: true)
        #expect(restarted.wait(timeout: .now() + 1) == .success)
        #expect(c.needsRestart && reason.contains("refresh"))
    }

    @Test func snapshotTimeoutUnblocksPendingAndRestartsSilentStream() throws {
        let (c, box) = try capturer(quiet: 2, answer: false)
        defer { c.stop() }
        c.snapshotTimeout = 0.04
        let restarted = DispatchSemaphore(value: 0)
        c.onStreamStopped = { _ in restarted.signal() }
        c.queue.sync { c.takeSnapshot() }
        #expect(box.asked == 1 && c.snapshotPending)
        let firstDone = DispatchSemaphore(value: 0)
        c.queue.asyncAfter(deadline: .now() + 0.08) { firstDone.signal() }
        #expect(firstDone.wait(timeout: .now() + 1) == .success)
        #expect(!c.snapshotPending && !c.needsRestart)
        // A second timed-out snapshot on a silent stream triggers stream restart.
        c.queue.sync { c.takeSnapshot() }
        #expect(restarted.wait(timeout: .now() + 1) == .success)
        #expect(c.needsRestart)
    }

    @Test func feedbackHoldReportsPromptlyWhileHubWaits() throws {
        let (c, _) = try capturer(quiet: 0.1)
        defer { c.stop() }
        c.holdReportAfter = 2.0
        c.feedbackHoldReportAfter = 0.03
        var reports: [SecureFieldMask.Hold?] = []
        let reported = DispatchSemaphore(value: 0)
        c.onHold = { why, _ in
            reports.append(why)
            if why != nil { reported.signal() }
        }
        c.secureFields = { _ in .hold(.webFieldUnknown) }
        c.requestFeedbackFrame(after: c.clock.now(), fallback: true)
        #expect(reported.wait(timeout: .now() + 1) == .success)
        #expect(reports == [.webFieldUnknown])
    }

    @Test func inFlightNonFeedbackSnapshotDoesNotDropNewerFeedbackRequest() throws {
        let (c, box) = try capturer(quiet: 1.5, answer: false)
        defer { c.stop() }
        let pb = try SecureFieldMaskTests.white()
        let secondReady = DispatchSemaphore(value: 0)
        c.snapshot = { _, done in
            box.asked += 1
            if box.asked == 1 {
                box.pending = done
            } else {
                done(pb)
                secondReady.signal()
            }
        }
        c.queue.sync { c.quietTick() }
        #expect(box.asked == 1 && c.snapshotPending)
        let posted = c.clock.now() + 0.005
        c.requestFeedbackFrame(after: posted)
        drain(c)
        // Finish the older quiet snapshot; pending feedback must immediately trigger a fresh snapshot.
        box.pending?(pb)
        #expect(secondReady.wait(timeout: .now() + 1) == .success)
        drain(c)
        #expect(box.asked >= 2 && box.frames.contains { ($0.captured ?? -1) > posted })
    }
}

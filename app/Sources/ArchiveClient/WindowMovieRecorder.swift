import AppKit
import ArchiveCore
import AVFoundation
import CoreImage
@preconcurrency import ScreenCaptureKit

/// An independent local recording. Never capture a display, even temporarily.
/// A desktop-independent window filter selects exactly one window for video
/// and its owning application for audio. No microphone or network output.
public final class WindowMovieRecorder: NSObject, SCStreamOutput, SCStreamDelegate, @unchecked Sendable {
    private let target: RecordingTarget
    private let directory: URL
    private let overlay: OverlayController
    private let event: (WindowMovieEvent) -> Void
    private let queue = DispatchQueue(label: "wingpin.local-movie", qos: .userInitiated)
    private let revoked = NSLock()
    private var stoppedAt: CMTime?
    private var stopTime: CMTime? { revoked.withLock { stoppedAt } }
    private var now: CMTime { CMClockGetTime(CMClockGetHostTimeClock()) }

    // All subsequent mutable state belongs to queue.
    private let fields: SecureFieldMask
    private var stream: SCStream?
    private var timer: DispatchSourceTimer?
    private var movie: WindowMovieFile?
    private var canvas = CGSize.zero
    private var ending = false
    private var pendingRender = false
    private var began = CMTime.invalid
    private var holding: Bool?
    private var audioAllowedAfter: CMTime?
    private var lastVerified: CMTime?
    private var pendingAudio: [CMSampleBuffer] = []
    private var lastRefresh = CMTime.invalid
    private var lastBlack = CMTime.invalid
    private var lastPointer = false
    private var revision = 0

    private struct Source {
        let raw: CIImage
        let layout: WindowMovieGeometry
        let time: CMTime
        var initialMask: [CGRect]?
    }
    private var source: Source?

    public convenience init(target: RecordingTarget, directory: URL, overlay: OverlayController,
                            event: @escaping (WindowMovieEvent) -> Void) {
        self.init(target: target, directory: directory, overlay: overlay, fields: SecureFieldMask(), event: event)
    }

    init(target: RecordingTarget, directory: URL, overlay: OverlayController,
         fields: SecureFieldMask, event: @escaping (WindowMovieEvent) -> Void) {
        self.target = target
        self.directory = directory
        self.overlay = overlay
        self.fields = fields
        self.event = event
    }

    public func start() {
        // Include window resolution in the start deadline.
        queue.asyncAfter(deadline: .now() + 10) { [weak self] in
            guard let self, !self.ending, self.timer == nil else { return }
            self.finish(error: .unavailable)
        }
        Task { [self] in
            do {
                let window = try await target.resolve()
                queue.async { self.begin(window) }
            } catch {
                let failure = (error as? WindowMovieError) ?? .unavailable
                queue.async { self.finish(error: failure) }
            }
        }
    }

    public func stop() {
        let stamp = now
        let first = revoked.withLock {
            guard stoppedAt == nil else { return false }
            stoppedAt = stamp
            return true
        }
        if first { queue.async { self.finish() } }
    }

    private func publish(_ message: WindowMovieEvent) {
        DispatchQueue.main.async { [event] in event(message) }
    }

    static func configuration(canvas: CGSize) -> SCStreamConfiguration {
        let c = SCStreamConfiguration()
        c.width = Int(canvas.width)
        c.height = Int(canvas.height)
        c.minimumFrameInterval = CMTime(value: 1, timescale: 30)
        c.queueDepth = 4
        c.pixelFormat = kCVPixelFormatType_32BGRA
        c.scalesToFit = true
        c.preservesAspectRatio = true
        c.ignoreShadowsSingleWindow = true
        c.ignoreGlobalClipSingleWindow = true
        c.showsCursor = false
        c.capturesAudio = true
        c.sampleRate = 48_000
        c.channelCount = 2
        c.excludesCurrentProcessAudio = true
        if #available(macOS 14.2, *) { c.includeChildWindows = false }
        if #available(macOS 15, *) { c.captureMicrophone = false; c.showMouseClicks = false }
        return c
    }

    private func begin(_ window: SCWindow) {
        guard !ending, stream == nil else { return }
        guard stopTime == nil else { finish(); return }
        guard target.currentFrame() != nil, window.windowID == target.windowID,
              window.owningApplication?.processID == target.owner.pid else { finish(error: .closed); return }
        let filter = SCContentFilter(desktopIndependentWindow: window)
        canvas = WindowMovieGeometry.outputSize(points: window.frame.size, scale: CGFloat(filter.pointPixelScale))
        let s = SCStream(filter: filter, configuration: Self.configuration(canvas: canvas), delegate: self)
        do {
            try s.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
            try s.addStreamOutput(self, type: .audio, sampleHandlerQueue: queue)
        } catch { finish(error: .unavailable); return }
        stream = s
        s.startCapture { [weak self, weak s] error in
            guard let self, let s else { return }
            self.queue.async {
                guard self.stream === s, !self.ending, self.stopTime == nil else {
                    s.stopCapture(completionHandler: nil)
                    return
                }
                if error != nil { self.finish(error: .unavailable); return }
                self.startTimer()
            }
        }
    }

    private func startTimer() {
        do { movie = try WindowMovieFile(directory: directory, canvas: canvas) }
        catch { finish(error: error as? WindowMovieError ?? .saveFailed); return }
        began = now
        // A static source window may produce no new frames. The pointer still
        // moves, so use a bounded compositor clock independent of SCStream.
        let clock = DispatchSource.makeTimerSource(queue: queue)
        clock.schedule(deadline: .now(), repeating: .nanoseconds(33_333_333), leeway: .milliseconds(2))
        clock.setEventHandler { [weak self] in autoreleasepool { self?.tick() } }
        timer = clock
        clock.resume()
    }

    public func stream(_ stream: SCStream, didStopWithError error: Error) {
        queue.async {
            guard stream === self.stream else { return }
            self.finish(error: .unavailable)
        }
    }

    public func stream(_ stream: SCStream, didOutputSampleBuffer sample: CMSampleBuffer, of type: SCStreamOutputType) {
        guard self.stream === stream, !ending, stopTime == nil, sample.isValid else { return }
        if type == .audio {
            guard let floor = audioAllowedAfter, sample.presentationTimeStamp >= floor else { return }
            // Release audio only after a subsequent successful privacy check.
            // Bound the backlog even if the main thread is temporarily busy.
            if pendingAudio.count >= 24 { pendingAudio.removeFirst() }
            pendingAudio.append(sample)
            return
        }
        guard type == .screen else { return }
        guard let a = (CMSampleBufferGetSampleAttachmentsArray(sample, createIfNecessary: false)
                       as? [[SCStreamFrameInfo: Any]])?.first,
              let raw = a[.status] as? Int, let status = SCFrameStatus(rawValue: raw) else { hold(); return }
        switch status {
        case .idle, .started: return
        case .stopped: finish(error: .closed); return
        case .complete: break
        default: hold(); return
        }
        func rect(_ key: SCStreamFrameInfo) -> CGRect? {
            (a[key] as? NSDictionary).flatMap { CGRect(dictionaryRepresentation: $0) }
        }
        if #available(macOS 14.2, *), let presenter = rect(.presenterOverlayContentRect), !presenter.isEmpty {
            hold()
            return
        }
        guard let window = rect(.screenRect), let content = rect(.contentRect), let scale = a[.scaleFactor] as? CGFloat,
              let layout = WindowMovieGeometry(window: window, contentRect: content, scale: scale, canvas: canvas),
              let buffer = sample.imageBuffer, CVPixelBufferGetWidth(buffer) == Int(canvas.width),
              CVPixelBufferGetHeight(buffer) == Int(canvas.height), sample.presentationTimeStamp.isNumeric else {
            hold()
            return
        }
        source = Source(raw: CIImage(cvPixelBuffer: buffer), layout: layout, time: sample.presentationTimeStamp)
    }

    private func tick() {
        guard !ending, !pendingRender, stopTime == nil, let movie else { return }
        guard let current = target.currentFrame() else { finish(error: .closed); return }
        let time = now
        guard var frame = source else {
            if (time - began).seconds > 1 { hold() }
            return
        }
        guard frame.layout.matches(current),
              frame.initialMask != nil || (time - frame.time).seconds <= 0.5 else { hold(); return }
        guard let secure = fields.recordingMask(pid: target.owner.pid, window: current) else { hold(); return }
        let firstUse = frame.initialMask == nil
        if firstUse {
            frame.initialMask = secure
            source = frame
        }
        let previous = lastVerified
        lastVerified = time
        if previous.map({ (time - $0).seconds > 0.25 }) ?? true {
            pendingAudio.removeAll()
            audioAllowedAfter = time
        }
        guard stopTime == nil else { return }
        let ticket = revision
        let layout = frame.layout
        let known = frame.initialMask ?? []
        let masks = known == secure ? secure : known + secure
        let mayReuse = !firstUse && known == secure && !lastPointer && holding == false &&
            movie.lastVideo.map { (time - $0).seconds < 0.5 } == true
        let raw = frame.raw
        pendingRender = true
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            let pointer = self.overlay.moviePointer(in: layout.window, scale: layout.backingScale)
            self.queue.async {
                self.pendingRender = false
                guard !self.ending, self.stopTime == nil, ticket == self.revision else { return }
                guard (self.now - time).seconds <= 0.25 else { self.hold(); return }
                do {
                    if !mayReuse || pointer != nil {
                        let safe = layout.composite(raw, fields: masks, pointer: pointer)
                        guard try movie.appendFrame(safe, at: time) else { return }
                    }
                    self.lastPointer = pointer != nil
                    try self.flushAudio(until: time)
                    if self.holding != false { self.holding = false; self.publish(.running) }
                } catch { self.finish(error: error as? WindowMovieError ?? .saveFailed) }
            }
        }
    }

    private func flushAudio(until verified: CMTime) throws {
        guard let start = audioAllowedAfter, let movie else { return }
        while let next = pendingAudio.first {
            let t = next.presentationTimeStamp
            let duration = next.duration
            guard t.isNumeric, duration.isNumeric, duration.seconds > 0 else { pendingAudio.removeFirst(); continue }
            if t + duration > verified { break }
            pendingAudio.removeFirst()
            if t >= start && (verified - t).seconds < 0.5 { try movie.appendAudio(next) }
        }
        if pendingAudio.isEmpty {
            try movie.silence(through: verified - CMTime(value: 1, timescale: 4))
        }
    }

    /// Drop the unsafe source forever, along with queued audio. Do not show
    /// the last visible frame throughout a hold or reuse it on recovery.
    private func hold() {
        source = nil
        revision &+= 1
        audioAllowedAfter = nil
        lastVerified = nil
        pendingAudio.removeAll()
        guard !ending, let movie, stopTime == nil else { return }
        let time = now
        if holding != true {
            holding = true
            lastRefresh = .invalid
            lastBlack = .invalid
            publish(.privacyHold)
        }
        if movie.lastVideo != nil && (!lastBlack.isNumeric || (time - lastBlack).seconds >= 0.3) {
            let black = CIImage(color: .black).cropped(to: CGRect(origin: .zero, size: canvas))
            do {
                if try movie.appendFrame(black, at: time) { lastBlack = time }
                try movie.silence(through: time)
            } catch { finish(error: error as? WindowMovieError ?? .saveFailed); return }
        }
        if !lastRefresh.isNumeric || (time - lastRefresh).seconds >= 1 {
            lastRefresh = time
            stream?.updateConfiguration(Self.configuration(canvas: canvas), completionHandler: nil)
        }
    }

    static func sealTime(stopTime: CMTime?, holding: Bool?, lastVideo: CMTime?, audioEnd: CMTime?, now: CMTime) -> CMTime {
        if let stopTime, holding != true { return stopTime }
        guard let lastVideo else { return stopTime ?? now }
        guard let audioEnd else { return lastVideo }
        return max(lastVideo, audioEnd)
    }

    private func finish(error: WindowMovieError? = nil) {
        guard !ending else { return }
        ending = true
        timer?.cancel()
        timer = nil
        let s = stream
        stream = nil
        s?.stopCapture(completionHandler: nil)
        source = nil
        pendingAudio.removeAll()
        guard let output = movie else { publish(.failed(error ?? .noFrames)); return }
        movie = nil
        if output.lastVideo == nil || error == .saveFailed || error == .audioFailed {
            output.cancel()
            publish(.failed(error ?? .noFrames))
            return
        }
        let end = Self.sealTime(stopTime: stopTime, holding: holding, lastVideo: output.lastVideo,
                                audioEnd: output.audioEnd, now: now)
        output.finish(at: end, interrupted: error != nil) { [self] in publish($0) }
    }
}

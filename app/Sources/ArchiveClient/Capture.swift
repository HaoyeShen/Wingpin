import CoreImage
import CoreMedia
import Foundation
import ArchiveCore
import ImageIO
import ScreenCaptureKit
import UniformTypeIdentifiers

/// One encoded screen frame, ready for the wire.
public struct CapturedFrame: Sendable {
    public var jpeg: Data
    public var seq: UInt32
    public var ts: Double
    public var width: Int
    public var height: Int
    /// The screen area this frame shows: the whole display, or (when cropped
    /// to the target app) the app's windows, as a display-like geometry so
    /// `Mapping` works unchanged.
    public var display: DisplayGeometry
    public var changedRect: [Int]?
    public var cropped = false
    /// Target-app capture: how many of the app's windows the frame shows.
    public var windows: Int?
    /// When ScreenCaptureKit captured the pixels (session clock, at most `ts`);
    /// nil when unknown, e.g. the gray placeholder frame.
    public var captured: Double?
    // Local only. A queued callback must not revive a revoked capture.
    var inputRevision: UInt64 = 0
    var inputWindows: [ProcessMouse.Hit]?

    public var mapping: Mapping { Mapping(shotW: width, shotH: height, display: display) }
    public var meta: FrameMeta {
        FrameMeta(seq: seq, width: width, height: height, display: display.id, scale: display.scale, changedRect: changedRect,
                  region: cropped ? [display.x, display.y, display.widthPt, display.heightPt] : nil, windows: windows,
                  captured: captured.map { min($0, ts) })
    }
}

public struct CaptureOptions: Sendable {
    public var maxFPS: Double = 4
    /// Short bursts during active input only. All filters and masks still run.
    public var gameMode = true
    public var showSystemPointer = false
    public var maxEdge: Int = 1280
    public var jpegQuality: Double = 0.7
    public var videoWidth: Int = 1024
    public var videoHeight: Int = 664
    public var videoBitrate: Int = 2_719_000

    public mutating func apply(_ quality: CaptureQuality) {
        maxEdge = quality.maxEdge
        jpegQuality = quality.jpegQuality
        videoWidth = quality.videoWidth
        videoHeight = quality.videoHeight
        videoBitrate = quality.videoBitrate
    }
    /// Send at least one frame this often even when nothing changed (s).
    public var heartbeat: Double = 1.0
    /// Let the model see Wingpin's own windows (overlay, popover).
    public var includeOwnWindows = false
    /// `screen`: the whole display, every window. `app` (Private mode): only
    /// `targetApp`'s windows, masked; nothing at all without a target app.
    public var mode: CaptureMode = .defaultMode
    /// The app input is aimed at (name, bundle id or pid). In `app` mode
    /// only its windows are captured, at their screen positions.
    public var targetApp: String?
    /// Private mode with a target app: mask, crop and bind to its process.
    public var guardsFrames: Bool { mode.guardsFrames(targetApp: targetApp) }
    /// How long a just-launched target app gets to appear on screen.
    public var targetWait: Double = 5
    /// With a target app, crop frames to the bounding box of its windows
    /// instead of sending the whole display with everything else black.
    /// Fewer pixels to encode and upload, fewer image tokens, and larger
    /// targets for the model to point at. The window mask still applies.
    public var cropToTarget = true
    public var displayID: CGDirectDisplayID = CGMainDisplayID()
    public init() {}
}

/// Continuous ScreenCaptureKit capture of one display, change-gated by
/// SCFrameStatus plus a cheap luma diff, downscaled, JPEG, session-clock
/// timestamped, with strictly increasing sequence numbers.
public final class ScreenCapturer: NSObject, SCStreamOutput, SCStreamDelegate {
    public let options: CaptureOptions
    private var showSystemPointer: Bool
    private var cursorChangePending = false
    private(set) var gameMode: Bool
    let clock: SessionClock
    let onFrame: (CapturedFrame) -> Void
    public var onError: ((String) -> Void)?
    /// Fired when the underlying SCStream stops or cannot recover on its own
    /// (sleep/wake, display reconfiguration, persistent interruption, or repeated
    /// snapshot failures), so the session can recreate the stream with the same
    /// scope, bindings, and privacy masks.
    public var onStreamStopped: ((String) -> Void)?
    /// Diagnostics (target window changes, region switches), logged only,
    /// never sent to the brain.
    public var onLog: ((String) -> Void)?
    var stream: SCStream?
    let queue = DispatchQueue(label: "ex_c_use.capture", qos: .userInitiated)
    var gate = FrameGate()
    var seq: UInt32 = 0
    var lastSent: Double = -1
    private var lastJPEGMapping: Mapping?
    let ci = CIContext(options: [.cacheIntermediates: false])
    var display: DisplayGeometry
    public private(set) var framesSeen = 0
    public private(set) var framesSent = 0

    public init(options: CaptureOptions, clock: SessionClock, onFrame: @escaping (CapturedFrame) -> Void) {
        self.options = options
        showSystemPointer = options.showSystemPointer
        self.gameMode = options.gameMode
        self.clock = clock
        self.onFrame = onFrame
        self.display = Displays.geometry(for: options.displayID)
        self.fullDisplay = display
    }

    public static var hasPermission: Bool { CGPreflightScreenCaptureAccess() }

    /// The running process for `targetApp`: a pid, or the same lookup the
    /// executor uses (bundle id, then name), so capture and input agree on
    /// one process even when a second instance of the app is running.
    static func targetProcess(_ target: String) -> NSRunningApplication? {
        if let pid = Int32(target) { return NSRunningApplication(processIdentifier: pid) }
        return Apps.find(target)
    }

    /// The target's SCRunningApplication, matched by pid, when that process
    /// has a normal window on screen (all of its windows are searched).
    static func capturableApp(pid: pid_t, in content: SCShareableContent) -> SCRunningApplication? {
        let wins = content.windows.compactMap { w in
            w.owningApplication.map { CaptureSource.Window(pid: $0.processID, onScreen: w.isOnScreen, layer: w.windowLayer) }
        }
        guard CaptureSource.capturable(pid: pid, windows: wins) else { return nil }
        return content.applications.first { $0.processID == pid }
    }

    private static let startupContentRead = CaptureStartRead<SCShareableContent>()
    static var startupContentPending: Bool { startupContentRead.isPending }

    private static func initialShareableContent() async throws -> SCShareableContent {
        try await startupContentRead.read(timeout: .seconds(6)) { complete in
            SCShareableContent.getExcludingDesktopWindows(false, onScreenWindowsOnly: false) { content, error in
                if let content { complete(.success(content)) }
                else { complete(.failure(error ?? stoppedError)) }
            }
        }
    }

    public func start() async throws {
        wireMaskLog()
        var content = try await Self.initialShareableContent()
        // A just-launched app can take a moment to appear in the shareable
        // content. Wait for it; never fall back to the whole display, or the
        // model would see everything else on screen.
        var targetApp: SCRunningApplication?
        var running: NSRunningApplication?
        if options.mode == .app, let target = options.targetApp {
            let deadline = Date().addingTimeInterval(options.targetWait)
            while true {
                running = Self.targetProcess(target)
                if let pid = running?.processIdentifier { targetApp = Self.capturableApp(pid: pid, in: content) }
                if targetApp != nil || !(Date() < deadline) { break }  // `<` only: see #1167
                try await Task.sleep(nanoseconds: 250_000_000)
                content = try await Self.initialShareableContent()
            }
        }
        if stopped { throw Self.stoppedError }  // stop() during the startup wait
        let plan = CaptureSource.choose(mode: options.mode, targetApp: options.targetApp, appCapturable: targetApp != nil)
        if plan == .refuse {
            let why = options.targetApp.map { "target app '\($0)' has no capturable window; not capturing anything else" }
                ?? "Private mode needs an app to share; not capturing anything"
            throw NSError(domain: "Wingpin", code: 2, userInfo: [NSLocalizedDescriptionKey: why])
        }
        // With a target app, capture the display that holds its first
        // on-screen window (it may live on a secondary display).
        var displayID = options.displayID
        if let app = targetApp, let w = content.windows.first(where: {
            $0.owningApplication?.processID == app.processID && $0.isOnScreen && $0.windowLayer == 0
        }), let d = content.displays.first(where: { $0.frame.contains(CGPoint(x: w.frame.midX, y: w.frame.midY)) }) {
            displayID = d.displayID
        }
        guard let scDisplay = content.displays.first(where: { $0.displayID == displayID }) ?? content.displays.first else {
            throw NSError(domain: "Wingpin", code: 1, userInfo: [NSLocalizedDescriptionKey: "no display to capture"])
        }
        fullDisplay = Displays.geometry(for: scDisplay.displayID)
        display = fullDisplay
        let me = ProcessInfo.processInfo.processIdentifier
        let filter: SCContentFilter
        switch plan {
        case .targetApp:
            // Bind to this process instance (pid + start time) for the whole
            // capture; a later owner of the same pid is never captured.
            guard let app = targetApp, let id = ProcessIdentity.of(app.processID) else { throw Self.stoppedError }
            filter = Self.appFilter(scDisplay, app: app)
            bound = id
            // Crop only here, to the process matched and bound above.
            if options.cropToTarget {
                targetPID = id.pid
                if let r = Self.appRegion(pid: id.pid, in: fullDisplay) { display = r }
                onLog?("capture region \(Self.describe(display)); windows: \(Self.regionWindows(pid: id.pid))")
            }
        case .display:
            // Whole display: only in screen mode, never in Private mode.
            guard options.mode == .screen else { throw Self.stoppedError }
            filter = Self.displayFilter(scDisplay, content: content, includeOwn: options.includeOwnWindows, me: me)
            followDrawLayer(scDisplay)
        case .refuse:
            throw Self.stoppedError  // handled above; never capture on refuse
        }
        let s = SCStream(filter: filter, configuration: configuration(for: display), delegate: self)
        try s.addStreamOutput(self, type: .screen, sampleHandlerQueue: queue)
        if stopped { throw Self.stoppedError }
        try await s.startCapture()
        stream = s
        lastRegionCheck = clock.now()
        queue.async { [self] in
            snapshotFilter = filter
            lastCallback = clock.now()
            if !stopped { startWatchdog() }
        }
        if stopped { stop() }  // stop() raced the asynchronous start
    }

    static let stoppedError = NSError(domain: "Wingpin", code: 3, userInfo: [NSLocalizedDescriptionKey: "capture stopped"])

    /// Set once by stop() (or when the bound process goes away); no frame is
    /// emitted afterwards.
    private let stopLock = NSLock()
    private var _stopped = false
    // Increment before the main-queue preview notification. The input
    // worker can still be running while the main thread is busy.
    private var _inputRevision: UInt64 = 0
    var inputRevision: UInt64? {
        stopLock.withLock { _stopped ? nil : _inputRevision }
    }
    var stopped: Bool {
        stopLock.lock(); defer { stopLock.unlock() }
        return _stopped
    }

    var fullDisplay: DisplayGeometry
    var targetPID: pid_t?
    var lastRegionCheck: Double = 0

    private func configuredFrameSize(for area: DisplayGeometry) -> (Int, Int) {
        let maxEdge = (videoFeed?.active == true) ? min(options.maxEdge, options.videoWidth) : options.maxEdge
        return Mapping.frameSize(widthPt: area.widthPt, heightPt: area.heightPt, scale: area.scale, maxEdge: maxEdge)
    }

    /// `full`: the display the stream captures (default: the current one).
    func configuration(for area: DisplayGeometry, full: DisplayGeometry? = nil) -> SCStreamConfiguration {
        let full = full ?? fullDisplay
        let cfg = SCStreamConfiguration()
        let (w, h) = configuredFrameSize(for: area)
        cfg.width = w
        cfg.height = h
        if area != full {
            cfg.sourceRect = CGRect(x: area.x - full.x, y: area.y - full.y, width: area.widthPt, height: area.heightPt)
        }
        let target = max(options.maxFPS, activeFPS)
        cfg.minimumFrameInterval = CMTime(value: 1, timescale: CMTimeScale(max(1, target.rounded())))
        cfg.pixelFormat = kCVPixelFormatType_32BGRA
        cfg.scalesToFit = true
        cfg.preservesAspectRatio = true
        if #available(macOS 14.0, *) {
            // Only use nominal backing resolution when the requested output fits within point bounds,
            // preserving full Retina detail when the user asks for 1:1/4K output.
            let fitsNominal = Double(w) <= area.widthPt + 1 && Double(h) <= area.heightPt + 1
            cfg.captureResolution = fitsNominal ? .nominal : .best
        }
        cfg.showsCursor = showSystemPointer
        cfg.queueDepth = 3
        return cfg
    }

    /// The crop for `pid`: the bounding box of exactly the windows the mask
    /// keeps (on-screen, layer 0; `windowBounds`), padded and clipped to the
    /// display. Nil when the app shows no such window there.
    ///
    /// It used to take every window of the process in any state and most
    /// layers, so a popup opened by typing, the capture indicator or a window
    /// on another Space could stretch the crop (872x776, 1280x439 seen live)
    /// while the mask still blacked those windows out.
    public static func appRegion(pid: pid_t, in display: DisplayGeometry, pad: Double = 8) -> DisplayGeometry? {
        CaptureSource.cropRegion(windows: windowBounds(pid: pid), display: display, pad: pad)
    }

    /// Private mode's filter: only the bound app's windows on `d`.
    static func appFilter(_ d: SCDisplay, app: SCRunningApplication) -> SCContentFilter {
        SCContentFilter(display: d, including: [app], exceptingWindows: [])
    }

    /// The display the shared app moved to, or nil. A move only when every
    /// normal window has left the original display and all of them fit on
    /// one other display: a hidden, straddling or split app is not a move.
    /// (From public #852 by jiangjiangshishi123.)
    static func movedDisplay(from original: UInt32, displays: [DisplayGeometry],
                             windows: [(x: Double, y: Double, w: Double, h: Double)]) -> UInt32? {
        let rects = windows.filter { $0.w >= 8 && $0.h >= 8 }.map { CGRect(x: $0.x, y: $0.y, width: $0.w, height: $0.h) }
        guard !rects.isEmpty else { return nil }
        var destination: UInt32?
        for display in displays {
            let area = CGRect(x: display.x, y: display.y, width: display.widthPt, height: display.heightPt)
            if display.id == original && rects.contains(where: { area.intersects($0) }) { return nil }
            if rects.allSatisfy({ area.contains($0) }) {
                guard destination == nil else { return nil }
                destination = display.id
            }
        }
        return destination
    }

    // MARK: Display moves (public #844)

    /// A finished move: the new display, the area frames show, and the filter now on the stream.
    struct DisplayMove {
        var full: DisplayGeometry
        var area: DisplayGeometry
        var filter: SCContentFilter?
    }

    /// The bound app's on-screen normal windows (Quartz points). Replaceable in tests.
    var appWindows: (pid_t) -> [ProcessMouse.Hit] = { ScreenCapturer.windowSnapshot(pid: $0) }
    /// Every connected display. Replaceable in tests.
    var displays: () -> [DisplayGeometry] = { Displays.all() }
    /// The display a move is waiting for; every frame is dropped meanwhile.
    var movingTo: UInt32?
    var moveFailReported: UInt32?
    /// Bumped whenever the filter changes: a snapshot asked for before is dropped.
    var filterGeneration = 0

    /// Point the running stream at display `dest` with the same Private-mode
    /// filter (only the bound process instance) and crop rule, then answer
    /// with the new geometry, or nil when it could not. Replaceable in tests.
    lazy var retarget: (UInt32, ProcessIdentity, @escaping (DisplayMove?) -> Void) -> Void = { [weak self] dest, id, done in
        guard let self, let s = self.stream else { return done(nil) }
        let crop = self.options.cropToTarget
        Task {
            guard let content = try? await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false),
                  let d = content.displays.first(where: { $0.displayID == dest }),
                  ProcessIdentity.stillBound(id, current: ProcessIdentity.of(id.pid)),
                  let app = ScreenCapturer.capturableApp(pid: id.pid, in: content) else { return done(nil) }
            let full = Displays.geometry(for: dest)
            let area = crop ? (ScreenCapturer.appRegion(pid: id.pid, in: full) ?? full) : full
            let filter = ScreenCapturer.appFilter(d, app: app)
            do {
                try await s.updateContentFilter(filter)
                try await s.updateConfiguration(self.configuration(for: area, full: full))
            } catch {
                return done(nil)
            }
            done(DisplayMove(full: full, area: area, filter: filter))
        }
    }

    /// The shared app's windows all moved to another display: the stream's
    /// filter stays on the display capture started on, so frames there show
    /// no window and the view stalls. Move the filter to the new display.
    /// From the moment the move is seen until the new filter and
    /// configuration are live, every frame is dropped, so nothing of the old
    /// display (or mapped with its geometry) goes out after the move. A failed
    /// move keeps dropping and is tried again a second later.
    /// Returns true while a move is in progress. Runs on the capture queue.
    func followDisplay(_ id: ProcessIdentity) -> Bool {
        guard let dest = Self.movedDisplay(from: fullDisplay.id, displays: displays(), windows: appWindows(id.pid).map(\.bounds)) else {
            movingTo = nil  // back on (or partly on) the capture display, or hidden: no move
            return false
        }
        if movingTo != dest { onLog?("capture display \(fullDisplay.id) -> \(dest): the shared app moved") }
        movingTo = dest
        regionPending = true
        invalidatePreview()
        if videoFeed != nil { endVideo(.target) }
        filterGeneration &+= 1
        retarget(dest, id) { [weak self] move in
            guard let self else { return }
            let applied = mach_absolute_time()
            self.queue.async {
                self.regionPending = false
                guard let move, !self.stopped, self.movingTo == dest else {
                    if move == nil, self.moveFailReported != dest {
                        self.moveFailReported = dest
                        self.onError?("capture could not follow the shared app to another display; retrying, reconnect if it stays blank")
                    }
                    return
                }
                self.fullDisplay = move.full
                self.display = move.area
                if let filter = move.filter { self.snapshotFilter = filter }
                self.filterGeneration &+= 1
                self.regionSince = applied
                self.gate.reset()
                self.movingTo = nil
                self.moveFailReported = nil
                self.onLog?("capture region \(Self.describe(move.area)) on display \(move.full.id)")
            }
        }
        return true
    }

    /// Follow the target app's windows (moved to another display, moved,
    /// resized, a dialog opened). Runs on the capture queue at most once a second.
    func refreshRegionIfDue() {
        guard let id = bound, !regionPending, clock.now() - lastRegionCheck >= 1 else { return }
        lastRegionCheck = clock.now()
        if followDisplay(id) { return }
        guard let pid = targetPID, let s = stream else { return }
        if let onLog {
            // Diagnostics: every change in the process's windows (any layer,
            // on screen or not), even when the crop does not move.
            let wins = Self.regionWindows(pid: pid)
            if wins != lastWindowsLogged {
                lastWindowsLogged = wins
                onLog("capture windows: \(wins)")
            }
        }
        // No window to crop to (closed, minimised, screen locked): keep the
        // current crop instead of widening to the whole display. The mask
        // drops frames that show no window anyway.
        guard let next = Self.appRegion(pid: pid, in: fullDisplay) else { invalidatePreview(); return }
        guard next != display else { return }
        updateCrop(next, stream: s)
    }

    /// A new window may finish its opening animation between creating the
    /// stream and masking its first frame. The next periodic region poll is
    /// too late for that frame's first action. Use the mask's own snapshot,
    /// never infer a new mapping for existing pixels. Only one correction
    /// is permitted here so continuous resizing cannot starve the stream.
    var startupCropAdjusted = false

    func startupCrop(area: DisplayGeometry, windows: [ProcessMouse.Hit]) -> DisplayGeometry? {
        guard seq == 0, !startupCropAdjusted, !regionPending, movingTo == nil,
              options.guardsFrames, options.cropToTarget, let id = bound, targetPID == id.pid,
              area == display, area.id == fullDisplay.id,
              let next = CaptureSource.cropRegion(windows: windows.map(\.bounds), display: fullDisplay),
              next != area else { return nil }
        return next
    }

    private func updateCrop(_ next: DisplayGeometry, stream s: SCStream) {
        invalidatePreview()
        onLog?("capture region \(Self.describe(display)) -> \(Self.describe(next))")
        // Until the new configuration is live, frames are dropped; afterwards
        // only frames captured after the switch (and of the new size) are
        // used, so no frame is masked or mapped with the other geometry.
        regionPending = true
        if videoFeed != nil { endVideo(.target) }
        filterGeneration &+= 1
        s.updateConfiguration(configuration(for: next)) { [weak self] error in
            guard let self else { return }
            let applied = mach_absolute_time()
            self.queue.async {
                if error == nil {
                    self.display = next
                    self.regionSince = applied
                    self.gate.reset()
                }
                self.regionPending = false
            }
        }
    }

    static func describe(_ g: DisplayGeometry) -> String {
        "\(Int(g.x)),\(Int(g.y)) \(Int(g.widthPt))x\(Int(g.heightPt))pt"
    }

    var lastWindowsLogged = ""

    /// Diagnostics: every window of `pid` (any layer, on screen or not), with
    /// the fields that decide whether the mask and crop (windowBounds) count it.
    static func regionWindows(pid: pid_t) -> String {
        guard let list = CGWindowListCopyWindowInfo([.optionAll, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]]
        else { return "?" }
        return list.compactMap { w -> String? in
            guard (w[kCGWindowOwnerPID as String] as? Int).map(pid_t.init) == pid,
                  let b = w[kCGWindowBounds as String] as? NSDictionary,
                  let r = CGRect(dictionaryRepresentation: b as CFDictionary), r.width >= 8, r.height >= 8 else { return nil }
            let layer = w[kCGWindowLayer as String] as? Int ?? -1
            let on = w[kCGWindowIsOnscreen as String] as? Bool ?? false
            let alpha = w[kCGWindowAlpha as String] as? Double ?? 1
            return "[layer \(layer) onscreen \(on) alpha \(alpha) \(Int(r.minX)),\(Int(r.minY)) \(Int(r.width))x\(Int(r.height))]"
        }.joined(separator: " ")
    }

    /// Capture-queue state for region switches (see refreshRegionIfDue).
    var regionPending = false
    var regionSince: UInt64 = 0

    /// The geometry `pb` was captured with, or nil when the frame may belong
    /// to a configuration other than the current one.
    func geometry(of pb: CVPixelBuffer, displayTime: UInt64?) -> DisplayGeometry? {
        if regionPending || movingTo != nil { return nil }
        if let t = displayTime, t < regionSince { return nil }
        let (w, h) = configuredFrameSize(for: display)
        guard CVPixelBufferGetWidth(pb) == w, CVPixelBufferGetHeight(pb) == h else { return nil }
        return display
    }

    /// The whole display, with Wingpin's own windows left out except the
    /// drawing layer while the model may see its drawings (OwnWindowFilter).
    static func displayFilter(_ d: SCDisplay, content: SCShareableContent, includeOwn: Bool, me: pid_t) -> SCContentFilter {
        let layer = OwnWindows.drawLayer()
        let choice = OwnWindowFilter.choose(includeOwn: includeOwn, drawVisible: layer.visible, drawWindows: layer.ids)
        switch choice {
        case .excludeApp(let except):
            let own = content.applications.filter { $0.processID == me }
            let keep = content.windows.filter { except.contains($0.windowID) }
            return SCContentFilter(display: d, excludingApplications: own, exceptingWindows: keep)
        case .excludeWindows(let ids):
            return SCContentFilter(display: d, excludingWindows: content.windows.filter { ids.contains($0.windowID) })
        }
    }

    var drawObserver: NSObjectProtocol?

    /// The drawing panels were rebuilt or the user hid or showed them to the
    /// model: rebuild the filter of a running full-display capture.
    func followDrawLayer(_ d: SCDisplay) {
        guard drawObserver == nil else { return }
        let includeOwn = options.includeOwnWindows
        drawObserver = NotificationCenter.default.addObserver(forName: DrawOverlayController.windowsChanged, object: nil,
                                                              queue: .main) { [weak self] _ in
            guard let self, let s = self.stream else { return }
            Task {
                guard let content = try? await SCShareableContent.excludingDesktopWindows(false, onScreenWindowsOnly: false)
                else { return }
                let me = ProcessInfo.processInfo.processIdentifier
                let filter = Self.displayFilter(d, content: content, includeOwn: includeOwn, me: me)
                do {
                    try await s.updateContentFilter(filter)
                    self.queue.async { self.snapshotFilter = filter }  // quiet-stream snapshots see the same windows
                } catch {
                    self.queue.async { [weak self] in
                        guard let self, !self.stopped,
                              self.clock.now() - self.lastCallback >= self.options.heartbeat else { return }
                        self.markStreamDead("updateContentFilter failed: \(error.localizedDescription)")
                    }
                }
            }
        }
    }

    public func stop() {
        if let o = drawObserver { NotificationCenter.default.removeObserver(o); drawObserver = nil }
        stopLock.lock()
        _stopped = true
        stopLock.unlock()
        queue.async { [self] in
            invalidatePreview()
            endVideo(.capture)
            watchdog?.cancel()
            watchdog = nil
        }
        let s = stream
        stream = nil
        Task { try? await s?.stopCapture() }
    }

    /// The target process instance this capture is bound to (nil without a target app).
    var bound: ProcessIdentity?

    /// Password fields to black out of every frame (SecureFieldMask): the
    /// shared app's in Private mode, the whole screen's otherwise. A held
    /// verdict sends nothing. Replaceable in tests.
    var secureFields: (SecureFieldMask.Scope) -> SecureFieldMask.Verdict = { SecureFieldMask.shared.verdict($0) }
    /// The last reason frames were held, so the log says it once per change.
    var lastHold: SecureFieldMask.Hold?
    /// When the current hold began (session clock), and whether it was
    /// reported: after `holdReportAfter` s of holding, `onHold` tells the
    /// session (reason, since), and again with nil once frames flow.
    var holdSince: Double?
    var holdReported: SecureFieldMask.Hold?
    var holdReportAfter = 2.0
    /// Faster hold report while the Hub is actively waiting for a post-action
    /// feedback frame, so a 0.5–1.9 s web privacy check pauses cleanly instead
    /// of tripping Hub's "no new frame" timeout with privacy_blocked=0.
    var feedbackHoldReportAfter = 0.45
    /// How long an interrupted stream waits for a `.complete` frame before
    /// requesting a full stream restart.
    var interruptedRecoveryDelay = 1.2
    /// Guard against an SCScreenshotManager completion handler never returning.
    var snapshotTimeout = 2.0
    public var onHold: ((SecureFieldMask.Hold?, Double) -> Void)?
    // Clear the local preview on the *first* blocked frame. The two-second
    // debounce above applies only to reporting the problem to the Hub.
    var onPreviewInvalidated: (() -> Void)?
    private var previewDelivered = false
    private func invalidatePreview() {
        stopLock.withLock { _inputRevision &+= 1 }
        guard previewDelivered else { return }
        gate.reset()
        lastJPEGMapping = nil
        previewDelivered = false
        onPreviewInvalidated?()
    }
    /// The mask's own log lines go to this capturer's log.
    func wireMaskLog() {
        SecureFieldMask.shared.onLog = { [weak self] in self?.onLog?($0) }
    }
    public static let needsAccessibility = "Wingpin needs Accessibility access to hide password fields, so no screen is sent until it is allowed in System Settings > Privacy & Security > Accessibility."

    /// The fields to mask, or nil when this frame is held.
    func maskFields(_ scope: SecureFieldMask.Scope) -> [CGRect]? {
        switch secureFields(scope) {
        case .mask(let fields):
            if lastHold != nil { onLog?("frames resumed: password fields can be hidden again") }
            lastHold = nil
            if holdReported != nil { onHold?(nil, holdSince ?? 0) }
            holdSince = nil
            holdReported = nil
            return fields
        case .hold(let why):
            invalidatePreview()
            if videoFeed != nil { endVideo(.privacy) }
            let now = clock.now()
            let since = holdSince ?? now
            holdSince = since
            let waitingForFeedback = pendingFeedbackAfter != nil || (now - lastRefreshRequest) < 2.5
            let reportThreshold = waitingForFeedback ? min(holdReportAfter, feedbackHoldReportAfter) : holdReportAfter
            if now - since >= reportThreshold, holdReported != why {
                holdReported = why
                onHold?(why, since)
            }
            if lastHold != why {
                lastHold = why
                onLog?(why.rawValue)
                if why == .noAccess { onError?(Self.needsAccessibility) }
            }
            return nil
        }
    }

    public func stream(_ stream: SCStream, didStopWithError error: Error) {
        let message = "capture stopped: \(error.localizedDescription)"
        queue.async { [weak self] in
            self?.markStreamDead(message)
        }
        onError?(message)
    }

    public func stream(_ stream: SCStream, didOutputSampleBuffer sb: CMSampleBuffer, of type: SCStreamOutputType) {
        guard type == .screen else { return }
        lastCallback = clock.now()
        guard sb.isValid else { return }
        let info = (CMSampleBufferGetSampleAttachmentsArray(sb, createIfNecessary: false) as? [[SCStreamFrameInfo: Any]])?.first
        let sampleStatus = (info?[.status] as? Int).flatMap { SCFrameStatus(rawValue: $0) }
        // An interruption notification can arrive without an image buffer.
        if let sampleStatus, Self.interrupted(sampleStatus) {
            interruptStream()
            return
        }
        guard let pb = sb.imageBuffer else { return }
        let displayTime = (info?[.displayTime] as? NSNumber)?.uint64Value
        // When these pixels were on screen (an idle frame: nothing changed
        // since), so the brain can place the frame after an input it saw
        // posted even when the frame beats that input's acknowledgement.
        let captured = displayTime.flatMap { clock.at(hostTicks: $0) }
        let status = sampleStatus
        process(pb, status: status, displayTime: displayTime, captured: captured)
    }

    private var interruptedStream = false
    private var interruptedEpoch: UInt64 = 0
    private var _streamDead = false
    /// True when the full display's size, origin or scale changed since capture started.
    var displayGeometryChanged: Bool {
        guard !options.guardsFrames else { return false }
        let current = Displays.geometry(for: fullDisplay.id)
        return current != fullDisplay
    }

    /// True once ScreenCaptureKit stopped the stream or recovery detected a
    /// permanently wedged/interrupted stream that requires recreating SCStream.
    public var needsRestart: Bool {
        stopLock.withLock { _streamDead }
    }
    static func interrupted(_ status: SCFrameStatus) -> Bool {
        status == .blank || status == .suspended || status == .stopped
    }

    private func markStreamDead(_ reason: String) {
        guard !stopped else { return }
        interruptStream()
        let first = stopLock.withLock {
            let was = _streamDead
            _streamDead = true
            return !was
        }
        if first {
            onLog?("capture stream requires restart: \(reason)")
            onStreamStopped?(reason)
        }
    }

    // Only a complete, correctly scoped stream frame may resume capture.
    // An old idle buffer or an outstanding snapshot cannot reauthorize it.
    private func interruptStream() {
        if !interruptedStream {
            interruptedStream = true
            interruptedEpoch &+= 1
            let epoch = interruptedEpoch
            invalidatePreview()
            filterGeneration &+= 1
            feedbackTicket &+= 1
            feedbackStart = nil
            pendingFeedbackAfter = nil
            if interruptedRecoveryDelay > 0 {
                queue.asyncAfter(deadline: .now() + interruptedRecoveryDelay) { [weak self] in
                    guard let self, !self.stopped, self.interruptedStream, self.interruptedEpoch == epoch else { return }
                    self.markStreamDead("capture stream stayed interrupted")
                }
            }
        }
        if videoFeed != nil { endVideo(.capture) }
    }

    // MARK: Quiet streams (public #1307)

    /// When the stream last called back (session clock).
    var lastCallback: Double = -1
    var snapshotPending = false
    private var snapshotGeneration: UInt64 = 0
    private var consecutiveSnapshotFailures = 0
    var watchdog: DispatchSourceTimer?
    /// The stream's current content filter, for `snapshot`.
    var snapshotFilter: SCContentFilter?
    /// One fresh picture with the stream's own filter and `cfg`, or nil.
    /// Replaceable in tests.
    lazy var snapshot: (SCStreamConfiguration, @escaping (CVPixelBuffer?) -> Void) -> Void = { [weak self] cfg, done in
        guard let filter = self?.snapshotFilter else { return done(nil) }
        SCScreenshotManager.captureSampleBuffer(contentFilter: filter, configuration: cfg) { sb, _ in done(sb?.imageBuffer) }
    }

    /// ScreenCaptureKit can stop calling back on a quiet display (a still
    /// window on a 1x external display sent no idle frames for 8.9 s), and
    /// the heartbeat only runs inside a callback. When neither a callback nor
    /// a frame came for a whole heartbeat, ask once for a fresh screenshot
    /// with the same filter and configuration and handle it like a stream
    /// frame: same geometry check, Private-mode binding and password mask.
    /// New pixels, never an old frame with a new time. Runs on the capture queue.
    func quietTick() {
        let now = clock.now()
        guard now - lastCallback >= options.heartbeat, now - lastSent >= options.heartbeat else { return }
        takeSnapshot()
    }

    // The only ingress to continuous video is emit(), after both masks.
    // This state is used only on the ScreenCaptureKit output queue.
    private var videoFeed: ScreenVideoFeed?
    private var videoRenderer: ScreenVideoRenderer?
    private var videoSequence: UInt64 = 0
    private var videoCapturedAt: Double = -.infinity
    private var videoWatchdog: DispatchSourceTimer?
    private static let idleVideoInterval = 0.125
    private static let minVideoInterval = 1.0 / 61
    private static let minFeedbackVideoInterval = 1.0 / 61
    private var videoFeedbackTicket: UInt = 0

    /// Do not wait up to two idle watchdog ticks after a control result. Let a real
    /// stream frame win, otherwise request one freshly filtered snapshot at the
    /// next video slot. All work stays on the capture queue, never the input queue.
    func requestVideoFeedback(after boundary: Double, for feed: ScreenVideoFeed) {
        queue.async { [weak self, weak feed] in
            guard let self, let feed, self.videoFeed === feed, feed.active, feed.marksSequence,
                  !self.stopped, self.videoCapturedAt <= boundary else { return }
            self.videoFeedbackTicket &+= 1
            let ticket = self.videoFeedbackTicket
            let generation = self.filterGeneration
            let due = max(boundary + 1.0 / 120, self.videoCapturedAt + Self.minFeedbackVideoInterval)
            self.queue.asyncAfter(deadline: .now() + max(0, due - self.clock.now())) { [weak self, weak feed] in
                guard let self, let feed, self.videoFeed === feed, feed.active,
                      self.videoFeedbackTicket == ticket, self.filterGeneration == generation,
                      !self.stopped, self.movingTo == nil, self.lastHold == nil,
                      self.videoCapturedAt <= boundary else { return }
                self.takeSnapshot(videoKeepalive: true)
            }
        }
    }

    func setVideoFeed(_ feed: ScreenVideoFeed?) {
        queue.async { [weak self] in
            guard let self, !self.stopped else { feed?.end(.capture); return }
            if let previous = self.videoFeed, previous !== feed { previous.end(.user) }
            self.videoFeed = nil
            self.videoRenderer = nil
            self.videoWatchdog?.cancel()
            self.videoWatchdog = nil
            if let feed {
                guard self.options.guardsFrames, self.bound != nil, self.lastHold == nil,
                      let renderer = ScreenVideoRenderer(width: self.options.videoWidth, height: self.options.videoHeight) else {
                    feed.end(.capture); self.updateCadence(); return
                }
                self.videoFeed = feed
                self.videoRenderer = renderer
                self.videoSequence = 0
                self.videoCapturedAt = -.infinity
                self.startVideoWatchdog()
            }
            self.updateCadence()
        }
    }

    // Revocation is permanent for this transport session. Recreate it after
    // consent on the new scope, so the receiver has no old decoder references.
    func endVideo(_ reason: ScreenVideoFeed.End) {
        videoFeed?.end(reason)
        videoFeed = nil
        videoRenderer = nil
        videoWatchdog?.cancel()
        videoWatchdog = nil
        updateCadence()
    }

    private func startVideoWatchdog() {
        let timer = DispatchSource.makeTimerSource(queue: queue)
        timer.schedule(deadline: .now() + Self.idleVideoInterval, repeating: Self.idleVideoInterval,
                       leeway: .milliseconds(10))
        timer.setEventHandler { [weak self] in
            guard let self, self.videoFeed?.active == true, self.movingTo == nil,
                  self.clock.now() - self.videoCapturedAt >= Self.idleVideoInterval else { return }
            // Idle ScreenCaptureKit samples don't carry new pixels. Get a
            // genuinely fresh, filtered image instead of renewing an old one.
            self.takeSnapshot(videoKeepalive: true)
        }
        videoWatchdog = timer
        timer.resume()
    }

    private var activeFPS: Double = 0
    private var activeVideoSizing = false
    private var lastInput: Double?
    private var boostEpoch: UInt = 0
    private var cadenceChange: UInt = 0

    // Keep single-app motion current across model turns without running
    // full-rate capture on the desktop or keeping an idle stream hot.
    static func cadence(after gap: Double, privateApp: Bool) -> Double {
        if gap < 0.95 { return 60 }
        return privateApp && gap < 8 ? 30 : 0
    }

    /// Raise only the sampling cadence, with no waits on the input queue.
    /// Coalesce a run of inputs and revert to the user's quiet rate.
    func prepareFeedback() {
        guard options.maxFPS < 60 else { return }
        queue.async { [weak self] in
            guard let self, self.gameMode, !self.stopped, self.stream != nil else { return }
            let alreadyFast = self.lastInput != nil && self.activeFPS == 60
            self.lastInput = self.clock.now()
            if !alreadyFast { self.updateCadence() }
        }
    }

    func setSystemPointer(_ visible: Bool) {
        queue.async { [weak self] in
            guard let self, !self.stopped, self.showSystemPointer != visible else { return }
            self.showSystemPointer = visible
            self.cursorChangePending = true
            self.updateCadence()
        }
    }

    func setGameMode(_ enabled: Bool) {
        queue.async { [weak self] in
            guard let self, self.gameMode != enabled else { return }
            self.gameMode = enabled
            if !enabled { self.endBurst() }
        }
    }

    private func endBurst() {
        lastInput = nil
        feedbackStart = nil
        pendingFeedbackAfter = nil
        feedbackTicket &+= 1
        updateCadence()
    }

    func finishFeedback() {
        queue.async { [weak self] in
            self?.endBurst()
        }
    }

    private func updateCadence(retry: Bool = true) {
        guard !stopped, let stream else { return }
        boostEpoch &+= 1
        let epoch = boostEpoch
        func revisit(_ delay: Double) {
            queue.asyncAfter(deadline: .now() + max(0.005, delay)) { [weak self] in
                guard let self, self.boostEpoch == epoch else { return }
                self.updateCadence()
            }
        }
        if regionPending || movingTo != nil {
            revisit(0.15)
            return
        }
        let gap = lastInput.map { clock.now() - $0 } ?? .infinity
        let requested = max(videoFeed?.active == true ? 60 : 0,
                            Self.cadence(after: gap, privateApp: options.guardsFrames))
        let desired = requested > options.maxFPS ? requested : 0
        if lastInput != nil {
            if gap < 0.95 { revisit(0.95 - gap) }
            else if options.guardsFrames && gap < 8 { revisit(8 - gap) }
            else { lastInput = nil }
        }
        let videoSizing = videoFeed?.active == true
        guard desired != activeFPS || cursorChangePending || videoSizing != activeVideoSizing else { return }
        let updatingCursor = cursorChangePending
        cursorChangePending = false
        let previous = activeFPS
        let previousVideoSizing = activeVideoSizing
        activeFPS = desired
        activeVideoSizing = videoSizing
        cadenceChange &+= 1
        let change = cadenceChange
        stream.updateConfiguration(configuration(for: display)) { [weak self] error in
            guard let self, let error else { return }
            self.queue.async {
                guard self.cadenceChange == change, !self.stopped else { return }
                self.activeFPS = previous
                self.activeVideoSizing = previousVideoSizing
                if updatingCursor { self.cursorChangePending = true }
                if !retry {
                    // Two consecutive updateConfiguration failures (e.g. replayd "No active stream"
                    // after sleep/wake) mean the SCStream is no longer live.
                    let desc = error.localizedDescription
                    if self.clock.now() - self.lastCallback >= self.options.heartbeat {
                        self.markStreamDead("updateConfiguration failed: \(desc)")
                    }
                    return
                }
                self.queue.asyncAfter(deadline: .now() + 0.25) { [weak self] in
                    guard let self, self.cadenceChange == change else { return }
                    self.updateCadence(retry: false)
                }
            }
        }
    }

    // A normal stream update wins. A previous picture may still be in
    // flight, or a screenshot can fail while the window is changing. Retry
    // only the missing picture, never the input. No delay on the input queue.
    private var feedbackTicket: UInt = 0
    // A Hub nudge arrives about one display tick after an action. Keep its
    // pending snapshot/retries and the action's original compositing fence.
    // A new action always supersedes them. After the finite retry window a
    // fallback is allowed to start another snapshot.
    static func coversFeedbackRefresh(pending: Double?, now: Double, fallback: Bool) -> Bool {
        guard fallback, let pending, pending.isFinite, now.isFinite else { return false }
        let age = now - pending
        return age >= -0.015 && age < 0.040
    }

    private static let feedbackRetryDelays: [Double] = [1.0 / 60, 0.033, 0.070, 0.140]
    private var lastRefreshRequest: Double = -.infinity
    private var pendingFeedbackAfter: Double?

    func requestFeedbackFrame(after posted: Double, fallback: Bool = false) {
        guard posted.isFinite else { return }
        queue.async { [weak self] in
            guard let self, !self.stopped else { return }
            let now = self.clock.now()
            if fallback {
                self.lastRefreshRequest = now
                // If capture is already interrupted or dead when the Hub explicitly
                // requests a refresh, trigger immediate stream restart rather than
                // waiting out the full interruption timer.
                if self.interruptedStream || self.needsRestart {
                    self.markStreamDead("refresh requested while stream interrupted")
                    return
                }
                // If frames are actively held by SecureFieldMask when the Hub asks
                // for a refresh, surface the hold promptly so Hub enters its clean
                // privacy-wait state instead of timing out with privacy_blocked=0.
                if let why = self.lastHold, let since = self.holdSince,
                   now - since >= min(self.holdReportAfter, self.feedbackHoldReportAfter),
                   self.holdReported != why {
                    self.holdReported = why
                    self.onHold?(why, since)
                }
            }
            if Self.coversFeedbackRefresh(pending: self.feedbackStart, now: now, fallback: fallback) { return }
            let displayTick = self.gameMode ? 0.009 : 0.020
            let delay = max(0, displayTick - (now - posted))
            self.feedbackTicket &+= 1
            let ticket = self.feedbackTicket
            self.feedbackStart = posted
            self.pendingFeedbackAfter = max(self.pendingFeedbackAfter ?? -.infinity, posted)
            self.queue.asyncAfter(deadline: .now() + delay) { [weak self] in
                self?.ensureFeedback(after: posted, ticket: ticket, retryIndex: 0)
            }
        }
    }

    private func ensureFeedback(after posted: Double, ticket: UInt, retryIndex: Int) {
        guard !stopped, ticket == feedbackTicket, lastCaptureTime <= posted else { return }
        takeSnapshot(after: posted)
        guard retryIndex < Self.feedbackRetryDelays.count else { return }
        let wait = Self.feedbackRetryDelays[retryIndex]
        queue.asyncAfter(deadline: .now() + wait) { [weak self] in
            self?.ensureFeedback(after: posted, ticket: ticket, retryIndex: retryIndex + 1)
        }
    }

    private var feedbackStart:Double?
    private var lastCaptureTime: Double = -1
    func takeSnapshot(after posted: Double? = nil, videoKeepalive: Bool = false) {
        guard !stopped, !snapshotPending, !regionPending else { return }
        if let posted, lastCaptureTime > posted { return }
        guard !interruptedStream, let revision = inputRevision else { return }
        let requestedArea = display
        let asked = clock.now()
        snapshotPending = true
        snapshotGeneration &+= 1
        let snapGen = snapshotGeneration
        let generation = filterGeneration
        let requestedFeed = videoFeed
        if snapshotTimeout > 0 {
            queue.asyncAfter(deadline: .now() + snapshotTimeout) { [weak self] in
                guard let self, !self.stopped, self.snapshotPending, self.snapshotGeneration == snapGen else { return }
                self.snapshotPending = false
                self.consecutiveSnapshotFailures += 1
                self.onLog?("capture snapshot timed out (\(self.consecutiveSnapshotFailures))")
                if self.consecutiveSnapshotFailures >= 2 && self.clock.now() - self.lastCallback >= self.options.heartbeat {
                    self.markStreamDead("snapshot timed out repeatedly")
                }
            }
        }
        snapshot(configuration(for: display)) { [weak self] pb in
            guard let self else { return }
            self.queue.async {
                guard self.snapshotGeneration == snapGen else { return }
                self.snapshotPending = false
                if pb == nil {
                    self.consecutiveSnapshotFailures += 1
                    if self.consecutiveSnapshotFailures >= 3 &&
                       self.clock.now() - self.lastCallback >= self.options.heartbeat {
                        self.markStreamDead("snapshot failed repeatedly on silent stream")
                    }
                    return
                }
                self.consecutiveSnapshotFailures = 0
                // A stream callback since speaks for the screen itself; a
                // filter change since (display move) makes the picture stale.
                guard let pb, self.inputRevision == revision, !self.interruptedStream,
                      self.filterGeneration == generation, self.display == requestedArea,
                      !self.regionPending else { return }
                if let posted {
                    guard self.lastCaptureTime <= posted else { return }
                } else if videoKeepalive {
                    guard self.videoFeed === requestedFeed, self.videoFeed?.active == true,
                          self.videoCapturedAt < asked else { return }
                } else if self.lastCallback >= asked { return }
                self.process(pb, status: nil, displayTime: nil, captured: asked, force: posted != nil)
                // If an earlier non-feedback snapshot finished while a newer post-action
                // feedback fence is still unsatisfied, schedule the fresh capture once
                // the clock has passed `needed` (never capture before `needed`).
                if let needed = self.pendingFeedbackAfter, self.lastCaptureTime <= needed,
                   !self.stopped, !self.interruptedStream, !self.regionPending, !self.snapshotPending,
                   posted == nil {
                    let wait = max(0, needed - self.clock.now() + 0.002)
                    if wait > 0 {
                        self.queue.asyncAfter(deadline: .now() + wait) { [weak self] in
                            self?.takeSnapshot(after: needed)
                        }
                    } else {
                        self.takeSnapshot(after: needed)
                    }
                }
            }
        }
    }

    func startWatchdog() {
        let t = DispatchSource.makeTimerSource(queue: queue)
        t.schedule(deadline: .now() + options.heartbeat, repeating: max(0.1, options.heartbeat / 2))
        t.setEventHandler { [weak self] in self?.quietTick() }
        t.resume()
        watchdog = t
    }

    /// One picture from the stream or a quiet-stream snapshot. `status` nil:
    /// a complete frame.
    func process(_ pb: CVPixelBuffer, status: SCFrameStatus?, displayTime: UInt64?, captured: Double?, force: Bool = false) {
        if let status, Self.interrupted(status) { interruptStream(); return }
        if interruptedStream && status != .complete { return }
        refreshRegionIfDue()
        // This frame's own geometry: masking and mapping never use another config's.
        guard let area = geometry(of: pb, displayTime: displayTime) else { return }
        // Only complete frames carry new pixels; idle/blank/suspended do not.
        if let status, status != .complete {
            if status != .idle { return }
            heartbeatIfDue(pb, area: area, captured: captured)
            return
        }
        interruptedStream = false
        interruptedEpoch &+= 1
        consecutiveSnapshotFailures = 0
        framesSeen += 1
        let w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb)
        let now = clock.now()
        let videoOn = videoFeed?.active == true
        var feedback = false
        if let after = feedbackStart, let stamp = captured, stamp > after {
            feedback = stamp - after < 0.10 && lastCaptureTime <= after
            feedbackStart = nil
        }
        let videoFloor = feedback ? Self.minFeedbackVideoInterval : Self.minVideoInterval
        let sendVideo = videoOn && captured.map { $0 - videoCapturedAt >= videoFloor } == true
        let jpegRate = max(options.maxFPS, Self.cadence(after: lastInput.map { now - $0 } ?? .infinity,
                                                        privateApp: options.guardsFrames))
        // Video's cadence must not make the JPEG fallback do work at 30 fps
        // when idle. Observe the next change against the last inspected grid.
        var changed: [Int]?
        if !videoOn || force || feedback || now - lastSent >= 1 / max(1, jpegRate) {
            CVPixelBufferLockBaseAddress(pb, .readOnly)
            let grid = CVPixelBufferGetBaseAddress(pb).map {
                FrameGate.grid(bytes: $0, width: w, height: h, bytesPerRow: CVPixelBufferGetBytesPerRow(pb))
            }
            CVPixelBufferUnlockBaseAddress(pb, .readOnly)
            if let grid { changed = gate.feed(grid, width: w, height: h) }
        }
        let sendJPEG = force || feedback || changed != nil || now - lastSent >= options.heartbeat
        if sendJPEG || sendVideo {
            // An empty rect marks a heartbeat: same picture, nothing to re-check.
            emit(pb, width: w, height: h, changed: changed ?? [], area: area, captured: captured,
                 sendJPEG: sendJPEG, sendVideo: sendVideo)
        }
    }

    func heartbeatIfDue(_ pb: CVPixelBuffer, area: DisplayGeometry, captured: Double? = nil) {
        guard clock.now() - lastSent >= options.heartbeat else { return }
        emit(pb, width: CVPixelBufferGetWidth(pb), height: CVPixelBufferGetHeight(pb), changed: [], area: area, captured: captured)
    }

    func emit(_ pb: CVPixelBuffer, width: Int, height: Int, changed: [Int]?, area: DisplayGeometry,
              captured: Double? = nil, sendJPEG: Bool = true, sendVideo: Bool = false) {
        guard !stopped else { return }
        let raw = CIImage(cvPixelBuffer: pb)
        // The user's unfinished answer is private even with "show Wingpin"
        // enabled. Mask before either JPEG compression or the WebRTC fast path.
        let includesPanel = options.guardsFrames
            ? bound?.pid == ProcessInfo.processInfo.processIdentifier : options.includeOwnWindows
        let replyMasks = includesPanel ? OwnWindows.replyMasks(at: captured, clock: clock) : []
        if options.guardsFrames {
            // The crop is a union of windows from the bound process only.
            guard let id = bound, boundAlive(id), let secure = maskFields(.app(id.pid)) else { return }
            let fields = secure + replyMasks
            let mapping = Mapping(shotW: width, shotH: height, display: area)
            let windowsList = appWindows(id.pid)
            if let s = stream, let next = startupCrop(area: area, windows: windowsList) {
                startupCropAdjusted = true
                updateCrop(next, stream: s)
                return
            }
            let windowRects = CaptureSource.maskRects(windows: windowsList.map(\.bounds), mapping: mapping)
            guard !windowRects.isEmpty else {
                invalidatePreview()
                if videoFeed != nil { endVideo(.target) }
                return
            }
            var safeCache: CIImage?
            func safeImage() -> CIImage {
                if let safeCache { return safeCache }
                let redacted = Self.redacted(raw, fields: fields, width: mapping.shotW, height: mapping.shotH, area: mapping.display)
                let img = Self.masked(redacted, rects: windowRects, height: mapping.shotH)
                safeCache = img
                return img
            }
            func publishJPEG(_ changed: [Int]?) -> Bool {
                guard let jpeg = Self.jpeg(safeImage(), quality: options.jpegQuality, context: ci),
                      boundAlive(id), !stopped else { return false }
                send(jpeg, width: width, height: height, changed: changed, area: area, windows: windowRects.count,
                     captured: captured, inputWindows: windowsList)
                return true
            }
            // Publish the matching JPEG before the first controllable video frame
            // at a new size. Frames at the same geometry still go through video first.
            let needsJPEGAnchor = sendVideo && videoFeed?.marksSequence == true && lastJPEGMapping != mapping
            if needsJPEGAnchor {
                guard publishJPEG([0, 0, width, height]) else { return }
            }
            let latestJpegSeq: UInt32? = lastJPEGMapping == mapping ? seq : nil
            if sendVideo, let captured, let feed = videoFeed, feed.active, let renderer = videoRenderer {
                videoSequence &+= 1
                let rendered = renderer.renderPixelBuffer(
                    pb, mapping: mapping, sequence: videoSequence, capturedAt: captured,
                    fields: fields, windowRects: windowRects, markSequence: feed.marksSequence,
                    jpegSequence: latestJpegSeq
                ) ?? renderer.render(
                    safeImage(), mapping: mapping, sequence: videoSequence, capturedAt: captured,
                    context: ci, markSequence: feed.marksSequence, jpegSequence: latestJpegSeq
                )
                if let frame = rendered, boundAlive(id), !stopped {
                    videoCapturedAt = captured
                    feed.submit(frame)
                }
            }
            if sendJPEG && !needsJPEGAnchor {
                _ = publishJPEG(changed)
            }
        } else {
            guard sendJPEG, let fields = maskFields(.screen(front: Apps.frontmost?.processIdentifier)) else { return }
            let image = Self.redacted(raw, fields: fields + replyMasks, width: width, height: height, area: area)
            guard let jpeg = Self.jpeg(image, quality: options.jpegQuality, context: ci), !stopped else { return }
            send(jpeg, width: width, height: height, changed: changed, area: area, windows: nil, captured: captured)
        }
    }

    static func sharedAppImage(_ image: CIImage, fields: [CGRect], windows: [(x: Double, y: Double, w: Double, h: Double)],
                               mapping: Mapping) -> (CIImage, Int)? {
        let rects = CaptureSource.maskRects(windows: windows, mapping: mapping)
        guard !rects.isEmpty else { return nil }
        let safe = redacted(image, fields: fields, width: mapping.shotW, height: mapping.shotH, area: mapping.display)
        return (masked(safe, rects: rects, height: mapping.shotH), rects.count)
    }

    /// True while the bound process still runs under its pid. Once it exits
    /// (or the pid now belongs to another process) capture stops for good:
    /// a relaunch needs an explicit new session.
    func boundAlive(_ id: ProcessIdentity) -> Bool {
        if ProcessIdentity.stillBound(id, current: ProcessIdentity.of(id.pid)) { return true }
        invalidatePreview()
        if videoFeed != nil { endVideo(.target) }
        stop()
        onError?("capture stopped: the target app exited")
        return false
    }

    /// On-screen normal windows of one process, Quartz global points.
    static func windowBounds(pid: pid_t) -> [(x: Double, y: Double, w: Double, h: Double)] {
        windowSnapshot(pid: pid).map(\.bounds)
    }

    static func windowSnapshot(pid: pid_t) -> [ProcessMouse.Hit] {
        guard let info = CGWindowListCopyWindowInfo([.optionOnScreenOnly, .excludeDesktopElements], kCGNullWindowID) as? [[String: Any]] else {
            return []
        }
        return info.compactMap { w in
            guard (w[kCGWindowOwnerPID as String] as? pid_t) == pid, (w[kCGWindowLayer as String] as? Int) == 0,
                  let window = (w[kCGWindowNumber as String] as? NSNumber)?.uint32Value, window != 0,
                  let b = w[kCGWindowBounds as String] as? NSDictionary,
                  let frame = CGRect(dictionaryRepresentation: b), !frame.isEmpty,
                  frame.minX.isFinite, frame.minY.isFinite, frame.maxX.isFinite, frame.maxY.isFinite else { return nil }
            return ProcessMouse.Hit(number: window, frame: frame)
        }
    }

    /// The pure part of emit() for target-app capture: black out everything
    /// outside the app's window rectangles (Quartz points) in a frame showing
    /// `area`, then encode. Nil when no window is in the frame (send nothing).
    static func maskedJPEG(_ img: CIImage, windows: [(x: Double, y: Double, w: Double, h: Double)], width: Int, height: Int,
                           area: DisplayGeometry, quality: Double, context: CIContext) -> (jpeg: Data, windows: Int)? {
        let mapping = Mapping(shotW: width, shotH: height, display: area)
        guard let (safe, count) = sharedAppImage(img, fields: [], windows: windows, mapping: mapping),
              let data = jpeg(safe, quality: quality, context: context) else { return nil }
        return (data, count)
    }

    /// Black out `fields` (Quartz global points) in a frame showing `area`,
    /// rounded outward with a 2 px margin; fields off this frame are ignored.
    static func redacted(_ img: CIImage, fields: [CGRect], width: Int, height: Int, area: DisplayGeometry) -> CIImage {
        guard !fields.isEmpty, area.widthPt > 0, area.heightPt > 0 else { return img }
        let sx = Double(width) / area.widthPt, sy = Double(height) / area.heightPt
        var out = img
        for f in fields where [f.origin.x, f.origin.y, f.size.width, f.size.height].allSatisfy(\.isFinite) && f.size.width > 0 && f.size.height > 0 {
            let top = (Double(f.minY) - area.y) * sy
            let px = CGRect(x: (Double(f.minX) - area.x) * sx, y: Double(height) - top - Double(f.height) * sy,
                            width: Double(f.width) * sx, height: Double(f.height) * sy)  // CI is bottom-left
            let r = px.insetBy(dx: -2, dy: -2).integral.intersection(img.extent)
            if !r.isNull && !r.isEmpty { out = CIImage(color: .black).cropped(to: r).composited(over: out) }
        }
        return out
    }

    /// Black frame with only `rects` (frame pixels, top-left origin) copied in.
    static func masked(_ img: CIImage, rects: [[Int]], height: Int) -> CIImage {
        var out = CIImage(color: .black).cropped(to: img.extent)
        for r in rects {
            let ci = CGRect(x: r[0], y: height - r[1] - r[3], width: r[2], height: r[3])  // CI is bottom-left
            out = img.cropped(to: ci).composited(over: out)
        }
        return out
    }

    func send(_ jpeg: Data, width: Int, height: Int, changed: [Int]?, area: DisplayGeometry, windows: Int?,
              captured: Double? = nil, inputWindows: [ProcessMouse.Hit]? = nil) {
        guard let revision = inputRevision else { return }
        seq &+= 1
        let ts = clock.now()
        lastSent = ts
        lastJPEGMapping = Mapping(shotW: width, shotH: height, display: area)
        // The wire metadata caps a display timestamp at the send time. Use
        // the identical cutoff here, or a future VSync timestamp can suppress
        // the only snapshot the receiver would consider fresh.
        lastCaptureTime = captured.map { min($0, ts) } ?? -1
        if let needed = pendingFeedbackAfter, lastCaptureTime > needed {
            pendingFeedbackAfter = nil
        }
        framesSent += 1
        previewDelivered = true
        onFrame(CapturedFrame(jpeg: jpeg, seq: seq, ts: ts, width: width, height: height, display: area, changedRect: changed,
                              cropped: area != fullDisplay, windows: windows, captured: captured,
                              inputRevision: revision, inputWindows: inputWindows))
    }

    static func jpeg(_ pb: CVPixelBuffer, quality: Double, context: CIContext) -> Data? {
        jpeg(CIImage(cvPixelBuffer: pb), quality: quality, context: context)
    }

    private static let jpegColorSpace = CGColorSpace(name: CGColorSpace.sRGB)!

    static func jpeg(_ img: CIImage, quality: Double, context: CIContext) -> Data? {
        if let data = context.jpegRepresentation(
            of: img,
            colorSpace: jpegColorSpace,
            options: [kCGImageDestinationLossyCompressionQuality as CIImageRepresentationOption: quality]
        ) {
            return data
        }
        guard let cg = context.createCGImage(img, from: img.extent) else { return nil }
        return jpeg(cg, quality: quality)
    }

    static func jpeg(_ cg: CGImage, quality: Double) -> Data? {
        let data = NSMutableData()
        guard let dest = CGImageDestinationCreateWithData(data, UTType.jpeg.identifier as CFString, 1, nil) else { return nil }
        CGImageDestinationAddImage(dest, cg, [kCGImageDestinationLossyCompressionQuality: quality] as CFDictionary)
        return CGImageDestinationFinalize(dest) ? data as Data : nil
    }
}

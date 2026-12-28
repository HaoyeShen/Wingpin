import ArchiveCore
import CoreGraphics
import Foundation

/// Wingpin's own windows as the drive-mode click check sees them. AppKit
/// state lives on the main thread, but commands run on the input queue, and
/// `ClientSession.halt` waits on that queue from main, so the check cannot
/// ask main. The overlay publishes here instead and the check reads a copy.
public enum OwnWindows {
    private static let lock = NSLock()
    private static var clickThrough: Set<Int> = []
    private static var takingClicks: [String: [CGRect]] = [:]

    // A non-activating panel can still appear in ScreenCaptureKit output.
    // Keep its bounds for in-flight frames even after the panel has closed.
    private static var privatePanels: [String: CGRect] = [:]
    private static var retiredPanels: [(CGRect, UInt64)] = []

    public static func setReplyPanel(_ rect: CGRect?) {
        setPrivatePanel(rect, source: "task-reply")
    }

    public static func setRecordingPanel(_ rect: CGRect?) {
        setPrivatePanel(rect, source: "local-recording")
    }

    private static func setPrivatePanel(_ rect: CGRect?, source: String) {
        lock.lock()
        defer { lock.unlock() }
        guard rect != privatePanels[source] else { return }
        if let prior = privatePanels[source] {
            let now = DispatchTime.now().uptimeNanoseconds
            retiredPanels.removeAll { now > $0.1 + 5_000_000_000 }
            retiredPanels.append((prior, now + 50_000_000))
        }
        privatePanels[source] = rect
        takingClicks[source] = rect.map { [$0] } ?? []
    }

    static func replyMasks(at captured: Double?, clock: SessionClock) -> [CGRect] {
        lock.lock()
        defer { lock.unlock() }
        let earliest = captured ?? max(0, clock.now() - 5)
        var masks = retiredPanels.compactMap { rect, until -> CGRect? in
            guard let cutoff = clock.at(uptimeNanos: until), earliest <= cutoff else { return nil }
            return rect
        }
        masks.append(contentsOf: privatePanels.values)
        return masks
    }

    /// Record whether window `number` ignores mouse events right now.
    public static func set(_ number: Int, ignoresMouseEvents: Bool) {
        guard number > 0 else { return }
        lock.lock()
        defer { lock.unlock() }
        if ignoresMouseEvents { clickThrough.insert(number) } else { clickThrough.remove(number) }
    }

    /// Parts of click-through windows that still take clicks (Quartz global
    /// points), e.g. the overlay's pill, which turns mouse events on as soon
    /// as the pointer reaches it. Each `source` (the pill, the drawings)
    /// keeps its own list.
    public static func setTakingClicks(_ rects: [CGRect], source: String = "pill") {
        lock.lock()
        defer { lock.unlock() }
        takingClicks[source] = rects
    }

    public static func snapshot() -> (clickThrough: Set<Int>, takingClicks: [CGRect]) {
        lock.lock()
        defer { lock.unlock() }
        return (clickThrough, takingClicks.keys.sorted().flatMap { takingClicks[$0] ?? [] })
    }

    /// The drawing layer's windows and whether frames may show them
    /// (Settings > Drawings: "Let the model see its drawings"). Read by the
    /// capture filter.
    private static var drawWindows: [UInt32] = []
    private static var drawVisible = true

    public static func setDrawWindows(_ ids: [UInt32], visible: Bool) {
        lock.lock()
        defer { lock.unlock() }
        drawWindows = ids
        drawVisible = visible
    }

    public static func drawLayer() -> (ids: [UInt32], visible: Bool) {
        lock.lock()
        defer { lock.unlock() }
        return (drawWindows, drawVisible)
    }
}

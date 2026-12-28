import AppKit
import SwiftUI
import Testing
import ArchiveCore
@testable import ArchiveClient

@MainActor
struct PointerRecordingTests {
    private let size = CGSize(width: 540, height: 280)
    private let origin = CGPoint(x: -720, y: 46)

    @Test func recordingWindowCannotBecomeAnInputTargetOrDrawingException() throws {
        _ = NSApplication.shared
        let panel = OverlayPanel(frame: CGRect(origin: .zero, size: size), displayID: 1, pointerOnly: true)
        let id = panel.windowNumber
        defer {
            panel.close()
            OwnWindows.set(id, ignoresMouseEvents: false)
        }
        #expect(!panel.isVisible && panel.sharingType == .readOnly)
        #expect(!panel.canBecomeKey && !panel.canBecomeMain)
        panel.ignoresMouseEvents = false
        #expect(panel.ignoresMouseEvents)
        #expect(OwnWindows.snapshot().clickThrough.contains(id))
        let number = try #require(UInt32(exactly: id))
        let drawing = OwnWindows.drawLayer()
        #expect(!drawing.ids.contains(number))
        for showsDrawings in [false, true] {
            let filter = OwnWindowFilter.choose(includeOwn: false, drawVisible: showsDrawings, drawWindows: drawing.ids)
            #expect(!filter.shows(number, isOurs: true))
        }
    }

    private func pixels(_ view: some View) throws -> [UInt8] {
        // A solid backdrop makes blank frames deterministic across reused render surfaces.
        let renderer = ImageRenderer(content: view.background(Color.black))
        renderer.isOpaque = true
        renderer.scale = 1
        let image = try #require(renderer.cgImage)
        let w = image.width, h = image.height
        var result = [UInt8](repeating: 0, count: w * h * 4)
        try result.withUnsafeMutableBytes { bytes in
            let ctx = try #require(CGContext(data: bytes.baseAddress, width: w, height: h,
                bitsPerComponent: 8, bytesPerRow: w * 4, space: CGColorSpaceCreateDeviceRGB(),
                bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
            ctx.draw(image, in: CGRect(x: 0, y: 0, width: w, height: h))
        }
        for i in stride(from: 3, to: result.count, by: 4) { result[i] = 0 }
        return result
    }

    // Allow only a few levels of 8-bit color rounding in gradients and shadows.
    private func largestChange(_ first: [UInt8], _ other: [UInt8]) -> Int {
        guard first.count == other.count else { return 255 }
        var delta = 0
        for i in first.indices {
            delta = max(delta, abs(Int(first[i]) - Int(other[i])))
        }
        return delta
    }

    private func marks(_ bytes: [UInt8], near x: Int) -> Int {
        let w = Int(size.width)
        return stride(from: 2, to: bytes.count, by: 4).reduce(0) { n, i in
            n + (abs((i / 4) % w - x) < 52 && bytes[i] > 20 ? 1 : 0)
        }
    }

    @Test func separateSurfaceMatchesNormalPointersWithoutAnyPrivateContent() throws {
        let model = BuddyModel()
        let presentation = PointerPresentation()
        let root = OverlayRootView(model: model, origin: origin, size: size, presentation: presentation)
        let pointer = PointerEffectsLayer(model: model, origin: origin, size: size)
        func at(_ x: CGFloat) -> CGPoint { CGPoint(x: origin.x + x, y: origin.y + 115) }
        let now = BuddyModel.now
        model.beginExecution()
        model.postedMotion(at(70), at: now, began: true)
        model.setAdditionalTips([at(214), at(470)])
        model.pulse(at: at(341), time: now - 0.11)
        model.advance(pointer: .zero, now: now)
        let ordinary = try pixels(root)
        let recorded = try pixels(pointer)
        let normalDelta = largestChange(ordinary, recorded)
        #expect(normalDelta <= 3)
        for x in [70, 214, 470] { #expect(marks(recorded, near: x) > 70) }
        #expect(marks(recorded, near: 341) > 10)

        presentation.separatePanel = true
        let detached = try pixels(root)
        let detachedEmpty = !detached.contains(where: { $0 != 0 })
        #expect(detachedEmpty)
        model.transcript("Private fixture")
        model.confirm = .init(id: "fixture", summary: "Private confirmation", total: 30, start: now)
        model.ink = [.init(shape: "rect", rect: CGRect(origin: at(250), size: .init(width: 55, height: 45)),
                           color: .red, until: now + 10)]
        let privatePixels = try pixels(root)
        let hasPrivateContent = privatePixels.contains(where: { $0 != 0 })
        #expect(hasPrivateContent)
        let withPrivateUI = try pixels(pointer)
        let privateDelta = largestChange(withPrivateUI, recorded)
        #expect(privateDelta <= 3)
        model.visible = false
        let hidden = try pixels(pointer)
        let hiddenEmpty = !hidden.contains(where: { $0 != 0 })
        #expect(hiddenEmpty)
    }

    @Test func endAndPauseUseTheSameDeadlineAsTheOnscreenPointer() throws {
        let model = BuddyModel()
        let pointer = PointerEffectsLayer(model: model, origin: origin, size: size)
        let tip = CGPoint(x: origin.x + 100, y: origin.y + 115)
        model.beginExecution()
        model.postedMotion(tip, at: BuddyModel.now)
        model.endExecution(paused: true)
        let until = try #require(model.pauseUntil)
        model.advance(pointer: .zero, now: until - 0.1)
        let paused = try pixels(pointer)
        #expect(marks(paused, near: 100) > 70)
        model.advance(pointer: .zero, now: until)
        let expired = try pixels(pointer)
        let expiredEmpty = !expired.contains(where: { $0 != 0 })
        #expect(expiredEmpty)
        model.beginExecution()
        model.postedMotion(tip, at: until + 1)
        model.clickRipple(at: tip)
        model.endExecution()
        let ended = try pixels(pointer)
        let endedEmpty = !ended.contains(where: { $0 != 0 })
        #expect(endedEmpty)
    }
}

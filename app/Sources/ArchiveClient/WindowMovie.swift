import AppKit
import ArchiveCore
import AVFoundation
import CoreImage
import ScreenCaptureKit
import SwiftUI

/// A movie is local output, never input to a client session. Only this value
/// (and never a window title) is needed after the user confirms their choice.
public struct RecordingTarget: Equatable, Hashable, Sendable {
    public let windowID: CGWindowID
    public let owner: ProcessIdentity

    init(windowID: CGWindowID, owner: ProcessIdentity) {
        self.windowID = windowID
        self.owner = owner
    }

    static func eligible(_ window: SCWindow) -> Bool {
        guard let app = window.owningApplication else { return false }
        return app.processID > 0 && app.processID != getpid() && window.windowID != kCGNullWindowID &&
            window.isOnScreen && window.windowLayer == 0 && usable(window.frame)
    }

    static func usable(_ rect: CGRect) -> Bool {
        [rect.minX, rect.minY, rect.width, rect.height].allSatisfy(\.isFinite)
            && rect.width >= 16 && rect.height >= 16 && rect.width <= 32768 && rect.height <= 32768
    }

    /// Enumerate only after the user has opened the recording control.
    /// The labels are ephemeral UI data, never used as filenames or logged.
    public static func choices() async throws -> [(target: RecordingTarget, label: String)] {
        guard CGPreflightScreenCaptureAccess() else { throw WindowMovieError.screenAccess }
        let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
        var result: [(RecordingTarget, String)] = []
        for w in content.windows where eligible(w) {
            guard let app = w.owningApplication, let owner = ProcessIdentity.of(app.processID) else { continue }
            let title = (w.title ?? "").split(whereSeparator: \.isNewline).joined(separator: " ")
                .trimmingCharacters(in: .whitespacesAndNewlines)
            let suffix = title.isEmpty ? "\(Int(w.frame.width)) × \(Int(w.frame.height))" : String(title.prefix(100))
            let label = app.applicationName == title ? title : "\(app.applicationName) · \(suffix)"
            result.append((.init(windowID: w.windowID, owner: owner), label))
        }
        return result
    }

    /// Bind again at Start. Never substitute a similarly named window.
    func resolve() async throws -> SCWindow {
        guard CGPreflightScreenCaptureAccess() else { throw WindowMovieError.screenAccess }
        guard AXIsProcessTrusted() else { throw WindowMovieError.accessibility }
        let content = try await SCShareableContent.excludingDesktopWindows(true, onScreenWindowsOnly: true)
        guard let window = content.windows.first(where: { $0.windowID == windowID }),
              Self.eligible(window), window.owningApplication?.processID == owner.pid,
              currentFrame() != nil else { throw WindowMovieError.closed }
        guard hasIndependentAudioOwner else { throw WindowMovieError.sharedAudio }
        return window
    }

    /// Window audio is attributed to the responsible app. Distinct tools
    /// spawned by the same terminal can be mixed by macOS, even if they have
    /// different PIDs and bundle IDs. Accept an independently launched app,
    /// or a helper app nested inside its own independent parent `.app/Contents/`.
    private typealias ResponsiblePIDFn = @convention(c) (pid_t) -> pid_t
    private static let responsiblePIDFn: ResponsiblePIDFn? = {
        guard let p = dlsym(UnsafeMutableRawPointer(bitPattern: -2), "responsibility_get_pid_responsible_for_pid") else {
            return nil
        }
        return unsafeBitCast(p, to: ResponsiblePIDFn.self)
    }()

    private static func parentPID(of pid: pid_t) -> pid_t? {
        var info = kinfo_proc()
        var size = MemoryLayout<kinfo_proc>.stride
        var mib: [Int32] = [CTL_KERN, KERN_PROC, KERN_PROC_PID, pid]
        guard sysctl(&mib, u_int(mib.count), &info, &size, nil, 0) == 0,
              size > 0, info.kp_proc.p_pid == pid else { return nil }
        return info.kp_eproc.e_ppid
    }

    private static func canonicalBundlePath(of pid: pid_t) -> String? {
        guard let url = NSRunningApplication(processIdentifier: pid)?.bundleURL else { return nil }
        let path = url.resolvingSymlinksInPath().standardizedFileURL.path
        return path.hasSuffix(".app") ? path : nil
    }

    static func isIndependentAudioOwner(pid: pid_t, selfPID: pid_t, ppid: pid_t,
                                        responsiblePID: pid_t?, parentPPID: pid_t?,
                                        parentResponsiblePID: pid_t?,
                                        childBundlePath: String?, parentBundlePath: String?,
                                        foreignSiblingExists: Bool) -> Bool {
        guard pid > 0, pid != selfPID else { return false }
        guard let responsiblePID else { return ppid == 1 }
        guard responsiblePID > 0, responsiblePID != selfPID else { return false }
        if responsiblePID == pid { return ppid == 1 }
        guard parentPPID == 1, parentResponsiblePID == responsiblePID,
              !foreignSiblingExists,
              let child = childBundlePath, let parent = parentBundlePath,
              child.hasSuffix(".app"), parent.hasSuffix(".app"),
              child.hasPrefix(parent + "/Contents/") else {
            return false
        }
        return true
    }

    var hasIndependentAudioOwner: Bool {
        guard let ppid = Self.parentPID(of: owner.pid) else { return false }
        let selfPID = getpid()
        guard let getResp = Self.responsiblePIDFn else {
            return Self.isIndependentAudioOwner(pid: owner.pid, selfPID: selfPID, ppid: ppid,
                                                responsiblePID: nil, parentPPID: nil, parentResponsiblePID: nil,
                                                childBundlePath: nil, parentBundlePath: nil, foreignSiblingExists: false)
        }
        let respPID = getResp(owner.pid)
        guard respPID > 0 else { return false }
        if respPID == owner.pid {
            return Self.isIndependentAudioOwner(pid: owner.pid, selfPID: selfPID, ppid: ppid,
                                                responsiblePID: respPID, parentPPID: nil, parentResponsiblePID: nil,
                                                childBundlePath: nil, parentBundlePath: nil, foreignSiblingExists: false)
        }
        let parentPPID = Self.parentPID(of: respPID)
        let parentRespPID = getResp(respPID)
        let childBundle = Self.canonicalBundlePath(of: owner.pid)
        let parentBundle = Self.canonicalBundlePath(of: respPID)
        var foreignSibling = false
        if let parentBundle {
            let prefix = parentBundle + "/Contents/"
            for app in NSWorkspace.shared.runningApplications where app.activationPolicy == .regular {
                let other = app.processIdentifier
                if other == respPID || other == owner.pid { continue }
                guard getResp(other) == respPID else { continue }
                let otherPath = app.bundleURL?.resolvingSymlinksInPath().standardizedFileURL.path ?? ""
                if !otherPath.hasPrefix(prefix) {
                    foreignSibling = true
                    break
                }
            }
        }
        return Self.isIndependentAudioOwner(pid: owner.pid, selfPID: selfPID, ppid: ppid,
                                            responsiblePID: respPID, parentPPID: parentPPID,
                                            parentResponsiblePID: parentRespPID,
                                            childBundlePath: childBundle, parentBundlePath: parentBundle,
                                            foreignSiblingExists: foreignSibling)
    }

    func currentFrame() -> CGRect? {
        guard ProcessIdentity.stillBound(owner, current: ProcessIdentity.of(owner.pid)),
              let list = CGWindowListCopyWindowInfo(.optionIncludingWindow, windowID) as? [[String: Any]],
              let w = list.first, w[kCGWindowNumber as String] as? UInt32 == windowID,
              w[kCGWindowOwnerPID as String] as? Int32 == owner.pid,
              w[kCGWindowLayer as String] as? Int == 0,
              w[kCGWindowIsOnscreen as String] as? Bool == true,
              let raw = w[kCGWindowBounds as String] as? NSDictionary,
              let rect = CGRect(dictionaryRepresentation: raw), Self.usable(rect) else { return nil }
        return rect
    }
}

public enum WindowMovieError: Error, Sendable {
    case screenAccess, accessibility, closed, sharedAudio, unavailable, noFrames, saveFailed, audioFailed
}

public enum WindowMovieEvent: Sendable {
    case running
    case privacyHold
    case saved(URL, hasAudio: Bool, interrupted: Bool)
    case failed(WindowMovieError)
}

/// Quartz points have a top-left origin. Core Image has a bottom-left origin.
/// SCK's contentRect is in points inside the output buffer, not screen space.
struct WindowMovieGeometry: Equatable {
    let window: CGRect
    let content: CGRect
    let canvas: CGSize

    static func outputSize(points: CGSize, scale: CGFloat) -> CGSize {
        let factor = min(max(1, scale), 3840 / max(points.width, points.height))
        func even(_ d: CGFloat) -> CGFloat { max(16, floor(d * factor / 2) * 2) }
        return CGSize(width: even(points.width), height: even(points.height))
    }

    init?(window: CGRect, contentRect: CGRect, scale: CGFloat, canvas: CGSize) {
        guard RecordingTarget.usable(window), scale.isFinite, scale > 0,
              [contentRect.origin.x,contentRect.origin.y,contentRect.width,contentRect.height,
               canvas.width,canvas.height].allSatisfy(\.isFinite),
              contentRect.width > 0, contentRect.height > 0 else { return nil }
        let raw = CGRect(x: contentRect.minX * scale, y: canvas.height - contentRect.maxY * scale,
                         width: contentRect.width * scale, height: contentRect.height * scale)
        let bounds = CGRect(origin: .zero, size: canvas)
        guard bounds.insetBy(dx: -2, dy: -2).contains(raw) else { return nil }
        let pixels = raw.integral.intersection(bounds)
        guard !pixels.isEmpty, pixels.width > 0, pixels.height > 0 else { return nil }
        self.window = window
        self.content = pixels
        self.canvas = canvas
    }

    func matches(_ now: CGRect) -> Bool {
        abs(window.minX - now.minX) < 1 && abs(window.minY - now.minY) < 1 &&
            abs(window.width - now.width) < 1 && abs(window.height - now.height) < 1
    }

    var backingScale: CGFloat { min(2, max(1, content.width / window.width)) }

    func composite(_ raw: CIImage, fields: [CGRect], pointer: MoviePointer?) -> CIImage {
        let frame = CGRect(origin: .zero, size: canvas)
        let black = CIImage(color: .black).cropped(to: frame)
        let local = CGRect(origin: .zero, size: content.size)
        var image = raw.cropped(to: content).transformed(by: .init(translationX: -content.minX, y: -content.minY))
        if let pointer {
            let x = (pointer.area.minX - window.minX) * content.width / window.width
            let y = (window.maxY - pointer.area.maxY) * content.height / window.height
            let fx = pointer.area.width * content.width / (window.width * CGFloat(pointer.image.width))
            let fy = pointer.area.height * content.height / (window.height * CGFloat(pointer.image.height))
            let overlay = CIImage(cgImage: pointer.image).transformed(by: .init(a: fx, b: 0, c: 0, d: fy, tx: x, ty: y))
            image = overlay.composited(over: image).cropped(to: local)
        }
        let area = DisplayGeometry(id: 0, x: window.minX, y: window.minY,
                                   widthPt: window.width, heightPt: window.height, scale: backingScale)
        let safe = ScreenCapturer.redacted(image, fields: fields, width: Int(content.width),
                                           height: Int(content.height), area: area)
        let centered = safe.cropped(to: local).transformed(by: .init(
            translationX: floor((canvas.width - content.width) / 2),
            y: floor((canvas.height - content.height) / 2)))
        return centered.composited(over: black).cropped(to: frame)
    }
}

struct MoviePointer: @unchecked Sendable {
    let area: CGRect
    let image: CGImage
}

extension OverlayController {
    /// Render only the changing pixels of the original pointer art. A desktop
    /// screenshot here would also record other windows and private controls.
    @MainActor func moviePointer(in window: CGRect, scale: CGFloat) -> MoviePointer? {
        guard recordsPointer, model.visible else { return nil }
        let pose = model.pose
        var area = CGRect.null
        func include(_ point: CGPoint, radius: CGFloat) {
            guard window.contains(point) else { return }
            area = area.union(CGRect(x: point.x - radius, y: point.y - radius,
                                     width: 2 * radius, height: 2 * radius))
        }
        if model.displayOpacity > 0 {
            include(pose.tip, radius: 64)
            for p in model.additionalTips { include(p, radius: 64) }
        }
        if model.showTrail && !Theme.Motion.reduce {
            for p in pose.trail.points { include(p, radius: 32) }
        }
        for s in model.sparks where s.visible(at: pose.time) { include(s.point, radius: ClickSpark.extent) }
        guard !area.isNull else { return nil }
        area = area.integral.intersection(window)
        guard !area.isEmpty else { return nil }
        let view = PointerEffectsLayer(model: model, origin: area.origin, size: area.size)
        let renderer = ImageRenderer(content: view)
        let rasterScale = min(2, max(1, scale), 3840 / max(area.width, area.height),
                              sqrt(8_000_000 / (area.width * area.height)))
        renderer.scale = rasterScale
        let width = Int(ceil(area.width * rasterScale)), height = Int(ceil(area.height * rasterScale))
        guard width <= 4096, height <= 4096, width * height <= 9_000_000,
              let context = CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                                      bytesPerRow: 0, space: CGColorSpaceCreateDeviceRGB(),
                                      bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue) else { return nil }
        context.clear(CGRect(x: 0, y: 0, width: width, height: height))
        context.scaleBy(x: rasterScale, y: rasterScale)
        renderer.render(rasterizationScale: rasterScale) { _, draw in draw(context) }
        guard let image = context.makeImage() else { return nil }
        return MoviePointer(area: area, image: image)
    }
}

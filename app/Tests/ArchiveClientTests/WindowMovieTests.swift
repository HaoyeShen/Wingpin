import AppKit
import AVFoundation
import ArchiveCore
import CoreImage
import ScreenCaptureKit
import Testing
@testable import ArchiveClient

struct WindowMovieTests {
    @Test func audioIsEnabledWithoutMicrophoneOrDesktopPointer() {
        let config = WindowMovieRecorder.configuration(canvas: .init(width: 1920, height: 1080))
        #expect(config.capturesAudio && config.excludesCurrentProcessAudio)
        #expect(config.channelCount == 2 && config.sampleRate == 48_000)
        #expect(!config.showsCursor && config.preservesAspectRatio)
        #expect(config.minimumFrameInterval == CMTime(value: 1, timescale: 30))
        if #available(macOS 14.2, *) { #expect(!config.includeChildWindows) }
        if #available(macOS 15, *) { #expect(!config.captureMicrophone && !config.showMouseClicks) }
    }

    @Test func onlyAnObservedTargetIsValid() {
        let small = CGRect(x: 0, y: 0, width: 0, height: 40)
        let invalid = CGRect(x: CGFloat.infinity, y: 0, width: 100, height: 40)
        #expect(!RecordingTarget.usable(small) && !RecordingTarget.usable(invalid))
        let id = ProcessIdentity(pid: getpid(), startSec: -1, startUsec: -1)
        #expect(RecordingTarget(windowID: 0, owner: id).currentFrame() == nil)
        let huge = WindowMovieGeometry.outputSize(points: .init(width: 6144, height: 3456), scale: 2)
        #expect(huge == CGSize(width: 3840, height: 2160))
        let odd = WindowMovieGeometry.outputSize(points: .init(width: 901, height: 605), scale: 1)
        #expect(odd == CGSize(width: 900, height: 604))
        #expect(WindowMovieGeometry(window: invalid, contentRect: invalid, scale: 1, canvas: odd) == nil)
        #expect(WindowMovieGeometry(window: CGRect(origin: .zero, size: odd), contentRect: CGRect(origin: .zero, size: huge),
                                    scale: 1, canvas: odd) == nil)
    }

    @Test func windowMaskAndPointerUseTheSameCoordinatesAfterResize() throws {
        let area = CGRect(x: -415, y: 75, width: 160, height: 80)
        let canvas = CGSize(width: 400, height: 240)
        let layout = try #require(WindowMovieGeometry(window: area, contentRect: .init(x: 5, y: 4, width: 160, height: 80),
                                                       scale: 2, canvas: canvas))
        #expect(layout.matches(area))
        #expect(!layout.matches(area.offsetBy(dx: 1, dy: 0)))
        #expect(!layout.matches(area.insetBy(dx: 0, dy: 10)))
        let context = CIContext()
        let red = CIImage(color: .red).cropped(to: CGRect(origin: .zero, size: canvas))
        let stamp = CIImage(color: .green).cropped(to: CGRect(x: 0, y: 0, width: 20, height: 20))
        let cg = try #require(context.createCGImage(stamp, from: stamp.extent))
        let box = CGRect(x: area.minX + 25, y: area.minY + 15, width: 10, height: 10)
        let mark = MoviePointer(area: box, image: cg)
        func rgb(_ frame: CIImage, _ x: CGFloat, _ y: CGFloat) -> [UInt8] {
            var bytes = [UInt8](repeating: 0, count: 4)
            context.render(frame, toBitmap: &bytes, rowBytes: 4, bounds: .init(x: x, y: y, width: 1, height: 1),
                           format: .RGBA8, colorSpace: CGColorSpaceCreateDeviceRGB())
            return Array(bytes.prefix(3))
        }
        let open = layout.composite(red, fields: [], pointer: mark)
        let safe = layout.composite(red, fields: [box], pointer: mark)
        #expect(rgb(open, 100, 160)[1] > 245)
        #expect(rgb(safe, 100, 160) == [0, 0, 0]) // password mask covers even pointer art
        #expect(rgb(safe, 100, 80)[0] > 245)
        #expect(rgb(safe, 10, 120) == [0, 0, 0]) // margins are never borrowed pixels
    }

    @Test func aMovieNeedsNewCompleteBoundsAfterMoving() throws {
        let fields = SecureFieldMask()
        fields.trusted = { true }
        fields.focused = { _ in .none }
        let frame = CGRect(x: 200, y: 50, width: 300, height: 180)
        var queue: [() -> Void] = []
        fields.background = { queue.append($0) }
        var time = 1.0
        fields.now = { time }
        var scan = SecureFieldMask.Scan(rects: [frame])
        fields.scan = { _ in scan }
        func mask(_ window: CGRect) -> [CGRect]? { fields.recordingMask(pid: 24, window: window) }
        #expect(mask(frame) == nil)
        try #require(queue.count == 1)
        let moved = frame.offsetBy(dx: -120, dy: 30)
        #expect(mask(moved) == nil)
        queue.removeFirst()()
        #expect(mask(moved) == nil) // discarded the first window's late scan
        try #require(queue.count == 1)
        scan = .init(rects: [moved])
        queue.removeFirst()()
        #expect(mask(moved) == [moved])
        fields.focused = { _ in .unknown }
        #expect(mask(moved) == nil)
        fields.focused = { _ in .none }
        time += 1.5
        #expect(mask(moved) == nil) // stale, refresh due
        try #require(queue.count == 1)
        scan = .init(rects: [], capped: true)
        queue.removeFirst()()
        #expect(mask(moved) == nil)
        time += 1
        #expect(mask(moved) == nil)
        try #require(queue.count == 1)
        scan = .init(rects: [], incomplete: true)
        queue.removeFirst()()
        #expect(mask(moved) == nil)
    }

    @MainActor @Test func pointerCanBeOmittedAndNeverContainsReplyOrConfirmationUI() throws {
        _ = NSApplication.shared
        let overlay = OverlayController()
        let model = overlay.model
        let box = CGRect(x: 100, y: 40, width: 960, height: 500)
        let tip = CGPoint(x: 270, y: 110)
        let t = BuddyModel.now
        model.beginExecution()
        model.postedMotion(tip, at: t, began: true)
        model.setAdditionalTips([.init(x: 850, y: 230)])
        model.advance(pointer: .zero, now: t)
        #expect(overlay.moviePointer(in: box, scale: 2) == nil)
        overlay.setRecordPointer(true)
        let mark = try #require(overlay.moviePointer(in: box, scale: 2))
        #expect(mark.area.contains(tip) && mark.area.contains(CGPoint(x: 850, y: 230)))
        model.transcript("Fixture private reply")
        model.confirm = .init(id: "synthetic", summary: "Private", total: 30, start: t)
        let stamped = try #require(overlay.moviePointer(in: box, scale: 2))
        let before = try #require(mark.image.dataProvider?.data)
        let after = try #require(stamped.image.dataProvider?.data)
        #expect(CFEqual(before, after))
        #expect(overlay.moviePointer(in: box.offsetBy(dx: 2000, dy: 0), scale: 2) == nil)
        model.visible = false
        #expect(overlay.moviePointer(in: box, scale: 2) == nil)
        overlay.setRecordPointer(false)
    }

    @Test func doNotReportACompletelyMutedTrackAsSound() throws {
        let format = try #require(AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2))
        func packet(_ level: Float) throws -> CMSampleBuffer {
            let bytes = 2 * 480 * MemoryLayout<Float>.size
            var block: CMBlockBuffer?
            var sample: CMSampleBuffer?
            let storage = CMBlockBufferCreateWithMemoryBlock(allocator: nil, memoryBlock: nil,
                blockLength: bytes, blockAllocator: nil, customBlockSource: nil, offsetToData: 0,
                dataLength: bytes, flags: 0, blockBufferOut: &block)
            try #require(storage == noErr)
            let data = try #require(block)
            var signal = [Float](repeating: 0, count: 960)
            signal[720] = level // right channel only
            let copy = signal.withUnsafeBytes {
                CMBlockBufferReplaceDataBytes(with: $0.baseAddress!, blockBuffer: data,
                                               offsetIntoDestination: 0, dataLength: bytes)
            }
            try #require(copy == noErr)
            let status = CMAudioSampleBufferCreateReadyWithPacketDescriptions(allocator: nil, dataBuffer: data,
                formatDescription: format.formatDescription, sampleCount: 480, presentationTimeStamp: .zero,
                packetDescriptions: nil, sampleBufferOut: &sample)
            try #require(status == noErr)
            return try #require(sample)
        }
        let silent = try packet(0)
        let tone = try packet(-0.001)
        let asbd = format.streamDescription.pointee
        #expect(!WindowMovieFile.containsSignal(silent, format: asbd))
        #expect(WindowMovieFile.containsSignal(tone, format: asbd))
    }

    @Test func emptySessionLeavesNoTemporaryOrFinalMovie() async throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let output = try WindowMovieFile(directory: directory, canvas: .init(width: 320, height: 160))
        let event = await withCheckedContinuation { c in
            output.finish(at: .zero, interrupted: false) { c.resume(returning: $0) }
        }
        guard case .failed(.noFrames) = event else { Issue.record("An empty movie was published"); return }
        let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
        #expect(files.isEmpty)
    }

    @Test func silentSourceSavesPlayableIndexedMovieAndNoFalseAudioSuccess() async throws {
        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let canvas = CGSize(width: 320, height: 160)
        let output = try WindowMovieFile(directory: directory, canvas: canvas)
        let start = CMTime(value: 362, timescale: 1)
        let synthetic = CIImage(color: .blue).cropped(to: .init(origin: .zero, size: canvas))
        let first = try output.appendFrame(synthetic, at: start)
        try #require(first)
        let duplicate = try output.appendFrame(synthetic, at: start)
        #expect(!duplicate)
        #expect(!FileManager.default.fileExists(atPath: output.destination.path))
        let end = start + CMTime(value: 1, timescale: 2)
        let event = await withCheckedContinuation { c in
            output.finish(at: end, interrupted: true) { c.resume(returning: $0) }
        }
        guard case .saved(let file, let audio, let interrupted) = event else {
            Issue.record("Did not finalize an interrupted movie"); return
        }
        #expect(!audio && interrupted && file == output.destination)
        let attrs = try FileManager.default.attributesOfItem(atPath: file.path)
        #expect((attrs[.posixPermissions] as? Int) == 0o600)
        let asset = AVURLAsset(url: file)
        let video = try await asset.loadTracks(withMediaType: .video)
        let sound = try await asset.loadTracks(withMediaType: .audio)
        let duration = try await asset.load(.duration)
        #expect(video.count == 1 && sound.count == 1)
        #expect(abs(duration.seconds - 0.5) < 0.04)
        let files = try FileManager.default.contentsOfDirectory(atPath: directory.path)
        #expect(files == [file.lastPathComponent])
    }

    @Test func interruptedCloseDoesNotExtendAudioPastLastVideo() async throws {
        let lastVideo = CMTime(seconds: 1.32, preferredTimescale: 600)
        let audioEnd = CMTime(seconds: 1.07, preferredTimescale: 48_000)
        let laterNow = CMTime(seconds: 1.63, preferredTimescale: 600)
        #expect(WindowMovieRecorder.sealTime(stopTime: nil, holding: true, lastVideo: lastVideo,
                                             audioEnd: audioEnd, now: laterNow) == lastVideo)
        #expect(WindowMovieRecorder.sealTime(stopTime: laterNow, holding: true, lastVideo: lastVideo,
                                             audioEnd: audioEnd, now: laterNow) == lastVideo)
        let aheadAudio = CMTime(seconds: 1.40, preferredTimescale: 48_000)
        #expect(WindowMovieRecorder.sealTime(stopTime: nil, holding: false, lastVideo: lastVideo,
                                             audioEnd: aheadAudio, now: laterNow) == aheadAudio)
        #expect(WindowMovieRecorder.sealTime(stopTime: laterNow, holding: false, lastVideo: lastVideo,
                                             audioEnd: audioEnd, now: laterNow) == laterNow)

        let directory = FileManager.default.temporaryDirectory.appendingPathComponent(UUID().uuidString)
        defer { try? FileManager.default.removeItem(at: directory) }
        let canvas = CGSize(width: 320, height: 160)
        let output = try WindowMovieFile(directory: directory, canvas: canvas)
        let start = CMTime(value: 10, timescale: 1)
        let frame = CIImage(color: .blue).cropped(to: .init(origin: .zero, size: canvas))
        let first = try output.appendFrame(frame, at: start)
        let second = try output.appendFrame(frame, at: start + CMTime(value: 1, timescale: 1))
        try #require(first && second)
        let end = WindowMovieRecorder.sealTime(stopTime: nil, holding: true, lastVideo: output.lastVideo,
                                               audioEnd: output.audioEnd, now: start + CMTime(value: 2, timescale: 1))
        let event = await withCheckedContinuation { c in
            output.finish(at: end, interrupted: true) { c.resume(returning: $0) }
        }
        guard case .saved(let file, _, let interrupted) = event else {
            Issue.record("Did not finalize interrupted movie"); return
        }
        #expect(interrupted)
        let asset = AVURLAsset(url: file)
        let vTrack = try #require(try await asset.loadTracks(withMediaType: .video).first)
        let aTrack = try #require(try await asset.loadTracks(withMediaType: .audio).first)
        let vRange = try await vTrack.load(.timeRange)
        let aRange = try await aTrack.load(.timeRange)
        let diffMs = abs((vRange.start + vRange.duration - (aRange.start + aRange.duration)).seconds) * 1000
        #expect(diffMs <= 5)
    }

    @Test func nestedHelperAppAudioOwnerAllowedWhileSharedLauncherRejected() {
        let selfPID: pid_t = 999
        // Standard independent app (launchd parent, self-responsible)
        #expect(RecordingTarget.isIndependentAudioOwner(
            pid: 200, selfPID: selfPID, ppid: 1, responsiblePID: 200,
            parentPPID: nil, parentResponsiblePID: nil,
            childBundlePath: "/Applications/Demo.app", parentBundlePath: nil, foreignSiblingExists: false))
        // Nested helper app inside its own independent parent .app/Contents/ (e.g. emulator device window)
        #expect(RecordingTarget.isIndependentAudioOwner(
            pid: 201, selfPID: selfPID, ppid: 200, responsiblePID: 200,
            parentPPID: 1, parentResponsiblePID: 200,
            childBundlePath: "/Applications/Host.app/Contents/MacOS/Device.app",
            parentBundlePath: "/Applications/Host.app", foreignSiblingExists: false))
        // Reject terminal/launcher spawning a separate app outside its bundle
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 301, selfPID: selfPID, ppid: 300, responsiblePID: 300,
            parentPPID: 1, parentResponsiblePID: 300,
            childBundlePath: "/tmp/Fixture.app",
            parentBundlePath: "/System/Applications/Utilities/Terminal.app", foreignSiblingExists: false))
        // Reject prefix spoofing without /Contents/ boundary
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 302, selfPID: selfPID, ppid: 200, responsiblePID: 200,
            parentPPID: 1, parentResponsiblePID: 200,
            childBundlePath: "/Applications/Host.app2/Device.app",
            parentBundlePath: "/Applications/Host.app", foreignSiblingExists: false))
        // Reject nested helper if parent is not itself root-responsible or has foreign sibling
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 201, selfPID: selfPID, ppid: 200, responsiblePID: 200,
            parentPPID: 500, parentResponsiblePID: 200,
            childBundlePath: "/Applications/Host.app/Contents/MacOS/Device.app",
            parentBundlePath: "/Applications/Host.app", foreignSiblingExists: false))
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 201, selfPID: selfPID, ppid: 200, responsiblePID: 200,
            parentPPID: 1, parentResponsiblePID: 200,
            childBundlePath: "/Applications/Host.app/Contents/MacOS/Device.app",
            parentBundlePath: "/Applications/Host.app", foreignSiblingExists: true))
        // Reject self-responsible child spawned directly from a non-launchd parent
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 401, selfPID: selfPID, ppid: 400, responsiblePID: 401,
            parentPPID: nil, parentResponsiblePID: nil,
            childBundlePath: "/tmp/Child.app", parentBundlePath: nil, foreignSiblingExists: false))
        // Reject fallback when dlsym unavailable and ppid != 1
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 401, selfPID: selfPID, ppid: 400, responsiblePID: nil,
            parentPPID: nil, parentResponsiblePID: nil,
            childBundlePath: nil, parentBundlePath: nil, foreignSiblingExists: false))
        // Reject Wingpin itself as audio owner
        #expect(!RecordingTarget.isIndependentAudioOwner(
            pid: 999, selfPID: selfPID, ppid: 1, responsiblePID: 999,
            parentPPID: nil, parentResponsiblePID: nil,
            childBundlePath: nil, parentBundlePath: nil, foreignSiblingExists: false))
    }
}

import AVFoundation
import CoreImage
import Foundation

/// Serial access from WindowMovieRecorder. The only video ingress is a
/// composited, redacted CIImage, never a raw SCStream sample.
final class WindowMovieFile: @unchecked Sendable {
    let destination: URL
    private let staging: URL
    private let writer: AVAssetWriter
    private let video: AVAssetWriterInput
    private let audio: AVAssetWriterInput
    private let pixels: AVAssetWriterInputPixelBufferAdaptor
    private let context = CIContext(options: [.cacheIntermediates: false])
    private let space = CGColorSpace(name: CGColorSpace.sRGB)!
    private let bounds: CGRect
    private(set) var started: CMTime?
    private(set) var lastVideo: CMTime?
    private(set) var lastAudio: CMTime?
    var audioEnd: CMTime? { started.map { $0 + CMTime(value: audioFrames, timescale: 48_000) } }
    private var hasSignal = false
    private var audioFrames: Int64 = 0
    private var audioFormat = AVAudioFormat(standardFormatWithSampleRate: 48_000, channels: 2)!.formatDescription
    private var finished = false

    init(directory: URL, canvas: CGSize) throws {
        let manager = FileManager.default
        try manager.createDirectory(at: directory, withIntermediateDirectories: true, attributes: [.posixPermissions: 0o700])
        let nonce = UUID().uuidString
        let date = DateFormatter()
        date.locale = Locale(identifier: "en_US_POSIX")
        date.dateFormat = "yyyy-MM-dd-HHmmss"
        destination = directory.appendingPathComponent("Wingpin-\(date.string(from: Date()))-\(nonce.prefix(6)).mp4")
        staging = directory.appendingPathComponent(".recording-\(nonce)", isDirectory: true)
        try manager.createDirectory(at: staging, withIntermediateDirectories: false, attributes: [.posixPermissions: 0o700])
        let partial = staging.appendingPathComponent("movie.mp4")
        bounds = CGRect(origin: .zero, size: canvas)
        let width = Int(canvas.width), height = Int(canvas.height)
        do {
            writer = try AVAssetWriter(url: partial, fileType: .mp4)
            writer.metadata = []
            let compression: [String: Any] = [
                AVVideoAverageBitRateKey: min(32_000_000, max(1_200_000, width * height * 4)),
                AVVideoExpectedSourceFrameRateKey: 30,
                AVVideoMaxKeyFrameIntervalKey: 60,
                AVVideoAllowFrameReorderingKey: false
            ]
            video = AVAssetWriterInput(mediaType: .video, outputSettings: [
                AVVideoCodecKey: AVVideoCodecType.h264,
                AVVideoWidthKey: width, AVVideoHeightKey: height,
                AVVideoCompressionPropertiesKey: compression
            ])
            video.expectsMediaDataInRealTime = true
            pixels = AVAssetWriterInputPixelBufferAdaptor(assetWriterInput: video, sourcePixelBufferAttributes: [
                kCVPixelBufferPixelFormatTypeKey as String: kCVPixelFormatType_32BGRA,
                kCVPixelBufferWidthKey as String: width, kCVPixelBufferHeightKey as String: height,
                kCVPixelBufferIOSurfacePropertiesKey as String: [:] as [String: Any],
                kCVPixelBufferMetalCompatibilityKey as String: true
            ])
            audio = AVAssetWriterInput(mediaType: .audio, outputSettings: [
                AVFormatIDKey: kAudioFormatMPEG4AAC, AVSampleRateKey: 48_000,
                AVNumberOfChannelsKey: 2, AVEncoderBitRateKey: 160_000
            ])
            audio.expectsMediaDataInRealTime = true
            guard writer.canAdd(video) else { throw WindowMovieError.saveFailed }
            writer.add(video)
            guard writer.canAdd(audio) else { throw WindowMovieError.audioFailed }
            writer.add(audio)
            guard writer.startWriting() else { throw WindowMovieError.saveFailed }
        } catch {
            try? manager.removeItem(at: staging)
            throw error
        }
    }

    @discardableResult
    func appendFrame(_ safe: CIImage, at time: CMTime) throws -> Bool {
        guard writer.status == .writing && !finished else { throw WindowMovieError.saveFailed }
        guard time.isNumeric, lastVideo.map({ time > $0 }) ?? true else { return false }
        if started == nil {
            writer.startSession(atSourceTime: time)
            started = time
        }
        guard video.isReadyForMoreMediaData else { return false }
        guard let pool = pixels.pixelBufferPool else { throw WindowMovieError.saveFailed }
        var buffer: CVPixelBuffer?
        guard CVPixelBufferPoolCreatePixelBuffer(nil, pool, &buffer) == kCVReturnSuccess, let buffer else {
            throw WindowMovieError.saveFailed
        }
        context.render(safe, to: buffer, bounds: bounds, colorSpace: space)
        guard pixels.append(buffer, withPresentationTime: time) else { throw WindowMovieError.saveFailed }
        lastVideo = time
        return true
    }

    /// AAC encoders can concatenate disjoint PCM buffers even when their PTS
    /// indicate a gap. Explicit zeroes keep later audio on the video timeline.
    private func silentBuffer(frames: Int, at time: CMTime) throws -> CMSampleBuffer {
        guard let d = CMAudioFormatDescriptionGetStreamBasicDescription(audioFormat)?.pointee,
              d.mFormatID == kAudioFormatLinearPCM, d.mSampleRate == 48_000,
              d.mChannelsPerFrame == 2, d.mBytesPerFrame > 0 else { throw WindowMovieError.audioFailed }
        let planes = d.mFormatFlags & kAudioFormatFlagIsNonInterleaved == 0 ? 1 : Int(d.mChannelsPerFrame)
        let count = frames * Int(d.mBytesPerFrame) * planes
        var data: CMBlockBuffer?
        var sample: CMSampleBuffer?
        guard CMBlockBufferCreateWithMemoryBlock(allocator: nil, memoryBlock: nil, blockLength: count,
            blockAllocator: nil, customBlockSource: nil, offsetToData: 0, dataLength: count, flags: 0,
            blockBufferOut: &data) == noErr, let data,
              CMBlockBufferFillDataBytes(with: 0, blockBuffer: data, offsetIntoDestination: 0,
                                         dataLength: count) == noErr,
              CMAudioSampleBufferCreateReadyWithPacketDescriptions(allocator: nil, dataBuffer: data,
                formatDescription: audioFormat, sampleCount: frames, presentationTimeStamp: time,
                packetDescriptions: nil, sampleBufferOut: &sample) == noErr, let sample else {
            throw WindowMovieError.audioFailed
        }
        return sample
    }

    @discardableResult
    func silence(through time: CMTime) throws -> Bool {
        guard let started, lastVideo != nil, time.isNumeric else { return false }
        let desired = CMTimeConvertScale(time - started, timescale: 48_000, method: .roundTowardZero).value
        while desired > audioFrames {
            guard audio.isReadyForMoreMediaData else { return false }
            let length = Int(min(4096, desired - audioFrames))
            let stamp = started + CMTime(value: audioFrames, timescale: 48_000)
            guard audio.append(try silentBuffer(frames: length, at: stamp)) else { throw WindowMovieError.audioFailed }
            audioFrames += Int64(length)
        }
        return true
    }

    func appendAudio(_ sample: CMSampleBuffer) throws {
        let t = sample.presentationTimeStamp
        guard !finished, let started, lastVideo != nil, t.isNumeric, t >= started,
              lastAudio.map({ t > $0 }) ?? true, sample.isValid, CMSampleBufferDataIsReady(sample) else { return }
        guard writer.status == .writing else { throw WindowMovieError.saveFailed }
        guard let description = sample.formatDescription,
              let d = CMAudioFormatDescriptionGetStreamBasicDescription(description)?.pointee,
              d.mFormatID == kAudioFormatLinearPCM && d.mSampleRate == 48_000 && d.mChannelsPerFrame == 2 else {
            throw WindowMovieError.audioFailed
        }
        audioFormat = description
        let requested = CMTimeConvertScale(t - started, timescale: 48_000, method: .default).value
        guard requested + 2 >= audioFrames, try silence(through: t), audio.isReadyForMoreMediaData else { return }
        guard audio.append(sample) else { throw WindowMovieError.audioFailed }
        audioFrames += Int64(sample.numSamples)
        lastAudio = t
        // ScreenCaptureKit may deliver continuous all-zero buffers while the
        // app is muted. The existence of a track alone is not proof of sound.
        if !hasSignal { hasSignal = Self.containsSignal(sample, format: d) }
    }

    static func containsSignal(_ sample: CMSampleBuffer, format d: AudioStreamBasicDescription) -> Bool {
        (try? sample.withAudioBufferList { buffers, _ in
            for buffer in buffers {
                guard let data = buffer.mData, buffer.mDataByteSize > 0 else { continue }
                let raw = UnsafeRawBufferPointer(start: data, count: Int(buffer.mDataByteSize))
                if d.mFormatFlags & kAudioFormatFlagIsFloat != 0, d.mBitsPerChannel == 32 {
                    if raw.bindMemory(to: Float.self).contains(where: { $0.isFinite && abs($0) > 0.00001 }) { return true }
                } else if raw.contains(where: { $0 != 0 }) { return true }
            }
            return false
        }) ?? false
    }

    func cancel() {
        if writer.status == .writing { writer.cancelWriting() }
        finished = true
        try? FileManager.default.removeItem(at: staging)
    }

    func finish(at end: CMTime, interrupted: Bool, done: @escaping (WindowMovieEvent) -> Void) {
        guard !finished else { return }
        guard let lastVideo else {
            cancel()
            done(.failed(.noFrames))
            return
        }
        guard writer.status == .writing else {
            cancel()
            done(.failed(.saveFailed))
            return
        }
        let finalTime = max(end, lastVideo + CMTime(value: 1, timescale: 30))
        do { try silence(through: finalTime) }
        catch { cancel(); done(.failed(.audioFailed)); return }
        finished = true
        writer.endSession(atSourceTime: finalTime)
        video.markAsFinished()
        audio.markAsFinished()
        writer.finishWriting { [self] in
            let manager = FileManager.default
            let result: WindowMovieEvent
            do {
                guard writer.status == .completed else { throw WindowMovieError.saveFailed }
                try manager.setAttributes([.posixPermissions: 0o600], ofItemAtPath: writer.outputURL.path)
                // A collision must never overwrite an existing movie.
                try manager.moveItem(at: writer.outputURL, to: destination)
                result = .saved(destination, hasAudio: hasSignal, interrupted: interrupted)
            } catch { result = .failed(.saveFailed) }
            try? manager.removeItem(at: staging)
            done(result)
        }
    }
}

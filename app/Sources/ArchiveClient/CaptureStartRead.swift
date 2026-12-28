import Foundation

enum CaptureStartReadFailure: Error, Equatable {
    case timedOut
    case requestPending
}

/// A shareable-content request can fail to call back. Stop waiting without
/// starting another system request while that request remains outstanding.
final class CaptureStartRead<Value>: @unchecked Sendable {

    private struct Request {
        let id: UUID
        var waiter: CheckedContinuation<Value, Error>?
    }

    private let lock = NSLock()
    private var request: Request?

    var isPending: Bool { lock.withLock { request != nil } }

    func read(timeout: DispatchTimeInterval,
              start: (@escaping (Result<Value, Error>) -> Void) -> Void) async throws -> Value {
        try await withCheckedThrowingContinuation { continuation in
            let id = UUID()
            let accepted = lock.withLock {
                guard request == nil else { return false }
                request = Request(id: id, waiter: continuation)
                return true
            }
            guard accepted else {
                continuation.resume(throwing: CaptureStartReadFailure.requestPending)
                return
            }

            DispatchQueue.global(qos: .userInitiated).asyncAfter(deadline: .now() + timeout) { [self] in
                let waiter = lock.withLock { () -> CheckedContinuation<Value, Error>? in
                    guard request?.id == id else { return nil }
                    let current = request?.waiter
                    request?.waiter = nil
                    return current
                }
                waiter?.resume(throwing: CaptureStartReadFailure.timedOut)
            }
            start { [self] result in
                let waiter = lock.withLock { () -> CheckedContinuation<Value, Error>? in
                    guard request?.id == id else { return nil }
                    let current = request?.waiter
                    request = nil
                    return current
                }
                waiter?.resume(with: result)
            }
        }
    }
}

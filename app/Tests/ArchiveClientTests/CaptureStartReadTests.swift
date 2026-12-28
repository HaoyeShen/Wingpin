import Foundation
import Testing
@testable import ArchiveClient

@Suite struct CaptureStartReadTests {
    @Test func normalResultCompletesAndAllowsAnotherRequest() async throws {
        let query = CaptureStartRead<Int>()
        for value in [1, 2] {
            let answer = try await query.read(timeout: .seconds(1)) { finish in
                finish(.success(value))
            }
            #expect(answer == value)
            #expect(!query.isPending)
        }
    }

    @Test func timeoutReportsFailureWithoutLaunchingAnotherSystemRead() async throws {
        let query = CaptureStartRead<Int>()
        var answer: ((Result<Int, Error>) -> Void)?
        await #expect(throws: CaptureStartReadFailure.timedOut) {
            _ = try await query.read(timeout: .milliseconds(25)) { answer = $0 }
        }
        let finishOriginal = try #require(answer)
        #expect(query.isPending)
        var startedAgain = false
        await #expect(throws: CaptureStartReadFailure.requestPending) {
            _ = try await query.read(timeout: .seconds(1)) { _ in startedAgain = true }
        }
        #expect(!startedAgain)
        finishOriginal(.success(3))
        finishOriginal(.success(4))
        #expect(!query.isPending)

        let fresh = try await query.read(timeout: .seconds(1)) { finish in
            finishOriginal(.success(5))
            finish(.success(6))
        }
        #expect(fresh == 6)
        #expect(!query.isPending)
    }
}

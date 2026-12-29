import ApplicationServices
import Foundation
import Testing
@testable import ArchiveClient

/// Privacy decisions for native tables, separate from masked video delivery.
@Suite struct NativeTablePrivacyTests {
    typealias Failure = AXSearch.TableFailure
    typealias Strings = SecureFieldMask.AXRead<String>
    typealias Children = SecureFieldMask.AXRead<[Int]>

    @Test func passwordRoleAndSubroleRefuseBeforeReadingAnyChild() {
        let check = AXSearch.TableAudit()
        var read = false
        func children() -> Children { read = true; return .value([1]) }
        for (role, subrole) in [("AXTextField", "AXSecureTextField"), ("AXSecureTextField", "")] {
            #expect(throws: Failure.protected) {
                try check.inspect(.value(role), .value(subrole), children: children())
            }
        }
        #expect(!read)
    }

    @Test func unreadableAttributesOrOpaquePageRejectTheWholeTable() {
        let check = AXSearch.TableAudit()
        let unknown: [(Strings, Strings, Children)] = [
            (.absent, .absent, .value([])),
            (.failed(.apiDisabled), .absent, .value([])),
            (.value(""), .absent, .value([])),
            (.value("AXUnknown"), .absent, .value([])),
            (.value("AXTextField"), .failed(.cannotComplete), .absent),
            (.value("AXButton"), .absent, .failed(.invalidUIElement)),
            (.value("AXWindow"), .absent, .absent),
            (.value("AXWindow"), .absent, .value([])),
            (.value("AXGroup"), .absent, .absent),
            (.value("AXWebArea"), .absent, .value([])),
            (.value("AXWebArea"), .absent, .absent)
        ]
        for (role, subrole, children) in unknown {
            #expect(throws: Failure.incomplete) { try check.inspect(role, subrole, children: children) }
        }
    }

    @Test func ordinaryLeafAndCompleteWindowAreNotRefused() throws {
        let check = AXSearch.TableAudit()
        let (role, subrole, leaf) = try check.inspect(.value("AXButton"), .absent, children: Children.absent)
        #expect(role == "AXButton" && subrole == "" && leaf.isEmpty)
        let (_, _, rows) = try check.inspect(.value("AXWindow"), .value("AXStandardWindow"), children: Children.value([1, 2]))
        #expect(rows == [1, 2])
        for leafRole in ["AXValueIndicator", "AXSplitter", "AXLayoutArea"] {
            let (r, _, empty) = try check.inspect(.value(leafRole), .absent, children: Children.absent)
            #expect(r == leafRole && empty.isEmpty)
        }
        var genericFailure = AXError.failure
        let descFail = try #require(AXValueCreate(.axError, &genericFailure))
        let names: [AnyObject] = ["编辑区" as NSString, descFail, NSNull(), NSNumber(value: 1)]
        let meta = try check.decodeMetadata(names + ["帮助" as NSString], confirming: false) { _ in nil }
        #expect(meta.title == "编辑区" && meta.label.isEmpty)
    }

    @Test func expiredOrPartiallyTraversedTreeIsNotAPartialTable() throws {
        let expired = AXSearch.TableAudit(deadline: ProcessInfo.processInfo.systemUptime - 1)
        #expect(throws: Failure.incomplete) { try expired.check() }
        let valid = AXSearch.TableAudit()
        try valid.check(pending: 4, remaining: 4)
        #expect(throws: Failure.incomplete) { try valid.check(pending: 4, remaining: 3) }
        #expect(throws: Failure.incomplete) { try valid.check(pending: 1) }
    }

    @Test func batchedLabelsAndStateUseSeparateSlotsAndNoFieldValue() throws {
        let audit = AXSearch.TableAudit()
        var absent = AXError.attributeUnsupported
        let empty = try #require(AXValueCreate(.axError, &absent))
        let names: [AnyObject] = ["同步" as NSString, empty, NSNull(), NSNumber(value: 9)]
        var reads = [Int]()
        let initial = try audit.decodeMetadata(names + ["帮助" as NSString], confirming: false) { i in
            reads.append(i)
            return "占位" as NSString
        }
        #expect(reads == [2])
        #expect(initial.title == "同步" && initial.label.isEmpty && initial.placeholder == "占位")
        #expect(initial.id == "9" && initial.help == "帮助")
        let final = try audit.decodeMetadata(names + [NSNumber(value: false)], confirming: true) { _ in nil }
        #expect(final.help.isEmpty && !final.enabled && final.placeholder.isEmpty)
    }

    @Test func ambiguousBatchErrorsRefuseTheEntireWindow() throws {
        let audit = AXSearch.TableAudit()
        var timeout = AXError.cannotComplete
        let failed = try #require(AXValueCreate(.axError, &timeout))
        let names = [AnyObject](repeating: "普通" as NSString, count: 4)
        for row in [names, names + [failed], names + ["false" as NSString],
                    names + [NSNull()], names + [NSNumber(value: true), failed]] {
            #expect(throws: Failure.incomplete) {
                try audit.decodeMetadata(row, confirming: true) { _ in throw Failure.incomplete }
            }
        }
        for i in 0..<5 {
            var row = names + ["帮助" as NSString]
            row[i] = failed
            #expect(throws: Failure.incomplete) {
                try audit.decodeMetadata(row, confirming: false) { _ in nil }
            }
        }
    }
}

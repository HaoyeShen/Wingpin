import ApplicationServices
import Foundation
import Testing
@testable import ArchiveClient
@testable import ArchiveCore

/// Only fake AX attributes and a recording poster. No app is opened.
@Suite struct BackgroundSelectAllTests {
    final class Field {
        var value = "海棠"
        var range = NSRange(location: 2, length: 0)
        var focused = true
        var writes: [String] = []
        var reads = 0

        func field() -> Executor.AXTextField {
            var field = Executor.AXTextField(readValue: { self.reads += 1; return self.value }, isSettable: { _ in true },
                set: { attribute, text in
                    self.writes.append(attribute)
                    self.value = attribute == kAXValueAttribute ? text :
                        (self.value as NSString).replacingCharacters(in: self.range, with: text)
                    self.range = NSRange(location: self.value.utf16.count, length: 0)
                    return true
                })
            field.readRange = { self.range }
            field.setRange = { self.range = $0; return true }
            return field
        }
    }

    func executor() -> Executor {
        let ex = Executor(mode: .background, poster: RecordingPoster())
        ex.resolveOpen = { _ in .app(path: "/tmp/FixtureApp.app") }
        ex.performOpen = { _, _ in nil }
        ex.runningPID = { _ in 42 }
        _ = ex.execute(.open(target: "FixtureApp"), mapping: nil)  // route plain type to the stub pid
        ex.axTypeSettleTimeout = 0
        return ex
    }

    @Test func onlyAnExactSelectAllWithoutHeldInputMatches() {
        var held = HeldState()
        #expect(Executor.isSelectAll(["cmd", "a"], held: held))
        #expect(Executor.isSelectAll(["rightcmd", "a"], held: held))
        for keys in [["cmd", "c"], ["cmd", "shift", "a"], ["a"], ["control", "a"]] {
            #expect(!Executor.isSelectAll(keys, held: held))
        }
        held.keys = ["shift"]
        #expect(!Executor.isSelectAll(["cmd", "a"], held: held))
    }

    @Test func replacingIdenticalTextNeverAppends() {
        let ex = executor(), input = Field()
        input.value = "松竹🍎"
        for text in ["海棠", "海棠"] {
            let out = ex.selectAll(field: input.field(), pid: 42, planned: []) { _ in input.focused }
            #expect(out.ok && out.via == "ax-select-all")
            #expect(input.range == NSRange(location: 0, length: input.value.utf16.count))
            #expect(ex.execute(.type(text: text), mapping: nil).ok)
            #expect(input.value == text && ex.selectedAll == nil)
        }
        #expect(input.writes == [kAXSelectedTextAttribute, kAXSelectedTextAttribute])
        #expect(ex.postedCount == 0)
    }

    @Test func aWebEditorThatIgnoresSelectedTextGetsOneWholeValueWrite() throws {
        for route in ["cmd-a", "element", "already-selected"] {
            let ex = executor(), input = Field()
            input.value = "旧的🌙\n内容"
            let text = "新的🍎\n第二段"
            var field = input.field()
            field.isWebEditor = { true }
            // WebKit can advertise AXSelectedText and acknowledge its setter
            // without changing the DOM. AXValue works on the same selection.
            field.set = { attribute, replacement in
                input.writes.append(attribute)
                if attribute == kAXValueAttribute { input.value = replacement }
                return true
            }
            let result: ExecOutcome
            if route == "already-selected" {
                input.range = NSRange(location: 0, length: input.value.utf16.count)
                result = try #require(ex.axType(text, field: field, planned: []))
            } else {
                #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in input.focused }.ok)
                if route == "element" {
                    let selection = try #require(ex.selectedAll)
                    let node = AXNode.application(pid: ProcessInfo.processInfo.processIdentifier)
                    result = ex.replaceSelection(selection, text: text, pid: 42, requested: node, planned: [])
                } else {
                    result = ex.execute(.type(text: text), mapping: nil)
                }
            }
            #expect(result.ok && result.via == "ax-value")
            #expect(input.value == text && input.writes == [kAXValueAttribute])
            #expect(result.observed["value"] == nil && ex.postedCount == 0)
        }
    }

    @Test func explicitWebSelectAllCanExcludeOneProvenNoneditableParagraphEnd() {
        for value in ["\n", "原文🌙\n", "原文🌙\n\n", "甲\n乙\n\n\n"] {
            let ex = executor(), input = Field()
            input.value = value
            var field = input.field()
            field.isWebEditor = { true }
            field.setRange = {
                #expect($0 == NSRange(location: 0, length: value.utf16.count))
                input.range = NSRange(location: 0, length: $0.length - 1)
                return true
            }
            var probes = 0
            field.excludesTerminalBreak = { length in
                probes += 1
                return length == value.utf16.count
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
            #expect(ex.execute(.type(text: "新内容🍎"), mapping: nil).ok)
            #expect(input.value == "新内容🍎" && input.writes == [kAXValueAttribute])
            #expect(probes == 2 && ex.postedCount == 0 && ex.selectedAll == nil)
        }
    }

    @Test func aPartialRangeWithoutProofOfOneNoneditableEndIsNotSelectAll() {
        for issue in ["not-web", "single-line", "real-lf", "no-lf", "crlf", "prefix", "two", "read-only"] {
            let ex = executor(), input = Field()
            input.value = issue == "no-lf" ? "甲乙丙" : (issue == "crlf" ? "甲乙\r\n" : "甲乙\n")
            var field = input.field()
            field.isWebEditor = { issue != "not-web" }
            field.role = issue == "single-line" ? kAXTextFieldRole : kAXTextAreaRole
            field.excludesTerminalBreak = { _ in issue != "real-lf" }
            field.isSettable = { $0 != kAXValueAttribute || issue != "read-only" }
            field.setRange = {
                input.range = NSRange(location: issue == "prefix" ? 1 : 0, length: $0.length - (issue == "two" ? 2 : 1))
                return true
            }
            let result = ex.selectAll(field: field, pid: 42, planned: []) { _ in true }
            #expect(result.error == "selection_unverified" && ex.selectedAll == nil, "\(issue)")
            #expect(input.writes.isEmpty && ex.postedCount == 0)
        }
    }

    @Test func recheckTheParagraphEndAndTargetBeforeReplacing() {
        for issue in ["lost-proof", "web", "not-writable", "edited", "selection", "cancel"] {
            let ex = executor(), input = Field()
            input.value = "甲乙\n"
            var field = input.field(), selected = false, cancelled = false
            ex.cancelled = { cancelled }
            field.isWebEditor = { !selected || issue != "web" }
            field.isSettable = { !selected || issue != "not-writable" || $0 != kAXValueAttribute }
            field.setRange = { input.range = NSRange(location: 0, length: $0.length - 1); return true }
            field.excludesTerminalBreak = { _ in
                if selected {
                    if issue == "edited" { input.value = "丙丁\n" }
                    if issue == "selection" { input.range.length = 0 }
                    if issue == "cancel" { cancelled = true }
                }
                return !selected || issue != "lost-proof"
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
            selected = true
            #expect(ex.execute(.type(text: "新月"), mapping: nil).error == "stale_target")
            #expect(input.writes.isEmpty && ex.postedCount == 0)
        }
    }

    @Test func anEmptyWebEditorCanBeFilledOnceWithoutFirstTryingSelectionInsertion() throws {
        for original in ["", "\n"] {
            let ex = executor(), input = Field()
            input.value = original
            input.range = NSRange(location: 0, length: 0)
            var field = input.field()
            field.isWebEditor = { true }
            field.excludesTerminalBreak = { $0 == 1 && original == "\n" }
            let result = try #require(ex.axType("消息🍏", field: field, planned: []))
            #expect(result.ok && input.writes == [kAXValueAttribute] && input.value == "消息🍏")
            #expect(ex.postedCount == 0 && result.observed["value"] == nil)
        }
    }

    @Test func anIgnoredPartialInsertionDoesNotAppendAtTheEndOrPostKeys() throws {
        for range in [NSRange(location: 1, length: 0), NSRange(location: 1, length: 1)] {
            let ex = executor(), input = Field()
            input.range = range
            var field = input.field()
            field.isWebEditor = { true }
            field.set = { attr, _ in input.writes.append(attr); return true }
            let result = try #require(ex.axType("月", field: field, planned: []))
            #expect(result.error == "interrupted" && input.value == "海棠")
            #expect(input.writes == [kAXSelectedTextAttribute] && ex.postedCount == 0)
        }
    }

    @Test func neverSelectAfterCancellationOrReplaceAfterCaptureBindingIsRevoked() throws {
        let ex = executor(), input = Field()
        var binding = true
        var field = input.field()
        field.isWebEditor = { true }
        ex.cancelled = { true }
        #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.error == "stale_target")
        #expect(input.reads == 0 && input.range.length == 0)
        ex.cancelled = nil
        field.isSettable = { attr in
            if attr == kAXValueAttribute { binding = false }
            return true
        }
        #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
        let selection = try #require(ex.selectedAll)
        let result = ex.replaceSelection(selection, text: "海月", pid: 42, requested: nil, planned: [],
                                         stillBound: { binding })
        #expect(result.error == "stale_target" && input.writes.isEmpty && ex.postedCount == 0)
    }

    @Test func webReplacementNeverOverwritesAnEditMadeDuringAttributeDiscovery() {
        for change in ["focus", "selection", "value", "cancel", "privacy"] {
            let ex = executor(), input = Field()
            var field = input.field(), safe = true
            field.safeToVerify = { safe }
            field.isWebEditor = {
                if change == "focus" { input.focused = false }
                if change == "selection" { input.range = NSRange(location: 1, length: 1) }
                if change == "value" { input.value = "海风" }
                if change == "cancel" { ex.cancelled = { true } }
                if change == "privacy" { safe = false }
                return true
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in input.focused }.ok)
            let result = ex.execute(.type(text: "预期"), mapping: nil)
            #expect(!result.ok && result.error == "stale_target" && result.via == "none")
            #expect(input.writes.isEmpty && ex.postedCount == 0)
        }
    }

    @Test func aWebValueMismatchIsNotReplayedAsAnInsertionOrKeyboardInput() {
        for change in ["partial", "ignored", "extra", "doubled", "failed", "unreadable", "stopped"] {
            let ex = executor(), input = Field()
            var field = input.field()
            field.isWebEditor = { true }
            field.readValue = { change == "unreadable" && !input.writes.isEmpty ? nil : input.value }
            field.set = { attribute, replacement in
                input.writes.append(attribute)
                switch change {
                case "partial": input.value = String(replacement.prefix(1))
                case "extra": input.value += replacement
                case "doubled": input.value = replacement + replacement
                case "stopped": input.value = replacement; ex.cancelled = { true }
                default: break
                }
                return change != "failed"
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
            let result = ex.execute(.type(text: "目标"), mapping: nil)
            #expect(!result.ok && result.error == "replacement_unverified")
            #expect(input.writes == [kAXValueAttribute] && ex.postedCount == 0)
            #expect(result.observed.isEmpty && ex.selectedAll == nil)
        }
    }

    @Test func aPartialWebSelectionAndAnInsertOnlyBridgeStillUseSelectedText() throws {
        for whole in [false, true] {
            let ex = executor(), input = Field()
            var field = input.field()
            field.isWebEditor = { true }
            field.isSettable = { !whole || $0 != kAXValueAttribute }
            input.range = NSRange(location: 0, length: whole ? 2 : 1)
            let result = try #require(ex.axType("山", field: field, planned: []))
            #expect(result.ok && input.value == (whole ? "山" : "山棠"))
            #expect(input.writes == [kAXSelectedTextAttribute] && ex.postedCount == 0)
        }
    }

    @Test func elementReplacementChecksTheTargetAndUsesValueWithoutAppending() throws {
        let ex = executor(), input = Field()
        var field = input.field()
        field.isSettable = { $0 != kAXSelectedTextAttribute }
        // This handle only distinguishes an element request from a plain type.
        // No AX attribute is queried.
        let node = AXNode.application(pid: ProcessInfo.processInfo.processIdentifier)
        for same in [false, true] {
            _ = ex.selectAll(field: field, pid: 42, planned: []) { $0 == nil || same }
            let selection = try #require(ex.selectedAll)
            let out = ex.replaceSelection(selection, text: "新月", pid: 42, requested: node, planned: [])
            #expect(out.ok == same)
            #expect(input.value == (same ? "新月" : "海棠"))
        }
        #expect(input.writes == [kAXValueAttribute])
    }

    @Test func changedProcessFocusValueOrRangeRefusesTheWrite() {
        for change in ["pid", "focus", "value", "range"] {
            let ex = executor(), input = Field()
            _ = ex.selectAll(field: input.field(), pid: change == "pid" ? 41 : 42, planned: []) { _ in input.focused }
            if change == "focus" { input.focused = false }
            if change == "value" { input.value = "海风" }  // same length
            if change == "range" { input.range = NSRange(location: 2, length: 0) }
            #expect(ex.execute(.type(text: "新月"), mapping: nil).error == "stale_target")
            #expect(ex.selectedAll == nil && input.writes.isEmpty && ex.postedCount == 0)
        }
    }

    @Test func ignoredSelectionOrWriteIsNeverRetriedAsAnAppend() {
        let ex = executor(), input = Field()
        var field = input.field()
        field.setRange = { _ in true }
        #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.error == "selection_unverified")
        #expect(ex.selectedAll == nil)
        field = input.field()
        field.set = { attr, _ in input.writes.append(attr); return true }
        _ = ex.selectAll(field: field, pid: 42, planned: []) { _ in true }
        #expect(ex.execute(.type(text: "新月"), mapping: nil).error == "replacement_unverified")
        #expect(input.writes.count == 1 && ex.postedCount == 0)
    }

    @Test func bridgeThatCannotReplaceIsIdentifiedBeforeAnyWrite() {
        let ex = executor(), input = Field()
        var field = input.field()
        field.isSettable = { $0 == kAXSelectedTextRangeAttribute }
        #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
        let result = ex.execute(.type(text: "new"), mapping: nil)
        #expect(!result.ok && result.error == "replacement_unsupported" && result.via == "none")
        #expect(input.writes.isEmpty && ex.postedCount == 0 && ex.selectedAll == nil)
    }

    @Test func delayedReplacementDoesNotRepeatAndStopsOnRevocation() {
        for change in ["exact", "slow", "unfocused", "unsafe", "cancel"] {
            let ex = executor(), input = Field()
            let original = input.value
            var field = input.field(), sleeps = 0
            var readable = true
            field.safeToVerify = { readable }
            field.readValue = {
                if input.writes.isEmpty { return original }
                #expect(input.focused && readable)
                return change == "exact" || sleeps >= 24 ? input.value : original
            }
            ex.axTypeSettleTimeout = 0.2
            ex.axTypeSleep = { _ in
                sleeps += 1
                if change == "unfocused" { input.focused = false }
                if change == "unsafe" { readable = false }
                if change == "cancel" { ex.cancelled = { true } }
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in input.focused }.ok)
            let result = ex.execute(.type(text: "测试🍎"), mapping: nil)
            #expect(input.writes.count == 1 && ex.postedCount == 0)
            if change == "slow" || change == "exact" {
                #expect(result.ok && sleeps == (change == "exact" ? 0 : 24))
            } else {
                #expect(result.error == "replacement_unverified" && sleeps == 1)
            }
            ex.axTypeSleep = { _ in }
        }
    }

    @Test func aWebParagraphMarkerNeedsMatchingCaretAndWholeNewValue() {
        for change in ["valid", "plain", "caret", "multiple", "prefix", "same", "missing-sentinel"] {
            let ex = executor(), input = Field()
            let text = "新月🍎"
            input.value = change == "missing-sentinel" ? "before" : (change == "same" ? text : "before") + "\n"
            var field = input.field()
            field.isWebEditor = { change != "plain" }
            field.set = { attribute, replacement in
                input.writes.append(attribute)
                input.value = (change == "prefix" ? "before" : "") + replacement + (change == "multiple" ? "\n\n" : "\n")
                input.range = NSRange(location: change == "caret" ? 0 : replacement.utf16.count, length: 0)
                return true
            }
            #expect(ex.selectAll(field: field, pid: 42, planned: []) { _ in true }.ok)
            let result = ex.execute(.type(text: text), mapping: nil)
            #expect(result.ok == (change == "valid"))
            if !result.ok { #expect(result.error == "replacement_unverified") }
            #expect(input.writes.count == 1 && ex.postedCount == 0)
        }
    }

    @Test func stopAndInterveningCommandsDiscardTheSelection() {
        let ex = executor(), input = Field()
        _ = ex.selectAll(field: input.field(), pid: 42, planned: []) { _ in true }
        ex.releaseAll()
        #expect(ex.selectedAll == nil)
        _ = ex.selectAll(field: input.field(), pid: 42, planned: []) { _ in true }
        _ = ex.execute(.say(text: "next"), mapping: nil)
        #expect(ex.selectedAll == nil)
    }

    @Test func insertNeverRetriesAfterLosingEvidenceOrBinding() {
        for change in ["focus", "cancel", "unsafe", "partial", "unreadable", "timeout", "before"] {
            let ex = executor()
            var writes = 0, reads = 0, sleeps = 0
            ex.axTypeSettleTimeout = 0.02
            ex.axTypeSleep = { _ in sleeps += 1 }
            ex.cancelled = { change == "cancel" && writes > 0 }
            var field = Executor.AXTextField(
                readValue: {
                    reads += 1
                    if writes == 0 { return "base" }
                    return change == "unreadable" ? nil : "base+"
                },
                isSettable: { _ in true },
                set: { _, _ in writes += 1; return change != "timeout" })
            field.safeToVerify = { change != "before" && (change != "unsafe" || writes == 0) }
            let result = ex.axType("next", field: field, planned: []) { change != "focus" || writes == 0 }
            if change == "before" {
                #expect(result?.error == "stale_target" && writes == 0 && reads == 0)
            } else {
                #expect(result?.ok == false && result?.error == "interrupted" && writes == 1)
                if ["focus", "cancel", "unsafe", "timeout"].contains(change) { #expect(sleeps == 0 && reads == 1) }
            }
        }
    }

    @Test func secureValueIsNeverRead() {
        let ex = Executor(mode: .background, poster: RecordingPoster()), input = Field()
        var secure = input.field()
        secure.isSecure = true
        #expect(!ex.selectAll(field: secure, pid: 42, planned: []) { _ in true }.ok)
        #expect(ex.axType("example", field: secure, planned: [])?.ok == true)
        #expect(input.reads == 0)
    }
}

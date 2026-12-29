import ApplicationServices
import Foundation
import Testing
@testable import ArchiveClient
@testable import ArchiveCore

@Suite struct VerifiedEditTests {
    private func verify(_ before: String, _ range: NSRange?, _ insert: String, _ after: String,
                        _ expected: Bool, wholeValue: Bool = false, at line: Int = #line) {
        var count = 0
        let ex = Executor(mode:.background,poster:RecordingPoster())
        ex.axTypeSettleTimeout = 0
        var field = Executor.AXTextField(readValue:{ count == 0 ? before : after },
            isSettable:{ !wholeValue || $0 == kAXValueAttribute },set:{ _,_ in count += 1; return true })
        field.readRange = { range }
        let out = ex.axType(insert,field:field,planned:[])
        #expect(count == 1 && ex.postedCount == 0)
        #expect(out?.ok == expected, "verification case at line \(line)")
        if !expected {
            #expect(out?.error == "interrupted" && out?.observed.isEmpty == true)
        }
    }

    @Test func partialInsertChecksPrefixAndSuffixInUTF16() {
        let caret = NSRange(location:1,length:0)
        let word = NSRange(location:1,length:2)
        verify("甲🍏乙",word,"海","甲海乙",true)
        verify("甲🍏乙",word,"海","甲海海乙",false)
        verify("甲🍏乙",word,"海","甲🍏乙海",false)
        verify("海旧文",caret,"海","海旧文！",false)
        verify("海旧文",caret,"海","海海旧文",true)
        verify("甲乙",caret,"新","新甲乙",false)
        verify("甲乙",caret,"新","甲新",false)
        verify("甲乙",caret,"新","新",false)
        verify("甲乙",caret,"新","甲新乙",true)
        verify("甲乙",caret,"a b","甲a\u{00a0}b乙",true)
        verify("甲乙",caret,"a\nb","甲a\r\nb乙",true)
        verify("a🍏b",NSRange(location:3,length:0),"🍏","a🍏🍏b",true)
        verify("aaa",NSRange(location:2,length:0),"aa","aaaaa",true)
    }
    @Test func wholeValueWriteRequiresTheIntendedAppend() {
        verify("旧",nil,"新","旧新",true,wholeValue:true)
        verify("旧",nil,"新","新旧",false,wholeValue:true)
        verify("旧",nil,"新","旧新新",false,wholeValue:true)
        verify("旧新",nil,"新","新新旧",false,wholeValue:true)
        verify("旧新",nil,"新","旧新新",true,wholeValue:true)
        verify("aaa",nil,"aa","aaaaa",true,wholeValue:true)
        verify("\n",nil,"新","新\n",false,wholeValue:true)
    }
    @Test func invalidOrChangedRangeRefusesBeforeWrite() {
        for bad in [NSRange(location:2,length:0), NSRange(location:0,length:2),
                    NSRange(location:4,length:1), NSRange(location:-1,length:1),
                    NSRange(location:NSNotFound,length:1), NSRange(location:1,length:Int.max),
                    NSRange(location:0,length:0)] {
            var writes = 0, reads = 0
            var field = Executor.AXTextField(readValue: { "甲🍏乙" }, isSettable: { _ in true },
                                            set:{ _,_ in writes += 1; return true })
            field.readRange = { reads += 1; return reads == 1 ? bad : NSRange(location:3,length:0) }
            let ex = Executor(mode:.background,poster:RecordingPoster())
            ex.axTypeSettleTimeout = 0
            let result = ex.axType("新",field:field,planned:[])
            #expect(result?.error == "stale_target")
            #expect(writes == 0 && ex.postedCount == 0)
        }
    }
    @Test func correctDelayedInsertionIsAcceptedExactlyOnce() {
        let ex = Executor(mode:.background,poster:RecordingPoster())
        ex.axTypeSettleTimeout = 0.05
        var writes = 0, sleeps = 0
        var field = Executor.AXTextField(
            readValue:{ writes == 0 ? "光海" : sleeps == 0 ? "光海!" : "光海海" },
            isSettable:{ _ in true },set:{ _,_ in writes += 1; return true })
        field.readRange = { NSRange(location:1,length:0) }
        ex.axTypeSleep = { _ in sleeps += 1 }
        let out = ex.axType("海",field:field,planned:[])
        #expect(out?.ok == true && sleeps == 1 && writes == 1)
        #expect(ex.postedCount == 0)
    }
}

extension VerifiedEditTests {
    @Test func noRangeRequiresOneCoherentEdit() {
        verify("海岸", nil, "海", "海岸!", false)
        verify("海岸", nil, "海", "海海岸", true)
        verify("海岸", nil, "海", "海岸海", true)
        verify("甲乙丙", nil, "新", "甲新丙", true)
        verify("甲乙丙", nil, "新", "甲新文", false)
        verify("甲乙丙", nil, "新", "外甲新丙", false)
        verify("基础", nil, "测", "基础测测", false)
        verify("👩🏽‍💻乙", nil, "加", "👩🏽‍💻加乙", true)
        verify("a", nil, "b", "ab", true)
    }

    @Test func valueChangesBeforeInsertCannotOverwriteTheNewText() {
        for append in [true,false] {
            var count = 0, reads = 0
            let ex = Executor(mode:.background,poster:RecordingPoster())
            var field = Executor.AXTextField(
                readValue:{ reads += 1; return reads == 1 ? "甲🍏" : "甲🍊" },
                isSettable:{ append ? $0 == kAXValueAttribute : true },
                set:{ _,_ in count += 1; return true })
            field.readRange = { NSRange(location:3,length:0) }
            #expect(ex.axType("乙",field:field,planned:[])?.error == "stale_target")
            #expect(count == 0 && ex.postedCount == 0)
        }
    }

    @Test func secureFieldDoesNotReadSelectionOrValueAndFocusChangesPreventFallback() {
        var count = 0
        let ex = Executor(mode:.background,poster:RecordingPoster())
        var field = Executor.AXTextField(isSecure:true,
            readValue:{ Issue.record("unexpected value read"); return nil },
            isSettable:{ _ in true },set:{ _,_ in count += 1; return true })
        field.readRange = { Issue.record("unexpected range read"); return nil }
        let result = ex.axType("fixture",field:field,planned:[])
        #expect(result?.ok == true && count == 1 && result?.observed["value"] == nil)
    }

    @Test func ordinaryRangeSubstitutionsAndRepeatedTokens() {
        for before in ["海海海","hello hello","a🍏b","草\r\n草","Cafe\u{301}", "👩🏽‍💻你"] {
            for start in 0...before.count {
                for end in start...before.count {
                    let lo = before.index(before.startIndex,offsetBy:start)
                    let hi = before.index(before.startIndex,offsetBy:end)
                    let range = NSRange(lo..<hi,in:before)
                    for text in ["海","🍏","aa","!", "a b"] {
                        let after = before.replacingCharacters(in:lo..<hi,with:text)
                        #expect(Executor.expectedAXInsertion(text,into:before,range:range) == Executor.normalizeAXText(after))
                        if before != after {
                            #expect(Executor.matchesUnlocatedInsertion(text,before:Executor.normalizeAXText(before),after:Executor.normalizeAXText(after)))
                        }
                    }
                }
            }
        }
    }
}

extension VerifiedEditTests {
    @Test func transientProtectionOrAChangedUnlocatedEditNeverWrites() {
        for change in ["secure","value","range"] {
            var safe=true, reads=0, writes=0, ranges=0
            let ex = Executor(mode:.background,poster:RecordingPoster())
            var field = Executor.AXTextField(readValue:{
                #expect(safe)
                reads += 1
                if change=="secure" { safe=false }
                return change=="value" && reads>1 ? "now" : "before"
            }, isSettable:{ change != "value" || $0 == kAXValueAttribute },
               set:{ _,_ in writes += 1; return true })
            field.safeToVerify = { safe }
            field.readRange = {
                #expect(safe)
                ranges += 1
                return change=="range" && ranges>1 ? NSRange(location:2,length:0) : nil
            }
            #expect(ex.axType("!",field:field,planned:[])?.error=="stale_target")
            #expect(writes==0 && ex.postedCount==0)
        }
    }
}

extension VerifiedEditTests {
    @Test func nativeNewlinesAndUnverifiedWebBreaksAreEditable() {
        for before in ["\n","\r\n"] {
            for hasRange in [true,false] {
                for web in [true,false] {
                    var writes:[String]=[]
                    let ex=Executor(mode:.background,poster:RecordingPoster())
                    ex.axTypeSettleTimeout=0
                    var field=Executor.AXTextField(readValue:{ writes.last ?? before },
                        isSettable:{ $0==kAXValueAttribute },set:{ _,v in writes.append(v); return true })
                    field.readRange = { hasRange ? NSRange(location:before.utf16.count,length:0) : nil }
                    field.isWebEditor = { web }
                    field.excludesTerminalBreak = { _ in false }
                    let result=ex.axType("新",field:field,planned:[])
                    #expect(result?.ok == true && writes == [before+"新"])
                    #expect(ex.postedCount == 0)
                }
            }
        }
    }
}

extension VerifiedEditTests {
    @Test func selectionsUseScalarBoundariesWithoutSplittingSurrogates() {
        // AX reports UTF-16 offsets. An accent can be selected independently.
        verify("a\u{301}b", NSRange(location:1,length:0), "x", "ax\u{301}b", true)
        verify("a\u{301}b", NSRange(location:1,length:1), "!", "a!b", true)
        verify("a\u{301}b", NSRange(location:1,length:1), "!", "a\u{301}!b", false)
        verify("👩‍💻", NSRange(location:2,length:1), "和", "👩和💻", true)
        for (start,len) in [(1,0),(0,1),(4,0),(3,1),(1,3),(0,Int.max)] {
            #expect(Executor.expectedAXInsertion("!", into:"👩‍💻",range:NSRange(location:start,length:len)) == nil)
        }
    }

    @Test func chromiumAddressBarUsesAXValueForEmptyAndFullSelection() {
        for (before, range) in [("", NSRange(location: 0, length: 0)),
                                ("https://old.example", NSRange(location: 0, length: 19))] {
            var writes: [(String, String)] = []
            let ex = Executor(mode: .background, poster: RecordingPoster())
            ex.axTypeSettleTimeout = 0
            var field = Executor.AXTextField(
                readValue: { writes.last?.1 ?? before },
                isSettable: { $0 == kAXSelectedTextAttribute || $0 == kAXValueAttribute },
                set: { attr, val in writes.append((attr, val)); return true })
            field.role = kAXTextFieldRole
            field.readRange = { range }
            field.isChromiumAddressBar = { true }
            let result = ex.axType("https://example.com", field: field, planned: [])
            #expect(result?.ok == true && result?.via == "ax-value")
            #expect(writes.count == 1 && writes[0].0 == kAXValueAttribute && writes[0].1 == "https://example.com")
        }
    }

    @Test func insertWithoutRangeAcceptsCanonicalButNotCompatibilityVariants() {
        verify("AB",nil,"é","Ae\u{301}B",true)
        verify("AB",nil,"e\u{301}","AéB",true)
        verify("e\u{301}B",nil,"新","é新B",true)
        verify("eB",nil,"\u{301}","éB",true)
        verify("AB",nil,"é","AeB",false)
        verify("AB",nil,"é","AèB",false)
        verify("AB",nil,"é","Ae\u{301}!B",false)
        verify("AB",nil,"２","A2B",false)
        verify("AB",nil,"fi","AﬁB",false)
        verify("甲",nil,"","甲",true)
    }
}

extension VerifiedEditTests {
    @Test func invalidButUnchangedSurrogateRangeNeverReachesAnAXSetter() {
        for range in [NSRange(location:1,length:0), NSRange(location:3,length:1), NSRange(location:0,length:1)] {
            let ex=Executor(mode:.background,poster:RecordingPoster())
            ex.axTypeSettleTimeout=0
            var attempts=0
            var field=Executor.AXTextField(readValue:{ "👩‍💻" },
                isSettable:{_ in true},set:{_,_ in attempts += 1; return true})
            field.readRange={ range }
            let result=ex.axType("!",field:field,planned:[])
            #expect(attempts==0 && ex.postedCount==0)
            #expect(result?.error=="stale_target" && result?.postedAt == nil)
        }
    }
}

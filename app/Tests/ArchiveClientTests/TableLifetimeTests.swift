import ApplicationServices
import Foundation
import Testing
@testable import ArchiveClient
@testable import ArchiveCore

@MainActor
@Suite struct TableLifetimeTests {
    @Test func olderRowsCannotSurviveAChangeOfAuthority() throws {
        for change in ["geometry", "privacy", "capture", "stable"] {
            var cfg = SessionConfig()
            cfg.captureMode = .app
            cfg.targetApp = "Isolated fixture"
            let session = ClientSession(config:cfg)
            let geometry = DisplayGeometry(id:1,x:0,y:0,widthPt:640,heightPt:480,scale:1)
            let initial = Mapping(shotW:640,shotH:480,display:geometry)
            let changed = Mapping(shotW:320,shotH:240,display:geometry)
            let source = ScreenCapturer(options:session.configCapture(),clock:session.clock) { _ in }
            source.bound = ProcessIdentity(pid:123,startSec:10,startUsec:0)
            session.capturer = source
            session.recordMapping(initial,seq:1)
            var info = AXElementInfo(role:"AXButton",title:"Fixture",x:0,y:0,w:25,h:20)
            info.n = 1
            let snap = ElementSnapshot(role:info.role,name:"Fixture",frame:[0,0,25,20],enabled:true,pid:123)
            let entry = ElementEntry(info:info,actionable:true,snapshot:snap,ref:AXNode.application(pid:getpid()))
            let old = session.tables.add([entry])
            let prior = session.tables.add([entry])
            switch change {
            case "geometry":
                session.recordMapping(changed,seq:2)
                session.recordMapping(initial,seq:3)
            case "privacy":
                session.heldFrames(.focusedUnknown,since:0)
                session.heldFrames(nil,since:0)
            case "capture":
                let copy = ScreenCapturer(options:session.configCapture(),clock:session.clock) { _ in }
                copy.bound = source.bound
                session.capturer = copy
            default:
                for seq in 2...105 { session.recordMapping(initial,seq:UInt32(seq)) }
            }
            for key in [old,prior] {
                #expect((session.tables.lookup(table:key,n:1) != nil) == (change == "stable"))
            }
            let fresh = session.tables.add([entry])
            #expect(fresh != old && fresh != prior)
            #expect(session.tables.lookup(table:fresh,n:1) != nil)
            #expect(session.executor.postedCount == 0)
        }
    }
}

extension TableLifetimeTests {
    @Test func inputWorkAlreadyOffTheMainQueueCannotUseAnExpiredTable() {
        var cfg = SessionConfig()
        cfg.captureMode = .app
        cfg.targetApp = "Isolated fixture"
        let session = ClientSession(config:cfg)
        let display = DisplayGeometry(id:1,x:0,y:0,widthPt:640,heightPt:480,scale:1)
        let initial = Mapping(shotW:640,shotH:480,display:display)
        let source = ScreenCapturer(options:session.configCapture(),clock:session.clock) { _ in }
        session.capturer = source
        session.recordMapping(initial,seq:1)
        let first = session.elementPermission()
        session.recordMapping(initial,seq:2)
        #expect(first())
        session.recordMapping(Mapping(shotW:320,shotH:240,display:display),seq:3)
        session.recordMapping(initial,seq:4)
        #expect(!first())
        let second = session.elementPermission()
        session.heldFrames(.focusedUnknown,since:0)
        session.heldFrames(nil,since:1)
        #expect(!second())
        #expect(!session.elementPermission()())
        session.recordMapping(initial,seq:5)
        let third = session.elementPermission()
        #expect(third())
        source.stop()
        #expect(!third())
        session.capturer = ScreenCapturer(options:session.configCapture(),clock:session.clock) { _ in }
        // A new capture source must deliver its own frame before input.
        #expect(!session.elementPermission()())
        session.recordMapping(initial,seq:6)
        #expect(session.elementPermission()())
        #expect(!third() && !first() && !second())
        #expect(session.executor.postedCount == 0)
    }
}

extension TableLifetimeTests {
    @Test func repeatedHandleCannotEnterTheSameConcurrentBatchUnderAnotherTable() {
        var group = ClientSession.PressTargets()
        let process = AXNode.application(pid:getpid())
        let alias = AXNode.application(pid:getpid())
        let other = AXNode.systemWide
        let checks = [
            group.insert(table:"old",n:1,node:process),
            group.insert(table:"old",n:1,node:other),
            group.insert(table:"new",n:2,node:alias),
            group.insert(table:"new",n:2,node:other),
            group.insert(table:"new",n:3,node:other)
        ]
        #expect(checks == [true,false,false,true,false])
    }
    @Test func noLiveTargetAndLateResultsStayPrivate() {
        let session = ClientSession(config:SessionConfig())
        #expect(!session.elementPermission()())
        let sent = ExecOutcome(ok:true,via:"ax-insert",postedAt:0.25,
            observed:["value":"synthetic"],cursor:.init(x:1,y:2)).expiredElementResult
        #expect(!sent.ok && sent.error=="interrupted" && sent.observed.isEmpty)
        #expect(sent.postedAt==0.25 && sent.cursor==nil && sent.deliveryPhase=="结果待核实")
        let unposted = ExecOutcome(ok:false,via:"none",observed:["value":"synthetic"]).expiredElementResult
        #expect(unposted.error=="stale_target" && unposted.observed.isEmpty)
        #expect(session.executor.postedCount==0)
    }
}

extension TableLifetimeTests {
    @Test func aRecycledRowCannotKeepItsOldLabelOrNewCoordinates() {
        let map = Mapping(shotW:1280,shotH:720,
                          display:DisplayGeometry(id:2,x:-640,y:40,widthPt:640,heightPt:360,scale:2))
        let name=["同步","说明","","id1"].joined(separator:"\u{1F}")
        let original = ElementSnapshot(role:"AXCheckBox",name:name,frame:[-600,60,58,21],enabled:true,pid:99)
        var row=AXElementInfo(role:"AXCheckBox",title:"同步",label:"说明",id:"id1",value:"1",x:80,y:40,w:116,h:42)
        func matches(_ snapshot:ElementSnapshot) -> Bool {
            ElementReader.matches(row,snapshot:snapshot,mapping:map,pid:99)
        }
        #expect(matches(original))
        for change in ["role","pid","id","name","size","move","invalid","negative"] {
            var newer=original
            switch change {
            case "role": newer.role="AXButton"
            case "pid": newer.pid=100
            case "id": newer.name=name+"changed"
            case "name": newer.name="删除"
            case "size": newer.frame[2] += 2
            case "move": newer.frame[1] += 5
            case "invalid": newer.frame[0] = .nan
            default: newer.frame[2] = -1
            }
            #expect(!matches(newer))
        }
        row.value="0"
        #expect(matches(original)) // State is checked separately immediately before press.
        row.title="同步\u{1F}说明"
        #expect(!matches(original))
    }

    @Test func searchSubroleAndClippedWindowEdgePreserveCorrectRows() {
        let map=Mapping(shotW:640,shotH:360,display:DisplayGeometry(id:1,x:0,y:0,widthPt:640,heightPt:360,scale:1))
        let snap=ElementSnapshot(role:"AXTextField",name:"搜索\u{1F}\u{1F}\u{1F}",frame:[600,335,120,45],enabled:true,pid:42)
        let start=map.toShot(600,335)!, end=map.toShot(639.5,359.5)!
        let row=AXElementInfo(role:"AXSearchField",title:"搜索",x:start.x,y:start.y,w:end.x-start.x,h:end.y-start.y)
        #expect(ElementReader.matches(row,snapshot:snap,mapping:map,pid:42))
        var bad=snap
        for x in [Double.infinity,-Double.infinity,Double.nan,Double.greatestFiniteMagnitude] {
            bad.frame=[x,335,Double.greatestFiniteMagnitude,45]
            #expect(ElementCheck.changed(snap,bad) != nil)
        }
    }
}

extension TableLifetimeTests {
    @Test func onePixelCanOnlyRequestASecondStrictRead() {
        let map=Mapping(shotW:800,shotH:600,display:DisplayGeometry(id:9,x:-400,y:10,widthPt:400,heightPt:300,scale:2))
        let row=AXElementInfo(role:"AXButton",title:"提交",x:100,y:40,w:200,h:50)
        var s=ElementSnapshot(role:row.role,name:"提交\u{1F}\u{1F}\u{1F}",frame:[-350,30,100,25],enabled:true,pid:44)
        #expect(ElementReader.matches(row,snapshot:s,mapping:map,pid:44))
        s.frame[0] += 0.5
        #expect(!ElementReader.matches(row,snapshot:s,mapping:map,pid:44))
        #expect(ElementReader.projection(row,snapshot:s,mapping:map,pid:44) == .shifted)
        s.frame[0] += 2
        #expect(ElementReader.projection(row,snapshot:s,mapping:map,pid:44) == .invalid)
        s.frame[0] = -349.5
        s.name="删除\u{1F}\u{1F}\u{1F}"
        #expect(ElementReader.projection(row,snapshot:s,mapping:map,pid:44) == .invalid)
    }

    @Test func auditNeverRetriesAPrivacyFailureOrReusesTheFirstRows() throws {
        for mode in ["shift","again","incomplete","secure","changed","expired","newSecure"] {
            let audit=AXSearch.TableAudit(deadline:mode=="expired" ? 0 : .infinity)
            var passes=0
            do {
                let result:[String] = try ElementReader.stableRead(audit:audit,retryAllowed:{ mode != "changed" }) {
                    passes += 1
                    if mode=="secure" || (mode=="newSecure" && passes==2) { throw AXSearch.TableFailure.protected }
                    if mode=="incomplete" { throw AXSearch.TableFailure.incomplete }
                    if passes==1 || mode=="again" { throw ElementReader.PixelShift() }
                    return ["fresh"]
                }
                #expect(mode=="shift" && result==["fresh"])
            } catch let failure as AXSearch.TableFailure {
                #expect(mode != "shift")
                #expect(failure == (["secure","newSecure"].contains(mode) ? .protected : .incomplete))
            }
            #expect(passes == (["shift","again","newSecure"].contains(mode) ? 2:1))
        }
    }
}

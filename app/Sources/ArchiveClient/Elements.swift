import AppKit
import ArchiveCore

/// Reads the target app's element table (`ax.elements`) with the same walk
/// `ax.query` uses (`AXSearch`), and re-reads one element before acting.
///
/// Privacy: only the app the capture is bound to (pid plus start time) is
/// read, never another app; password fields and what is under them are never
/// listed; elements whose top-left is not on the frame are skipped.
public enum ElementReader {
    /// Roles the model acts on directly (listed first).
    static let actionable: Set<String> = AXNode.textRoles.union(AXNode.pressRoles).union(["AXCell", "AXRow"])

    public static func snapshot(_ n: AXNode) -> ElementSnapshot? {
        let role = n.role
        guard !role.isEmpty, let f = n.frame else { return nil }  // gone, or not on screen
        let name = [n.title, n.label, n.string("AXPlaceholderValue") ?? "", n.identifier].joined(separator: "\u{1F}")
        return ElementSnapshot(role: role, name: name, frame: [Double(f.minX), Double(f.minY), Double(f.width), Double(f.height)],
                               enabled: n.enabled, pid: n.pid)
    }

    // Build the numbered row and its executable handle from the same state.
    // A reused cell may have changed between traversal and snapshot. Comparing
    // only the second snapshot at execution time would accept its new label.
    enum Projection { case same, shifted, invalid }
    struct PixelShift: Error {}

    static func matches(_ info: AXElementInfo, snapshot: ElementSnapshot,
                        mapping: Mapping, pid: pid_t) -> Bool {
        projection(info,snapshot:snapshot,mapping:mapping,pid:pid) == .same
    }

    static func projection(_ info: AXElementInfo, snapshot: ElementSnapshot,
                           mapping: Mapping, pid: pid_t) -> Projection {
        let fields = [info.title, info.label, info.placeholder, info.id].map { $0 ?? "" }
        guard snapshot.pid == pid, pid > 0, snapshot.center != nil,
              info.role == snapshot.role || (info.role == "AXSearchField" && snapshot.role == "AXTextField"),
              !fields.contains(where: { $0.contains("\u{1F}") }),
              fields.joined(separator: "\u{1F}") == snapshot.name else { return .invalid }
        let f = snapshot.frame, display = mapping.display
        guard (f[0] + f[2]).isFinite, (f[1] + f[3]).isFinite,
              let start = mapping.toShot(f[0], f[1]),
              let end = mapping.toShot(min(f[0]+f[2], display.x + display.widthPt - 0.5),
                                       min(f[1]+f[3], display.y + display.heightPt - 0.5)) else { return .invalid }
        let current=[start.x,start.y,max(1,end.x-start.x),max(1,end.y-start.y)]
        let original=[info.x,info.y,info.w,info.h]
        if current == original { return .same }
        // Never act on an approximate match. One pixel of display-rounding
        // jitter permits a fresh scan, never acceptance of either old row.
        guard zip(current,original).allSatisfy({ abs(Double($0)-Double($1)) <= 1 }) else { return .invalid }
        return .shifted
    }

    static func stableRead<Rows>(audit: AXSearch.TableAudit?, retryAllowed: () -> Bool,
                                 read: () throws -> Rows) throws -> Rows {
        do { return try read() }
        catch is PixelShift {
            guard let audit else { throw AXSearch.TableFailure.incomplete }
            try audit.check()
            guard retryAllowed() else { throw AXSearch.TableFailure.incomplete }
            try audit.check()
            do { return try read() }
            catch is PixelShift { throw AXSearch.TableFailure.incomplete }
        }
    }

    /// The numbered table for one frame: actionable and enabled first, at most `limit`.
    public static func table(of app: NSRunningApplication?, mapping: Mapping?, limit: Int = ElementOrdering.defaultLimit,
                             window: CGRect? = nil, visible: [CGRect]? = nil)
        -> (entries: [ElementEntry<AXNode>], truncated: Bool)
    {
        (try? checkedTable(of: app, mapping: mapping, limit: limit, window: window, visible: visible)) ?? ([], true)
    }

    static func checkedTable(of app: NSRunningApplication?, mapping: Mapping?, limit: Int = ElementOrdering.defaultLimit,
                             window: CGRect? = nil, visible: [CGRect]? = nil,
                             retryAllowed: () -> Bool = { false })
        throws -> (entries: [ElementEntry<AXNode>], truncated: Bool)
    {
        let audit = window.map { _ in AXSearch.TableAudit() }
        return try stableRead(audit:audit,retryAllowed:retryAllowed) {
            try scan(of:app,mapping:mapping,limit:limit,window:window,visible:visible,audit:audit)
        }
    }

    private static func auditedSnapshot(_ node: AXNode, expectedRole: String, _ audit: AXSearch.TableAudit?) throws -> ElementSnapshot? {
        guard let audit else { return snapshot(node) }
        // Reclassify on the second read. Never reuse the first geometry or
        // metadata. A new password role fails the entire native table.
        let (role, subrole, _, frame) = try audit.read(node.element)
        guard let frame, AXSearch.reportedRole(role: role, subrole: subrole) == expectedRole else {
            throw AXSearch.TableFailure.incomplete
        }
        let data = try audit.metadata(node, confirming: true)
        let name = [data.title, data.label, data.placeholder, data.id].joined(separator: "\u{1F}")
        return ElementSnapshot(role: role, name: name,
                               frame: [frame.minX, frame.minY, frame.width, frame.height].map(Double.init),
                               enabled: data.enabled, pid: node.pid)
    }

    private static func scan(of app: NSRunningApplication?, mapping: Mapping?, limit: Int,
                             window: CGRect?, visible: [CGRect]?, audit: AXSearch.TableAudit?)
        throws -> (entries: [ElementEntry<AXNode>], truncated: Bool)
    {
        let (_, found) = try AXSearch.collect(of: app, mapping: mapping, limit: limit * 3, maxNodes: 4000,
                                             window: window, audit: audit)
        let entries: [ElementEntry<AXNode>] = try found.compactMap { node, info in
            try audit?.check()
            guard let mapping, let app,
                  var snap = try auditedSnapshot(node, expectedRole: info.role, audit) else {
                if audit != nil { throw AXSearch.TableFailure.incomplete }
                return nil
            }
            switch projection(info,snapshot:snap,mapping:mapping,pid:app.processIdentifier) {
            case .same: break
            case .shifted where audit != nil: throw PixelShift()
            default:
                if audit != nil { throw AXSearch.TableFailure.incomplete }
                return nil
            }
            if let visible {
                guard let center = snap.center,
                      visible.contains(where: { $0.contains(CGPoint(x:center.x, y:center.y)) }) else { return nil }
            }
            // The 80 ms inspection timeout belongs to this read only. Native
            // button animations can exceed it even when AXPress succeeds.
            // Restore the process default on this handle, never globally.
            if audit != nil, AXUIElementSetMessagingTimeout(node.element, 0) != .success {
                throw AXSearch.TableFailure.incomplete
            }
            // Bind the state shown to the model, using the value already read
            // for the table. A later state read might describe a different choice.
            snap.selection = ElementSnapshot.Selection(role: snap.role, value: info.value)
            return ElementEntry(info: info, actionable: actionable.contains(info.role), snapshot: snap, ref: node)
        }
        try audit?.check()
        let (numbered, cut) = ElementOrdering.numbered(entries, limit: limit)
        return (numbered, cut || found.count >= limit * 3)
    }
}

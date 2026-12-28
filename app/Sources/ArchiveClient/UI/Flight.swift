import ECUNative
import CoreGraphics
import Foundation

/// The Drop's flight from S to T: a quadratic Bezier that always arcs over
/// (up the screen) to the target of an action. Coordinates are
/// Quartz global points (Y down). Pure math, unit tested.
public struct Flight: Equatable, Sendable {
    // A confirmed, quickly repeated task action may arrive while the
    // pointer is still accelerating. Keep the same Bezier path, location
    // and tangent. Only change how the remaining segment is timed.
    private struct Finish: Equatable, Sendable {
        let began, original, phase, slope: Double
    }
    private var finish: Finish?
    private var taskAction = false

    // A late receipt can already be on the deceleration portion of
    // the original path. Leave it alone, including slow AX presses.
    func confirmed(at t: Double, interval: Double) -> Flight {
        guard taskAction, finish == nil, interval.isFinite, (0...0.090).contains(interval),
              t.isFinite, t >= startTime, t-startTime < 0.030, !finished(at:t), Theme.Buddy.speed != .slow else { return self }
        let u = progress(at:t)
        let phase = Self.easeInOutCubic(u)
        let p = point(phase)
        let distance = hypot(p.x-end.x,p.y-end.y)
        guard phase < 1, distance > 8 else { return self }
        // Keep at least 30 ms, allow for the normal arc length and
        // reserve more time for long moves. Never lengthen a flight.
        let period = max(0.030, interval * 0.75, 1.65 * distance / 3900)
        guard period < duration*(1-u) else { return self }
        let slope = 12*pow(min(u,1-u),2) * period/(duration*(1-phase))
        guard slope.isFinite, slope >= 0, slope <= 3 else { return self }
        var path = self
        path.finish = Finish(began:t, original:duration, phase:phase, slope:slope)
        path.duration = (t-startTime)+period
        return path
    }

    private func timing(_ t: Double) -> Double {
        guard let f = finish else { return progress(at:t) }
        if t <= f.began { return max(0,(t-startTime)/f.original) }
        if finished(at:t) { return 1 }
        let v = (t-f.began)/(startTime+duration-f.began)
        let step = v*v*(3-2*v) + f.slope*v*(1-v)*(1-v)
        let pos = min(1, max(f.phase, f.phase+(1-f.phase)*step))
        // The native pose call applies the usual easing before sampling
        // the curve. Undo that easing to use the continuous schedule above.
        return pos < 0.5 ? cbrt(pos/4) : 1-cbrt((1-pos)/4)
    }

    public var start: CGPoint
    public var control: CGPoint
    public var end: CGPoint
    public var duration: Double
    public var startTime: Double

    public static func plan(from s: CGPoint, to t: CGPoint, at time: Double) -> Flight {
        let d = max(0.001, hypot(t.x - s.x, t.y - s.y))
        return Flight(start: s, control: ecu_arc_control(s, t), end: t,
                      duration: Theme.Buddy.flightDuration(d), startTime: time)
    }

    /// Only task targets use the short curve. A guide or an ink trace keeps
    /// its readable pace. Execution never waits for the animation.
    public static func action(from start:CGPoint,to end:CGPoint,at time:Double) -> Flight {
        var path = plan(from:start,to:end,at:time)
        let d = hypot(start.x-end.x,start.y-end.y)
        path.taskAction = true
        path.duration = ecu_action_duration(d, Theme.Buddy.speed.factor)
        return path
    }

    public static func easeInOutCubic(_ u: Double) -> Double {
        ecu_ease(u)
    }

    /// Linear progress 0...1 at `time`.
    public func progress(at time: Double) -> Double { min(max((time - startTime) / duration, 0), 1) }
    public func finished(at time: Double) -> Bool { time >= startTime + duration }

    public func point(_ e: Double) -> CGPoint {
        ecu_bezier(start, control, end, e)
    }

    public func tangent(_ e: Double) -> CGPoint {
        ecu_tangent(start, control, end, e)
    }

    /// Position, tilt (degrees) and scale of the Drop at `time`.
    public func pose(at time: Double) -> (point: CGPoint, tilt: Double, scale: Double) {
        let value = ecu_flight_pose(start, control, end, timing(time), Theme.Buddy.maxTilt)
        return (value.point, value.tilt, value.scale)
    }

    /// Trail samples behind the Drop: (point, diameter, opacity), newest first.
    public func trail(at time: Double) -> [(CGPoint, CGFloat, Double)] {
        guard !finished(at: time) else { return [] }
        var out: [(CGPoint, CGFloat, Double)] = []
        let n = Theme.Buddy.trailSamples
        for i in 1...n {
            let t = time - Double(i) * Theme.Buddy.trailStep
            guard t > startTime else { break }
            let k = Double(i - 1) / Double(n - 1)
            out.append((point(Self.easeInOutCubic(timing(t))), CGFloat(7 - 6 * k), 0.45 * (1 - k)))
        }
        return out
    }
}

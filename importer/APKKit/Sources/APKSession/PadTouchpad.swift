/// A PlayStation pad's touchpad as Android 15 gives it while no view holds pointer capture, which Minato never grants
/// (ADR-0068 decision 5, the touchpad step): an input device of its own, SOURCE_MOUSE | SOURCE_TOUCHPAD with the pad's
/// vendor and product and its name with " Touchpad" (TouchpadInputMapper), whose finger moves a pointer as a laptop's
/// trackpad does (GestureConverter). A finger's way is a HOVER_MOVE of SOURCE_MOUSE with tool FINGER, by as far as it
/// went: the pad's whole width is the window's, its whole height the window's height; the pointer starts at the
/// window's centre and stays in the window. The pad's click is BUTTON_PRIMARY. The reports go through
/// apkrt_input_post_mouse, which makes Android's hover, down, press, release and up, and a move while the pad is
/// clicked a MOVE. Only the first finger moves the pointer: two-finger scrolls and swipes are not given.
///
/// Not tested on a real controller: where GameController says when a finger lifts is TouchpadFinger's guess.
public struct PadTouchpad: Sendable {
    /// InputDevice.SOURCE_MOUSE | SOURCE_TOUCHPAD, as TouchpadInputMapper::getSources gives them.
    static let sources: Int32 = 0x0010_200a
    /// AINPUT_SOURCE_MOUSE and AMOTION_EVENT_TOOL_TYPE_FINGER, as GestureConverter reports.
    static let source: Int32 = 0x2002
    static let tool: Int32 = 1

    public let device: GamepadDevice
    private var added = false
    private var pointer: (x: Float, y: Float)?
    private var finger = TouchpadFinger()
    private var held: Int32 = 0

    /// The touchpad of `pad`, the device the pad's Gamepad lists, as the device `id`; nil for a pad without one. Only
    /// the DualSense and the DualShock 4 have one (GameController's GCDualSenseGamepad and GCDualShockGamepad).
    public init?(id: Int32, pad: GamepadDevice, productCategory: String) {
        guard ["DualSense", "DualShock 4"].contains(productCategory) else { return nil }
        device = GamepadDevice(id: id, name: HardwareKeyboard.deviceName(pad.name + " Touchpad"), sources: Self.sources,
                               vendorID: pad.vendorID, productID: pad.productID)
    }

    /// The touchpad joins the guest's devices with its pad.
    public mutating func connect() -> [PadEvent] {
        guard !added else { return [] }
        added = true
        return [.deviceAdded(device)]
    }

    /// One report of the pad: its first finger's place (`x`, `y` from -1 to 1 with up positive), the touchpad
    /// element's touch state and the touchpad button's touched state (TouchpadFinger), whether the pad is clicked,
    /// the guest's window in pixels.
    public mutating func update(x: Float, y: Float, touchState: Bool?, touched: Bool, clicked: Bool,
                                window: PixelSize, time: Int64) -> [PadEvent] {
        var events: [PadEvent] = []
        if case .moved(let dx, let dy) = finger.sample(x: x, y: y, touchState: touchState, touched: touched,
                                                         time: time),
           window.width > 0, window.height > 0 {
            let from = pointer ?? Self.centre(window)
            let to = (x: min(max(from.x + dx / 2 * Float(window.width), 0), Float(window.width - 1)),
                      y: min(max(from.y - dy / 2 * Float(window.height), 0), Float(window.height - 1)))
            if to != from || pointer == nil {
                var axes = [AxesRecord.Axis(axis: 0, value: to.x), AxesRecord.Axis(axis: 1, value: to.y)]
                if to.x != from.x { axes.append(AxesRecord.Axis(axis: 27, value: to.x - from.x)) }
                if to.y != from.y { axes.append(AxesRecord.Axis(axis: 28, value: to.y - from.y)) }
                pointer = to
                events.append(report(7, axes: axes, time: time))
            }
        }
        events += click(clicked, window: window, time: time)
        return events
    }

    /// The menu opened or the app went to the background: the click is released and the finger forgotten, so that
    /// nothing stays held; the pointer stays where it is.
    public mutating func cancel(time: Int64) -> [PadEvent] {
        finger.cancel()
        guard held != 0 else { return [] }
        held = 0
        return [report(12, axes: position, time: time)]
    }

    /// The pad went: the click is released, the pointer leaves, and the device goes.
    public mutating func disconnect(time: Int64) -> [PadEvent] {
        guard added else { return [] }
        var events = cancel(time: time)
        if pointer != nil { events.append(report(10, axes: [], time: time)) }
        pointer = nil
        added = false
        return events + [.deviceRemoved(device)]
    }

    private mutating func click(_ clicked: Bool, window: PixelSize, time: Int64) -> [PadEvent] {
        let wanted: Int32 = clicked ? 1 : 0
        guard wanted != held else { return [] }
        var events: [PadEvent] = []
        if pointer == nil {
            let centre = Self.centre(window)
            pointer = centre
            events.append(report(7, axes: position, time: time))
        }
        held = wanted
        events.append(report(wanted == 1 ? 11 : 12, axes: position, time: time))
        return events
    }

    private var position: [AxesRecord.Axis] {
        pointer.map { [AxesRecord.Axis(axis: 0, value: $0.x), AxesRecord.Axis(axis: 1, value: $0.y)] } ?? []
    }

    private static func centre(_ window: PixelSize) -> (x: Float, y: Float) {
        (Float(window.width / 2), Float(window.height / 2))
    }

    private func report(_ action: Int32, axes: [AxesRecord.Axis], time: Int64) -> PadEvent {
        .axes(AxesRecord(action: action, eventTime: time, deviceID: device.id, source: Self.source, axes: axes,
                         buttonState: held, toolType: Self.tool))
    }
}

/// When the touchpad's first finger is down and where it goes, from what GameController gives for a DualSense or
/// DualShock 4. Apple's headers do not say when a finger lifts: the pads' `touchpadPrimary` is a plain direction pad
/// ("two-finger tracking"); a button's touched state is true only while its value exceeds 0 unless the button senses
/// touch, so `touchpadButton` may be touched only while clicked; a GCControllerTouchpad's axes keep the last place
/// and only its touch state says whether a finger is down, and the profile may have no such element. Not tested on
/// a real controller, so the rule takes what it gets, first that which says most:
/// - The touchpad element's touch state, when the pad's profile has one: the finger is down while it says so.
/// - Else a touched button: a finger is there, a place of (0, 0) included.
/// - Else a place that changed since the last report: a lifted finger changes nothing. A change to exactly (0, 0) is
///   the axes snapping back, not a move; the next place goes on from the last only when it is near it.
/// Without the touch state, a jump of more than a quarter of the pad's width in one report, or a change more than
/// 150 ms after the last one, is a new touch: it moves nothing and starts anew, so that a lift no report shows never
/// throws the pointer. With it, a lift shows, and a fast flick moves as far as it went.
public struct TouchpadFinger: Sendable {
    public enum Step: Sendable, Equatable {
        case none
        /// A finger came, or came back elsewhere: nothing moves.
        case down
        /// The finger went this far on the pad (in its -1 to 1 units, up positive).
        case moved(dx: Float, dy: Float)
        case up
    }

    /// Farther than this in one report is another touch (the pad's units: a quarter of its width).
    static let jump: Float = 0.5
    /// After a snap to (0, 0), the next place goes on from the last only when it is this near it.
    static let near: Float = 0.1
    /// A change this long (ns) after the last one starts a new touch.
    static let pause: Int64 = 150_000_000

    /// The finger's last place, while one is down.
    private var finger: (x: Float, y: Float)?
    private var changedAt: Int64 = 0
    /// The last report's place, finger or not.
    private var seen: (x: Float, y: Float)?
    private var snapped = false

    public init() {}

    /// One report at `time` (ns): the first finger's place, the touchpad element's touch state (true while down or
    /// moving, nil without the element) and the touchpad button's touched state.
    public mutating func sample(x: Float, y: Float, touchState: Bool?, touched: Bool, time: Int64) -> Step {
        let changed = seen.map { $0.x != x || $0.y != y } ?? true
        seen = (x, y)
        if let touchState {
            guard touchState else { return lift() }
            return finger == nil || changed ? place(x, y, time, paused: false, jumps: false) : .none
        }
        guard changed else { return .none }
        if !touched, x == 0, y == 0 {
            if finger != nil { snapped = true }
            return .none
        }
        return place(x, y, time, paused: time - changedAt > Self.pause, jumps: true)
    }

    /// The finger is forgotten (the menu, the background, a disconnection): its next change is a new touch.
    public mutating func cancel() {
        finger = nil
        snapped = false
    }

    private mutating func place(_ x: Float, _ y: Float, _ time: Int64, paused: Bool, jumps: Bool) -> Step {
        let limit = snapped ? Self.near : Self.jump
        snapped = false
        defer {
            finger = (x, y)
            changedAt = time
        }
        guard let last = finger, !paused else { return .down }
        let dx = x - last.x, dy = y - last.y
        if jumps, abs(dx) > limit || abs(dy) > limit { return .down }
        return dx == 0 && dy == 0 ? .none : .moved(dx: dx, dy: dy)
    }

    private mutating func lift() -> Step {
        guard finger != nil else { return .none }
        cancel()
        return .up
    }
}

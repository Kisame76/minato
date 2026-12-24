/// The guest window's focus for keys and a pad's motion, as Android 15's InputDispatcher routes them: keys and the
/// motion of a source without the pointer class (a pad's sticks, triggers and hat) go only to the focused window, and
/// the window that loses the focus gets an up with FLAG_CANCELED for every key it holds (onFocusChangedLocked's
/// CANCEL_NON_POINTER_EVENTS, InputState::synthesizeCancelationEvents: the down's codes, device, source, flags, meta
/// state and down time, a repeat count of 0, the time of the loss). InputState keeps no state of such a motion
/// (trackMotion), so nothing moves a stick back to its centre. An up whose down the window did not get still goes to
/// it (trackKey lets an inconsistent up through), and a key still held when the focus comes back gets nothing new
/// until it repeats or goes up. Touch, a mouse and the touchpad's pointer have the pointer class and do not pass here.
public struct KeyFocus: Sendable {
    /// AKEY_EVENT_FLAG_CANCELED.
    public static let flagCanceled: Int32 = 0x20
    /// AINPUT_SOURCE_CLASS_POINTER.
    static let pointerClass: Int32 = 0x2

    /// Whether the guest's window has the focus (its last onWindowFocusChanged).
    public private(set) var hasFocus = false
    /// The downs the guest got without their ups, oldest first.
    private var held: [KeyRecord] = []

    public init() {}

    /// The key as the guest gets it, or nil while its window has no focus.
    public mutating func pass(_ key: KeyRecord) -> KeyRecord? {
        guard hasFocus else { return nil }
        held.removeAll { $0.deviceID == key.deviceID && $0.source == key.source && $0.keyCode == key.keyCode }
        if key.action == 0 { held.append(key) }
        return key
    }

    /// Whether a pad's motion (or a mouse's, which always goes) reaches the guest now.
    public func passes(_ axes: AxesRecord) -> Bool {
        hasFocus || axes.source & Self.pointerClass != 0
    }

    /// The guest's window gained or lost the focus at `time` (ns): on a loss, the cancelled ups of the keys it holds.
    public mutating func focus(_ focused: Bool, time: Int64) -> [KeyRecord] {
        let lost = hasFocus && !focused
        hasFocus = focused
        guard lost else { return [] }
        let ups = held.map { down in
            var up = down
            up.action = 1
            up.flags |= Self.flagCanceled
            up.repeatCount = 0
            up.eventTime = time
            return up
        }
        held = []
        return ups
    }
}

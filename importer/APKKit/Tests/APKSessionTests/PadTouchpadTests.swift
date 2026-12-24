import Testing

@testable import APKSession

/// ADR-0068 decision 5, the touchpad step: a PlayStation pad's touchpad as Android 15 lists it without pointer
/// capture, a device of SOURCE_MOUSE | SOURCE_TOUCHPAD whose finger moves a pointer and whose click is the primary
/// button, as the reports apkrt_input_post_mouse takes. Where GameController shows a lift is not known (no real pad
/// was at hand): TouchpadFinger is checked for every way it may go.
@Suite struct PadTouchpadTests {
    private let window = PixelSize(width: 1000, height: 600)
    private let pad = Gamepad(id: 1010, productCategory: "DualSense", vendorName: "DualSense Wireless Controller")

    private func reports(_ events: [PadEvent]) -> [String] {
        events.map { event in
            switch event {
            case .deviceAdded(let device):
                "add \(device.id) \(String(device.sources, radix: 16)) \(String(device.vendorID, radix: 16)):"
                    + "\(String(device.productID, radix: 16)) \(device.name)"
            case .deviceRemoved(let device): "remove \(device.id)"
            case .key(let key): "key \(key.keyCode)"
            case .axes(let record):
                "\(record.action) b\(record.buttonState) t\(record.toolType) s\(String(record.source, radix: 16)) "
                    + record.axes.map { "\($0.axis)=\($0.value)" }.joined(separator: " ")
            }
        }
    }

    /// Only a DualSense or a DualShock 4 lists a touchpad; an Xbox, Switch Pro or MFi pad stays one device.
    @Test func onlyAPlayStationPadHasATouchpadDevice() throws {
        var touchpad = try #require(PadTouchpad(id: 1011, pad: pad.device, productCategory: "DualSense"))
        #expect(reports(touchpad.connect())
            == ["add 1011 10200a 54c:ce6 DualSense Wireless Controller Touchpad"])
        #expect(touchpad.connect().isEmpty)
        let fours = Gamepad(id: 1012, productCategory: "DualShock 4", vendorName: "DUALSHOCK 4 Wireless Controller")
        #expect(PadTouchpad(id: 1013, pad: fours.device, productCategory: "DualShock 4")?.device.productID == 0x9cc)
        for category in ["Xbox One", "Switch Pro Controller", "MFi", ""] {
            let other = Gamepad(id: 1014, productCategory: category, vendorName: "Controller")
            #expect(PadTouchpad(id: 1015, pad: other.device, productCategory: category) == nil)
        }
    }

    private static let ms: Int64 = 1_000_000

    /// The touchpad element's touch state, when the profile has one, says when the finger is down and lifts; a
    /// finger at the exact centre is a finger, and a flick farther than a quarter of the pad in one report moves.
    @Test func theTouchStateSaysWhenTheFingerIsDown() {
        var finger = TouchpadFinger()
        func sample(_ x: Float, _ y: Float, _ state: Bool, at ms: Int64) -> TouchpadFinger.Step {
            finger.sample(x: x, y: y, touchState: state, touched: false, time: ms * Self.ms)
        }
        #expect(sample(0.25, 0.25, true, at: 0) == .down)
        #expect(sample(0.375, 0.25, true, at: 10) == .moved(dx: 0.125, dy: 0))
        #expect(sample(0, 0, true, at: 20) == .moved(dx: -0.375, dy: -0.25))
        #expect(sample(0, 0, false, at: 30) == .up)
        #expect(sample(0, 0, true, at: 40) == .down)
        #expect(sample(0.75, 0, true, at: 50) == .moved(dx: 0.75, dy: 0))
    }

    /// A touched state that follows the finger: the finger moves while touched; a lift changes nothing, and a touch
    /// after a pause starts anew.
    @Test func aTouchedStateThatFollowsTheFinger() {
        var finger = TouchpadFinger()
        func sample(_ x: Float, _ y: Float, _ touched: Bool, at ms: Int64) -> TouchpadFinger.Step {
            finger.sample(x: x, y: y, touchState: nil, touched: touched, time: ms * Self.ms)
        }
        #expect(sample(0.25, 0.25, true, at: 0) == .down)
        #expect(sample(0.375, 0.25, true, at: 10) == .moved(dx: 0.125, dy: 0))
        #expect(sample(0.375, 0.25, false, at: 20) == .none)
        #expect(sample(0.5, 0.25, true, at: 400) == .down)
        #expect(sample(0, 0, true, at: 410) == .moved(dx: -0.5, dy: -0.25))
    }

    /// A touched state that is never true (touched only while clicked, and not clicked here): the place's changes
    /// say where the finger goes. A snap to (0, 0) moves nothing, the next place goes on when it is near the last
    /// (a centre crossing) and starts anew when it is not; so does a change after a pause, and a jump.
    @Test func aTouchedStateThatIsNeverTrue() {
        var finger = TouchpadFinger()
        func sample(_ x: Float, _ y: Float, at ms: Int64) -> TouchpadFinger.Step {
            finger.sample(x: x, y: y, touchState: nil, touched: false, time: ms * Self.ms)
        }
        #expect(sample(0.25, 0.125, at: 0) == .down)
        #expect(sample(0.0625, 0, at: 10) == .moved(dx: -0.1875, dy: -0.125))
        #expect(sample(0, 0, at: 20) == .none)
        #expect(sample(-0.03125, 0, at: 30) == .moved(dx: -0.09375, dy: 0))
        #expect(sample(0, 0, at: 40) == .none)
        #expect(sample(0.75, 0.75, at: 50) == .down)
        #expect(sample(0.75, 0.75, at: 60) == .none)
        #expect(sample(0.875, 0.75, at: 300) == .down)
        #expect(sample(1, 0.75, at: 310) == .moved(dx: 0.125, dy: 0))
        #expect(sample(-0.5, 0.75, at: 320) == .down)
    }

    /// A touched state that is always true never shows a lift: a finger put down elsewhere is a new touch by its
    /// jump or by the pause before it, never a throw of the pointer.
    @Test func aTouchedStateThatIsAlwaysTrue() {
        var finger = TouchpadFinger()
        func sample(_ x: Float, _ y: Float, at ms: Int64) -> TouchpadFinger.Step {
            finger.sample(x: x, y: y, touchState: nil, touched: true, time: ms * Self.ms)
        }
        #expect(sample(0.25, 0.25, at: 0) == .down)
        #expect(sample(0.375, 0.25, at: 10) == .moved(dx: 0.125, dy: 0))
        #expect(sample(-0.5, -0.5, at: 20) == .down)
        #expect(sample(-0.375, -0.5, at: 500) == .down)
        #expect(sample(-0.25, -0.5, at: 510) == .moved(dx: 0.125, dy: 0))
        // The menu or the background forget the finger: its next change starts anew.
        finger.cancel()
        #expect(sample(-0.25, -0.5, at: 520) == .none)
        #expect(sample(-0.125, -0.5, at: 530) == .down)
    }

    /// The finger's way moves the pointer from the window's centre, the pad's width as the window's, up as up; the
    /// click is the primary button where the pointer is.
    @Test func theFingerMovesThePointerAndTheClickIsThePrimaryButton() throws {
        var touchpad = try #require(PadTouchpad(id: 1011, pad: pad.device, productCategory: "DualSense"))
        _ = touchpad.connect()
        func update(_ x: Float, _ y: Float, clicked: Bool = false) -> [String] {
            reports(touchpad.update(x: x, y: y, touchState: nil, touched: false, clicked: clicked, window: window,
                                    time: 1))
        }
        #expect(update(0.25, 0.25).isEmpty)
        #expect(update(0.375, 0.5) == ["7 b0 t1 s2002 0=562.5 1=225.0 27=62.5 28=-75.0"])
        #expect(update(0.375, 0.5, clicked: true) == ["11 b1 t1 s2002 0=562.5 1=225.0"])
        #expect(update(0.375, -1) == ["12 b0 t1 s2002 0=562.5 1=225.0"])
    }

    /// Nothing stays held: the menu or the background release the click, and the pad's going releases it, ends the
    /// pointer, then the device. A click before any move shows the pointer at the centre first.
    @Test func theMenuTheBackgroundAndAGoingReleaseTheClick() throws {
        var touchpad = try #require(PadTouchpad(id: 1011, pad: pad.device, productCategory: "DualSense"))
        _ = touchpad.connect()
        #expect(reports(touchpad.update(x: 0, y: 0, touchState: nil, touched: true, clicked: true, window: window,
                                        time: 1))
            == ["7 b0 t1 s2002 0=500.0 1=300.0", "11 b1 t1 s2002 0=500.0 1=300.0"])
        #expect(reports(touchpad.cancel(time: 2)) == ["12 b0 t1 s2002 0=500.0 1=300.0"])
        #expect(touchpad.cancel(time: 3).isEmpty)
        _ = touchpad.update(x: 0, y: 0, touchState: nil, touched: true, clicked: true, window: window, time: 4)
        #expect(reports(touchpad.disconnect(time: 5))
            == ["12 b0 t1 s2002 0=500.0 1=300.0", "10 b0 t1 s2002 ", "remove 1011"])
        #expect(touchpad.disconnect(time: 6).isEmpty)
    }
}

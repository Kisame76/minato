import APKSession
import Foundation
import GameController

/// The game controllers for the guest (ADR-0068 decision 5): each GCController with an extended gamepad becomes a
/// `Gamepad`, from its connection, or from the session's start for one already connected, to its disconnection; its
/// reports come on the main queue (GCController's handler queue by default) and go out as records. A PlayStation
/// pad's touchpad is a device of its own that moves a pointer (PadTouchpad). A pad with haptics rumbles as Android
/// 15's FF_RUMBLE pad does (PadRumbleHost), through its own CoreHaptics engines.
@MainActor
final class ControllerHost {
    /// The first pad's device ID: above the hardware keyboard's (1000) and the mouse's.
    static let firstID: Int32 = 1010

    private let post: ([PadEvent]) -> Void
    /// The guest's window in pixels, where a touchpad's pointer moves.
    private let window: () -> PixelSize
    private var pads: [ObjectIdentifier: Gamepad] = [:]
    private var touchpads: [ObjectIdentifier: PadTouchpad] = [:]
    private var nextID = firstID
    private var observers: [any NSObjectProtocol] = []
    private var controllers: [Int32: GCController] = [:]
    private lazy var rumble = PadRumbleHost { [weak self] id in
        #if DEBUG
        if Self.fakeHaptics { return LoggingHaptics(id: id) }
        #endif
        return self?.controllers[id].flatMap { ControllerHaptics($0) }
    }

    #if DEBUG
    /// SessionCheck's pad-rumble: a pad that connects gets a fake that logs its motors' commands, as the Simulator's
    /// virtual pad has no haptics.
    static var fakeHaptics = false

    /// The guest's device ID of a connected pad.
    func deviceID(of controller: GCController) -> Int32? {
        pads[ObjectIdentifier(controller)]?.device.id
    }
    #endif
    private var rumbleTimer: Task<Void, Never>?

    init(post: @escaping ([PadEvent]) -> Void, window: @escaping () -> PixelSize) {
        self.post = post
        self.window = window
    }

    func start() {
        guard observers.isEmpty else { return }
        let center = NotificationCenter.default
        observers = [
            center.addObserver(forName: .GCControllerDidConnect, object: nil, queue: .main) { [weak self] note in
                // Posted on the main queue, where GameController calls its handlers too.
                nonisolated(unsafe) let controller = note.object as? GCController
                MainActor.assumeIsolated { if let controller { self?.connect(controller) } }
            },
            center.addObserver(forName: .GCControllerDidDisconnect, object: nil, queue: .main) { [weak self] note in
                // Posted on the main queue, where GameController calls its handlers too.
                nonisolated(unsafe) let controller = note.object as? GCController
                MainActor.assumeIsolated { if let controller { self?.disconnect(controller) } }
            },
        ]
        for controller in GCController.controllers() { connect(controller) }
    }

    /// The session ends: the handlers go and every pad leaves the guest.
    func stop() {
        for observer in observers { NotificationCenter.default.removeObserver(observer) }
        observers = []
        for controller in GCController.controllers() { disconnect(controller) }
        pads = [:]
        touchpads = [:]
        rumble.end()
        controllers = [:]
        schedule(nil)
    }

    /// The vibrators of a pad's InputDevice: Android's two FF_RUMBLE ones (0 strong, 1 weak) for a pad with haptics,
    /// none for one without.
    func vibratorIDs(of deviceID: Int32) -> [Int32] {
        rumble.vibratorIDs(deviceID)
    }

    func isVibrating(_ deviceID: Int32) -> Bool {
        rumble.isVibrating(deviceID)
    }

    func vibrate(_ deviceID: Int32, _ vibration: PadVibration) {
        schedule(rumble.vibrate(deviceID, vibration, now: Self.now))
    }

    func cancelVibration(_ deviceID: Int32, token: Int32) {
        schedule(rumble.cancel(deviceID, token: token))
    }

    /// The app went to the background: every pad stops rumbling, and no touchpad's click stays held.
    func enteredBackground() {
        rumble.stopAll()
        schedule(nil)
        cancelTouches()
    }

    /// The menu opened or the app went to the background: each touchpad's click is released and its finger
    /// forgotten.
    func cancelTouches() {
        var events: [PadEvent] = []
        for key in touchpads.keys {
            events += touchpads[key]?.cancel(time: Self.now) ?? []
        }
        if !events.isEmpty { post(events) }
    }

    /// The timer for the next step of the pads' vibrations, at `deadline` on the uptime clock (ns), or none.
    private func schedule(_ deadline: Int64?) {
        rumbleTimer?.cancel()
        rumbleTimer = nil
        guard let deadline else { return }
        rumbleTimer = Task { @MainActor [weak self] in
            let wait = max(deadline - Self.now, 0)
            try? await Task.sleep(nanoseconds: UInt64(wait))
            guard !Task.isCancelled, let self else { return }
            self.schedule(self.rumble.advance(now: max(Self.now, deadline)))
        }
    }

    private func connect(_ controller: GCController) {
        let key = ObjectIdentifier(controller)
        guard pads[key] == nil, let gamepad = controller.extendedGamepad else { return }
        #if DEBUG
        if SessionCheck.ignoresController { return SessionCheck.event("pad ignored \(controller.productCategory)") }
        #endif
        let pad = Gamepad(id: nextID, productCategory: controller.productCategory, vendorName: controller.vendorName)
        nextID += 1
        pads[key] = pad
        controllers[pad.device.id] = controller
        var hasHaptics = controller.haptics != nil
        #if DEBUG
        hasHaptics = hasHaptics || Self.fakeHaptics
        #endif
        rumble.add(pad.device.id, hasHaptics: hasHaptics)
        #if DEBUG
        SessionCheck.event("pad connected \(pad.device.id) \(controller.productCategory)")
        #endif
        var added: [PadEvent] = [.deviceAdded(pad.device)]
        if Self.touchpad(of: gamepad) != nil,
           var touchpad = PadTouchpad(id: nextID, pad: pad.device, productCategory: controller.productCategory) {
            nextID += 1
            added += touchpad.connect()
            touchpads[key] = touchpad
        }
        post(added)
        gamepad.valueChangedHandler = { [weak self, weak controller] gamepad, _ in
            MainActor.assumeIsolated {
                guard let self, let controller else { return }
                self.changed(controller, Self.state(of: gamepad))
            }
        }
        if touchpads[key] != nil { observeTouchpad(of: controller) }
        changed(controller, Self.state(of: gamepad))
    }

    /// The headers do not say whether the pad's handler fires for its touchpad's elements: theirs report too, through
    /// the same path, where a report that changes nothing posts nothing.
    private func observeTouchpad(of controller: GCController) {
        guard let (_, finger) = controller.extendedGamepad.flatMap(Self.touchpad(of:)) else { return }
        finger.valueChangedHandler = { [weak self, weak controller] _, _, _ in
            MainActor.assumeIsolated {
                guard let self, let controller, let gamepad = controller.extendedGamepad else { return }
                self.changed(controller, Self.state(of: gamepad))
            }
        }
        guard let element = Self.touchElement(of: controller) else { return }
        let handler: GCControllerTouchpadHandler = { [weak self, weak controller] _, _, _, _, _ in
            MainActor.assumeIsolated {
                guard let self, let controller, let gamepad = controller.extendedGamepad else { return }
                self.changed(controller, Self.state(of: gamepad))
            }
        }
        element.touchDown = handler
        element.touchMoved = handler
        element.touchUp = handler
    }

    private func disconnect(_ controller: GCController) {
        guard var pad = pads.removeValue(forKey: ObjectIdentifier(controller)) else { return }
        controller.extendedGamepad?.valueChangedHandler = nil
        controller.extendedGamepad.flatMap(Self.touchpad(of:))?.1.valueChangedHandler = nil
        if let element = Self.touchElement(of: controller) {
            element.touchDown = nil
            element.touchMoved = nil
            element.touchUp = nil
        }
        rumble.remove(pad.device.id)
        controllers[pad.device.id] = nil
        #if DEBUG
        SessionCheck.event("pad disconnected \(pad.device.id)")
        #endif
        var touchpad = touchpads.removeValue(forKey: ObjectIdentifier(controller))
        post(pad.disconnect(time: Self.now) + (touchpad?.disconnect(time: Self.now) ?? []))
    }

    private func changed(_ controller: GCController, _ state: GamepadState) {
        let key = ObjectIdentifier(controller)
        guard var pad = pads[key] else { return }
        var events = pad.update(state, time: Self.now)
        pads[key] = pad
        if var touchpad = touchpads[key], let gamepad = controller.extendedGamepad,
           let (button, finger) = Self.touchpad(of: gamepad) {
            let touchState = Self.touchElement(of: controller).map { $0.touchState != .up }
            events += touchpad.update(x: finger.xAxis.value, y: finger.yAxis.value, touchState: touchState,
                                      touched: button.isTouched, clicked: button.isPressed, window: window(),
                                      time: Self.now)
            touchpads[key] = touchpad
        }
        if !events.isEmpty { post(events) }
    }

    /// A PlayStation pad's touchpad: its click and its first finger.
    private static func touchpad(of gamepad: GCExtendedGamepad)
        -> (GCControllerButtonInput, GCControllerDirectionPad)? {
        if let pad = gamepad as? GCDualSenseGamepad { return (pad.touchpadButton, pad.touchpadPrimary) }
        if let pad = gamepad as? GCDualShockGamepad { return (pad.touchpadButton, pad.touchpadPrimary) }
        return nil
    }

    /// GameController's touchpad element of the pad's profile, whose touch state says whether a finger is down; nil
    /// when the profile has none (whether a DualSense's has one is not known: not tested on a real controller).
    private static func touchElement(of controller: GCController) -> GCControllerTouchpad? {
        let touchpads = controller.physicalInputProfile.touchpads
        return touchpads.keys.sorted().first.flatMap { touchpads[$0] }
    }

    /// The uptime clock, the guest's CLOCK_MONOTONIC, in ns.
    private static var now: Int64 {
        HardwareKeyboard.nanoseconds(ProcessInfo.processInfo.systemUptime)
    }

    private static func state(of gamepad: GCExtendedGamepad) -> GamepadState {
        var state = GamepadState()
        let buttons: [(GamepadButton, GCControllerButtonInput?)] = [
            (.a, gamepad.buttonA), (.b, gamepad.buttonB), (.x, gamepad.buttonX), (.y, gamepad.buttonY),
            (.leftShoulder, gamepad.leftShoulder), (.rightShoulder, gamepad.rightShoulder),
            (.leftThumb, gamepad.leftThumbstickButton), (.rightThumb, gamepad.rightThumbstickButton),
            (.menu, gamepad.buttonMenu), (.options, gamepad.buttonOptions), (.home, gamepad.buttonHome),
        ]
        state.pressed = Set(buttons.compactMap { $0.1?.isPressed == true ? $0.0 : nil })
        state.leftX = gamepad.leftThumbstick.xAxis.value
        state.leftY = gamepad.leftThumbstick.yAxis.value
        state.rightX = gamepad.rightThumbstick.xAxis.value
        state.rightY = gamepad.rightThumbstick.yAxis.value
        state.leftTrigger = gamepad.leftTrigger.value
        state.rightTrigger = gamepad.rightTrigger.value
        state.dpadX = gamepad.dpad.xAxis.value
        state.dpadY = gamepad.dpad.yAxis.value
        return state
    }
}

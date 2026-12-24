import Testing

@testable import APKSession

/// Keys and a pad's motion go only to the focused window, and the window that loses the focus gets a cancelled up for
/// each key it holds, as Android 15's InputDispatcher gives them (onFocusChangedLocked, InputState).
@Suite struct KeyFocusTests {
    private static let pad: Int32 = 1010
    private static let padKeys: Int32 = 0x501

    private func key(_ code: Int32, _ action: Int32, at time: Int64, down: Int64? = nil, repeats: Int32 = 0,
                     device: Int32 = pad, source: Int32 = padKeys, meta: Int32 = 0) -> KeyRecord {
        KeyRecord(action: action, keyCode: code, metaState: meta, repeatCount: repeats, downTime: down ?? time,
                  eventTime: time, deviceID: device, source: source)
    }

    private func axes(source: Int32) -> AxesRecord {
        AxesRecord(action: 2, eventTime: 1, deviceID: Self.pad, source: source,
                   axes: [AxesRecord.Axis(axis: 0, value: 0.5)])
    }

    @Test func theKeysHeldEndCancelledWhenTheFocusGoes() {
        var focus = KeyFocus()
        #expect(focus.focus(true, time: 1).isEmpty)
        _ = focus.pass(key(96, 0, at: 2))
        _ = focus.pass(key(29, 0, at: 3, device: 1000, source: 0x101, meta: 1))
        _ = focus.pass(key(29, 0, at: 4, down: 3, repeats: 1, device: 1000, source: 0x101, meta: 1))
        _ = focus.pass(key(97, 0, at: 5))
        _ = focus.pass(key(97, 1, at: 6, down: 5))

        let ups = focus.focus(false, time: 9)
        // Oldest first; a repeat takes its key's place at the end, as InputState::trackKey re-adds a down's memento.
        #expect(ups == [
            key(96, 1, at: 9, down: 2).with(flags: 0x20),
            key(29, 1, at: 9, down: 3, device: 1000, source: 0x101, meta: 1).with(flags: 0x20),
        ])
        #expect(focus.focus(false, time: 10).isEmpty)
    }

    @Test func withoutTheFocusKeysAndAPadsMotionStayAwayAndPointersGo() {
        var focus = KeyFocus()
        #expect(focus.pass(key(96, 0, at: 1)) == nil)
        #expect(!focus.passes(axes(source: 0x0100_0010)))
        #expect(focus.passes(axes(source: 0x2002)))

        _ = focus.focus(true, time: 2)
        #expect(focus.pass(key(96, 0, at: 3)) == key(96, 0, at: 3))
        #expect(focus.passes(axes(source: 0x0100_0010)))
        _ = focus.focus(false, time: 4)
        #expect(focus.pass(key(96, 1, at: 5, down: 3)) == nil)
        #expect(!focus.passes(axes(source: 0x0100_0010)))
    }

    @Test func aKeyHeldOverTheReturnIsSilentAndItsUpGoes() {
        var focus = KeyFocus()
        _ = focus.focus(true, time: 1)
        _ = focus.pass(key(96, 0, at: 2))
        #expect(focus.focus(false, time: 3).count == 1)
        #expect(focus.focus(true, time: 4).isEmpty)

        // InputState::trackKey lets an up through whose down the window did not get; nothing stays held after it.
        #expect(focus.pass(key(96, 1, at: 5, down: 2)) == key(96, 1, at: 5, down: 2))
        #expect(focus.focus(false, time: 6).isEmpty)
    }
}

extension KeyRecord {
    fileprivate func with(flags: Int32) -> KeyRecord {
        var record = self
        record.flags = flags
        return record
    }
}

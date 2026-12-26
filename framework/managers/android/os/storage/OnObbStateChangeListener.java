// The written part of OnObbStateChangeListener, which tools/managergen joins with the API's constants: AOSP's ctor and
// onObbStateChange do nothing, so an app's listener that calls super() or keeps the default logs nothing unwritten.
class OnObbStateChangeListener {
    public OnObbStateChangeListener() {
    }

    /** As AOSP's: an app's listener overrides it to hear the path and the state of a mount or an unmount. */
    public void onObbStateChange(String path, int state) {
    }
}

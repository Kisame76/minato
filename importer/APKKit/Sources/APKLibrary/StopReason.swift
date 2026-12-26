/// Why an app's last session stopped, where Minato knows more than its signal says: the runtime names it on the last
/// line of the session's status file (its stop-reason contract; LastSessionStore). The library's notice says it, Get
/// Info's footer keeps it until the app's next start (StopReasonStore), and Report a Problem names it. The runtime
/// names a reason only where it most likely holds, and one stop proves nothing about the app as a whole: the texts
/// leave the verdict open, and the app's state stays as it is.
public enum StopReason: String, Codable, Sendable {
    /// The app asked for a second process of its own (a fork), which iOS does not allow, and ended by a signal soon
    /// after the runtime refused it.
    case secondProcess = "second-process"
    /// The app asked for a large piece of address space with nothing behind it yet (1 GiB or more, as the engines of
    /// Flutter and React Native do at start), iOS had no free piece that big, and the app ended by a signal soon
    /// after. An install without the increased memory limit has less address space in all.
    case addressSpace = "address-space"
}

import APKKit
import APKLibrary
import APKRuntime
import APKSession
import Foundation
import GameController
import Observation
import SwiftUI
import Synchronization
import os

private let log = Logger(subsystem: "io.github.kisame76.minato", category: "session")

/// One app's session in game mode (ADR-0032): the guest's start on ADR-0028's activity-host, its lifecycle
/// on the session, the menu, and the way back to the library.
@MainActor
@Observable
final class GameSession {
    let entry: LibraryEntry
    private(set) var menuIsOpen = false
    /// The menu opened for a back at the task's root (ADR-0041 decision 10): its Quit leaves the app stopped.
    private(set) var menuIsAtRoot = false
    /// The background opened the menu, which waits over the app at the return.
    @ObservationIgnored private var menuWaitsOnReturn = false
    /// The open menu is the one the return from the background shows (showMenuForTheReturn), until it closes.
    @ObservationIgnored private var menuIsForTheReturn = false
    /// The user chose Quit in the menu: the end that follows is theirs, not the app's.
    @ObservationIgnored private var quitAsked = false
    private(set) var showsHint: Bool
    /// The FPS label is on (ADR-0032, decision 9); off by default, since it makes Core Animation composite
    /// the layer. One setting for every app, kept across sessions.
    private(set) var showsFPS: Bool
    /// The label's number: the frames presented in the last second, nil until there are two samples.
    private(set) var fps: Int?
    /// The restart back to the library failed: the user opens Minato again.
    var restartFailed = false

    /// The window's size in pixels at its last layout.
    @ObservationIgnored private(set) var windowPixels = CGSize.zero
    /// The view's layer, whose opacity follows the window's (ADR-0030 V5).
    @ObservationIgnored private weak var layer: CAMetalLayer?
    /// The session's view, which shows the guest's window in size compat in its letterbox (ADR-0041, decision 12 b).
    @ObservationIgnored private weak var layersView: SessionLayersView?
    /// Android's starting window over the session until the starting activity's first frame (ADR-0076).
    @ObservationIgnored private var startingWindow: StartingWindowView?
    @ObservationIgnored private var startingWatch = StartingWindowWatch()
    /// When the starting window came, in nanoseconds of the uptime clock.
    @ObservationIgnored private var startingShownAt: UInt64 = 0
    /// The night mode the session runs in, whose colours the guest's request sends.
    @ObservationIgnored private var startingMode = StartingWindow.Mode.day
    /// What the guest asks to open (ADR-0062), over game mode.
    @ObservationIgnored private lazy var opens = OpenPresenter(
        dataFolder: (try? LibraryPaths.standard())?.dataDirectory(for: entry.id).appending(path: "data")
    ) { [weak self] id, outcome in self?.openAnswered(id, outcome) }
    /// What the guest asks the user to pick (ADR-0057), over game mode.
    @ObservationIgnored private lazy var picks: PickPresenter = {
        let data = (try? LibraryPaths.standard())?.dataDirectory(for: entry.id)
        return PickPresenter(dataFolder: data?.appending(path: "data"), download: data?.appending(path: "download"),
                             documents: data?.appending(path: "documents"), appName: entry.displayName) {
            [weak self] id, picked in self?.pickAnswered(id, picked)
        }
    }()
    /// An app installer's question and handed-over APKs, over game mode.
    @ObservationIgnored private lazy var installs = InstallPresenter(
        package: entry.id, appName: entry.displayName,
        dataFolder: (try? LibraryPaths.standard())?.dataDirectory(for: entry.id).appending(path: "data"),
        paths: try? LibraryPaths.standard(),
        sourcesAnswered: { [weak self] id, granted in self?.installSourcesAnswered(id, granted) },
        installAnswered: { [weak self] id, outcome, reason in self?.installAnswered(id, outcome, reason) },
        uninstallAnswered: { [weak self] id, outcome in self?.uninstallAnswered(id, outcome) },
        removedItself: { [weak self] in self?.removedItself() })
    /// The guest's permission requests (ADR-0063 decision 2), over game mode; iOS's answer for notifications is read
    /// ahead, as it comes only through a callback (ADR-0074).
    @ObservationIgnored private lazy var permissions = PermissionPresenter(
        file: (try? LibraryPaths.standard())?.permissionsFile(for: entry.id), appName: entry.displayName)
    /// The orientation iOS was asked to hold the window in.
    @ObservationIgnored private var heldOrientation: SessionOrientation?

    @ObservationIgnored private var bridge: SessionBridge
    @ObservationIgnored private let host: SessionHost
    /// The runtime's session; nil only for session-check's rounds without a guest.
    @ObservationIgnored private let runtime: RuntimeSessionHost?
    /// `apkrt_session_wait` or its stand-in, run off the main thread.
    @ObservationIgnored private let waitForAnswer: @Sendable (UInt32, Double) -> Int32
    @ObservationIgnored private var started = false
    /// `apkrt_window_presents` or its stand-in.
    @ObservationIgnored private let presents: @Sendable (UInt64) -> UInt64
    @ObservationIgnored private var frameRate = FrameRateMeter()
    @ObservationIgnored private var frameRateTask: Task<Void, Never>?
    /// Why activity-host could not start the app, as it reported it.
    @ObservationIgnored private(set) var startFailure: String?

    @ObservationIgnored private var backgroundObserver: (any NSObjectProtocol)?
    /// The view is there and the session has taken over the process (open()).
    @ObservationIgnored private var isOpen = false

    /// The guest's touches (ADR-0036, decision 3), and where they go.
    @ObservationIgnored private var touches = TouchTranslator(scale: 1)
    /// Whether a touch was a tap outside the focused field, which hides the keyboard (ADR-0068 a).
    @ObservationIgnored private var outsideTap = OutsideTap()
    @ObservationIgnored private let motionSink = InputChannelSink()
    /// The hardware keyboard's keys (ADR-0068 step 7c2), and where they go.
    @ObservationIgnored private var keyboard = HardwareKeyboard()
    @ObservationIgnored private let keySink = KeyChannelSink()
    /// The keyboard's and the pads' keys and the pads' motion reach the guest only while its window has the focus, as
    /// Android routes them; the focus's loss ends the keys held with a cancelled up (KeyFocus).
    @ObservationIgnored private var keyFocus = KeyFocus()
    @ObservationIgnored private var padFocus = KeyFocus()
    /// The mouse or trackpad (ADR-0068 decision 5, the mouse step), whose reports go with the pads'.
    @ObservationIgnored private var mouse = Mouse(scale: 1)
    @ObservationIgnored private var mouseObserver: (any NSObjectProtocol)?
    /// The game controllers (ADR-0068 decision 5), and where their records go.
    @ObservationIgnored private(set) lazy var controllers = ControllerHost(
        post: { [weak self] in self?.post($0) },
        window: { [weak self] in self?.bridge.windowSize ?? PixelSize(width: 0, height: 0) })
    @ObservationIgnored private let padSink = PadChannelSink()
    /// The guest's input method on UIKit's keyboard (ADR-0068 step 2c): its editor, the view that has the keyboard, and
    /// where the typed text goes.
    @ObservationIgnored private var softKeyboard: SoftKeyboard
    @ObservationIgnored private weak var textView: SoftKeyboardView?
    /// The keyboard's cover of the session's view, the bar in it, in the guest's pixels (ADR-0068 step 2d).
    @ObservationIgnored private var keyboardCover: Int32 = 0
    @ObservationIgnored private let textSink = TextChannelSink()
    /// Ticks while the gate is open (ADR-0036, decision 2), at the rate the guest's window prefers; there
    /// once the session opens, since it runs a thread of its own.
    @ObservationIgnored private var frameClock: DisplayLinkClock?
    @ObservationIgnored private let frameClockSlot = FrameClockSlot()
    /// The guest's audio output (ADR-0036, decision 4).
    @ObservationIgnored let audio = AudioHost(sink: RuntimeAudioSink())
    /// The iPhone's battery for the guest (the battery).
    @ObservationIgnored private let battery = BatteryHost()
    #if BENCHMARK
    /// A benchmark run's hooks (ADR-0037, decision 3): no menu, FPS label or hint, and the end goes to the run.
    @ObservationIgnored private var benchmark: BenchmarkHooks?
    #endif

    /// The content intent of the notification whose tap started this process (LaunchRequest.startIntent), which the
    /// guest starts with in place of its launcher (MINATO_START_INTENT; ADR-0074 decision 4).
    nonisolated(unsafe) static var startIntent: String?

    /// The session of this process, for the runtime's request handler.
    private(set) weak static var current: GameSession?

    nonisolated static let hintShownKey = "sessionMenuHintShown"
    nonisolated static let showsFPSKey = "sessionShowsFPS"
    /// Settings' Frame Rate Limit: 120, 60 or 30, absent or 0 for the screen's highest.
    nonisolated static let frameRateLimitKey = "frameRateLimit"
    /// The global limit this session started with, 0 for none (read once, at the start).
    private var frameRateLimit = 0
    /// The vsync's period in the background, from the start's display rate.
    private var backgroundVsyncPeriod = FramePacing.backgroundVsyncPeriod(displayRate: 0)
    /// Minato's own session-log lines about the trips to the background.
    @ObservationIgnored private var trace = BackgroundTrace()

    init(entry: LibraryEntry) {
        self.entry = entry
        // Game mode starts only ready apps, which have a report; activity-host reports API level 35.
        bridge = SessionBridge(lifecycle: Lifecycle(targetSdk: entry.report?.targetSdk ?? 35))
        // LatinIME's Enter and delete are keys for an app before Jelly Bean.
        softKeyboard = SoftKeyboard(targetSdk: entry.report?.targetSdk ?? 35)
        #if DEBUG
        let withGuest = !SessionCheck.withoutGuest
        #else
        let withGuest = true
        #endif
        if withGuest {
            let runtime = RuntimeSessionHost(
                dataFolder: (try? LibraryPaths.standard())?.dataDirectory(for: entry.id).appending(path: "data"),
                preferRate: { [frameClockSlot] in frameClockSlot.setPreferredRate($0) })
            runtime.sessionWindowRenders = entry.report?.startsOnJavaPath != true
            self.runtime = runtime
            host = runtime
            waitForAnswer = { RuntimeSessionHost.wait(serial: $0, seconds: $1) }
            presents = { RuntimeSessionHost.presents($0) }
        } else {
            #if DEBUG
            runtime = nil
            host = NoGuestSessionHost()
            waitForAnswer = { NoGuestSessionHost.wait(serial: $0, seconds: $1) }
            presents = { NoGuestSessionHost.presents($0) }
            #else
            fatalError("every session has a guest")
            #endif
        }
        showsHint = !UserDefaults.standard.bool(forKey: Self.hintShownKey)
        showsFPS = UserDefaults.standard.bool(forKey: Self.showsFPSKey)
    }

    #if BENCHMARK
    /// Makes this session a benchmark run's, before it opens.
    func runBenchmark(_ hooks: BenchmarkHooks) {
        benchmark = hooks
        showsHint = false
        showsFPS = false
    }

    /// The guest's presents in this session, through every window it had (ADR-0041 d).
    var guestPresents: UInt64 {
        (runtime?.presentsOfRemovedWindows ?? 0) + (bridge.window == 0 ? 0 : presents(bridge.window))
    }

    /// The last rate the guest asked for with `ANativeWindow_setFrameRate`, 0 when it asked none.
    var guestAskedRate: Float { frameClockSlot.askedRate }
    #endif

    /// The session takes over the process once its view is there: it becomes the runtime's session, writes
    /// the last session's record, and starts the battery's reports, its frame clock, its observer of the background
    /// and the FPS label's sampler. SwiftUI may build a view's state more than once, so init does none of that.
    func open() {
        guard !isOpen else { return }
        isOpen = true
        Self.current = self
        var sink: FrameTickSink = VsyncChannelSink()
        #if BENCHMARK
        if let benchmark {
            sink = TickTee(sink, benchmark.ticks)
        } else {
            SessionEndReport.begin(entry)
        }
        #else
        SessionEndReport.begin(entry)
        #endif
        battery.start()
        // iOS's answer for notifications before the start's seed needs it, and the delegate for the app's posts
        // while it is in front (ADR-0074).
        NotificationHost.shared.refresh()
        NotificationHost.shared.start()
        controllers.start()
        // The mouse goes with GameController's; it came with its first report.
        mouseObserver = NotificationCenter.default.addObserver(forName: .GCMouseDidDisconnect, object: nil,
                                                               queue: .main) { [weak self] _ in
            MainActor.assumeIsolated {
                guard let self, GCMouse.mice().isEmpty else { return }
                let now = HardwareKeyboard.nanoseconds(ProcessInfo.processInfo.systemUptime)
                self.post(self.mouse.disconnect(time: now))
            }
        }
        let clock = DisplayLinkClock(sink: sink)
        frameClock = clock
        frameClockSlot.set(clock)
        clock.run(framesRun)
        #if DEBUG
        // Before the observer below, so each scene event is logged before the callbacks it causes.
        SessionCheck.observeScene()
        #endif
        // The GPU work must be scheduled before the background (ADR-0032, decision 6): the notification
        // comes on the main thread as the scene enters it, and SwiftUI's scene phase only later.
        backgroundObserver = NotificationCenter.default.addObserver(
            forName: UIScene.didEnterBackgroundNotification, object: nil, queue: nil
        ) { [weak self] _ in
            MainActor.assumeIsolated { self?.enteredBackground() }
        }
        countFrames()
    }

    /// The view is gone: the observer and the sampler stop, the frame clock pauses, and the runtime's
    /// requests no longer reach this session.
    func close() {
        guard isOpen else { return }
        isOpen = false
        if let backgroundObserver { NotificationCenter.default.removeObserver(backgroundObserver) }
        backgroundObserver = nil
        battery.stop()
        controllers.stop()
        if let mouseObserver { NotificationCenter.default.removeObserver(mouseObserver) }
        mouseObserver = nil
        if softKeyboard.isShown { textView?.hide() }
        frameRateTask?.cancel()
        frameRateTask = nil
        frameClock?.run(false)
        apkrt_vsync_background(0)
        if Self.current === self { Self.current = nil }
    }

    /// The orientation the session is to hold (ADR-0032, decision 5), or whether it turns (ADR-0038).
    var orientation: SessionOrientation {
        #if DEBUG
        if let requested = SessionCheck.requestedOrientation { return requested }
        #endif
        let report = entry.report
        return SessionOrientation(screenOrientation: report?.screenOrientation, configChanges: report?.configChanges,
                                  targetSdk: report?.targetSdk)
    }

    #if DEBUG
    /// The presents of every window and SurfaceView surface the guest has now (SessionCheck's ping request).
    var allPresents: UInt64 {
        let windows = [bridge.window] + bridge.surfaceWindows
        return windows.reduce(0) { $0 + ($1 == 0 ? 0 : presents($1)) }
    }

    /// The SurfaceView surfaces the guest has now and the frames they presented (the ping's resume gate): a Java
    /// app's session window is its decor, whose posts come within ms of the start and say nothing about whether the
    /// app behind the SurfaceView has drawn yet.
    var surfacePresents: (surfaces: Int, frames: UInt64) {
        let windows = bridge.surfaceWindows
        return (windows.count, windows.reduce(0) { $0 + presents($1) })
    }
    #endif

    /// iOS was asked to hold the window in `orientation`, which turns it after a while; a session that turns
    /// turns its window at each layout in another size.
    func holds(_ orientation: SessionOrientation) {
        heldOrientation = orientation
        bridge.turns = orientation == .turns
        bridge.resizes = SessionBridge.resizes(configChanges: entry.report?.configChanges,
                                               targetSdk: entry.report?.targetSdk)
        startIfLaidOut()
        // iOS turns the window within a fraction of a second; should it never do so, nor refuse, the
        // guest still starts, with the size the window has.
        Task {
            try? await Task.sleep(for: .seconds(2))
            guard !started else { return }
            heldOrientation = .atStart
            startIfLaidOut()
        }
    }

    /// The session's view, once, as it is made.
    func attach(_ view: SessionLayersView) {
        layersView = view
        showStartingWindow(on: view)
        view.onWindowMoved = { RuntimeSessionHost.windowsMoved() }
        view.onPointer = { [weak self, weak view] change in
            self?.pointed(change, scale: Double(view?.hostView.metalLayer.contentsScale ?? 1))
        }
    }

    /// The starting window at once, before the guest runs (ADR-0076): the colours the app's last start sent for the
    /// mode the session runs in, else Android's default; the library's icon.
    private func showStartingWindow(on view: SessionLayersView) {
        #if !BENCHMARK
        let paths = try? LibraryPaths.standard()
        let mode = StartingWindow.Mode(dark: UITraitCollection.current.userInterfaceStyle == .dark)
        startingMode = mode
        let (colours, fromCache) = paths.map { StartingWindow.load(from: $0.versionDirectory(for: entry), mode: mode) }
            ?? (StartingWindow.standard(mode), false)
        let icon = entry.iconFile.flatMap { file in
            paths.flatMap { UIImage(contentsOfFile: $0.applicationSupport.appendingPathComponent(file).path) }
        }
        let starting = StartingWindowView(colours, icon: icon) { [weak self] in self?.startingWindowFrame() }
        starting.frame = view.bounds
        view.addSubview(starting)
        startingWindow = starting
        startingShownAt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
        let line = "starting window: \(colours.hex) from \(fromCache ? "cache" : "default")"
        log.info("\(self.entry.id, privacy: .private(mask: .hash)): \(line, privacy: .private(mask: .hash))")
        #if DEBUG
        SessionCheck.event(line)
        #endif
        #endif
    }

    /// The colours the guest computed from the starting activity's theme (ADR-0076 decision 2): kept for the next start
    /// in the mode this session runs in; the window shown now keeps its colour, so nothing flickers.
    private func startingWindowSent(splash: UInt64, iconBackground: UInt64) {
        guard let colours = StartingWindow(request: splash, iconBackground: iconBackground),
              let paths = try? LibraryPaths.standard()
        else { return }
        do {
            try StartingWindow.store(colours, mode: startingMode, in: paths.versionDirectory(for: entry))
        } catch {
            log.error(
                "\(self.entry.id): the starting window's colours were not kept: \(error)")
        }
        #if DEBUG
        SessionCheck.event("starting window: \(colours.hex) kept for the next start, \(startingMode.rawValue)")
        #endif
    }

    /// At each frame of the display while the starting window shows: it goes at the first frame of the starting
    /// activity's window, the session's or an activity's own (StartingWindowWatch).
    private func startingWindowFrame() {
        guard let starting = startingWindow,
              let window = startingWatch.check([bridge.window] + bridge.activityWindows, presents: presents)
        else { return }
        starting.removeFromSuperview()
        startingWindow = nil
        let milliseconds = (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - startingShownAt) / 1_000_000
        let line = "starting window: gone at the first frame of window \(window) after \(milliseconds) ms"
        log.info("\(self.entry.id, privacy: .private(mask: .hash)): \(line, privacy: .private(mask: .hash))")
        #if DEBUG
        SessionCheck.event(line)
        #endif
    }

    /// A tap on a notification of `package` (ADR-0074 decision 4): for this session's app, the guest sends its content
    /// intent; one of another app is no tap of this session's.
    func notificationTapped(package: String, id: Int32, tag: String) {
        guard package == entry.id, started, !bridge.isBroken else { return }
        RuntimeSessionHost.notificationTapped(id: id, tag: tag)
        // The tap brought Minato back from the background: the app goes on at once, without the menu the return
        // shows otherwise, so that the activity of the tap comes to the front, as on Android (ADR-0032 decision 7,
        // changed for a notification's tap). A menu the user opened stays.
        if menuIsForTheReturn {
            #if DEBUG
            SessionCheck.event("menu closed for the tap")
            #endif
            closeMenu()
        }
    }

    /// The pointer's change, on the main thread.
    private func pointed(_ change: PointerChange, scale: Double) {
        mouse.scale = scale
        mouse.letterbox = bridge.letterbox
        let events: [PadEvent] = switch change {
        case .moved(let x, let y, let time): mouse.moved(x: x, y: y, time: HardwareKeyboard.nanoseconds(time))
        case .buttons(let mask, let x, let y, let time):
            mouse.buttons(mask, x: x, y: y, time: HardwareKeyboard.nanoseconds(time))
        case .scrolled(let dx, let dy, let time):
            mouse.scrolled(dx: dx, dy: dy, time: HardwareKeyboard.nanoseconds(time))
        case .exited(let time): mouse.exited(time: HardwareKeyboard.nanoseconds(time))
        }
        post(events)
    }

    /// The view's layer, the host side of every window the guest gets, and its SurfaceViews' layers (ADR-0043 c4).
    func attach(_ layer: CAMetalLayer, surfaces: SurfaceLayers) {
        self.layer = layer
        runtime?.layer = layer
        runtime?.surfaces = surfaces
        #if BENCHMARK
        benchmark?.layer(layer)
        surfaces.onAdd = { [weak self] in self?.benchmark?.surface($0) }
        #endif
    }

    /// The soft keyboard's view, once, as the session's view is made (ADR-0068 step 2c).
    func attach(_ textView: SoftKeyboardView) {
        self.textView = textView
        textView.onInsert = { [weak self] text in
            guard let self else { return }
            type(softKeyboard.insert(text))
        }
        textView.onDelete = { [weak self] in
            guard let self else { return }
            type(softKeyboard.deleteBackward())
        }
        textView.onReturn = { [weak self] in
            guard let self else { return }
            type(softKeyboard.returnKey())
        }
        textView.onDismissed = { [weak self] in self?.keyboardDismissed() }
        textView.onSelect = { [weak self] offset in
            guard let self else { return }
            type(softKeyboard.select(at: offset))
        }
    }

    /// The window was laid out: the size the guest starts with, and the next window's; while the guest has a
    /// window, a change it handles (ADR-0038, decision 1.4; ADR-0041, decision 12 a), or size compat, whose letterbox
    /// the view and the touches take (decision 12 b).
    func windowLaidOut(_ pixels: CGSize) {
        windowPixels = pixels
        let size = PixelSize(width: Int32(pixels.width.rounded()), height: Int32(pixels.height.rounded()))
        // The bars at this layout's turn, which a turn posts to the guest (ADR-0041 decision 8).
        bridge.systemBars = barInsets(scale: runtime?.layer?.contentsScale ?? 1).systemBars
        let handled = bridge.windowLaidOut(size, host: host)
        layersView?.letterbox = bridge.letterbox
        touches.letterbox = bridge.letterbox
        // A layout that turned nothing must not report again a session that has ended.
        if !handled.callbacks.isEmpty { report(handled) }
        startIfLaidOut()
    }

    /// The guest starts with its window's final size, which ADR-0028 hands over with the window: at the
    /// first layout in the orientation the session holds.
    private func startIfLaidOut() {
        guard isOpen, let heldOrientation, heldOrientation.fits(width: windowPixels.width, height: windowPixels.height)
        else { return }
        start()
    }

    /// The window is there; the guest starts with it, or with the foreground (Lifecycle): the paths and the
    /// session first, then the program off the main thread, activity-host or a Java app's app_process64, then its
    /// first events.
    private func start() {
        guard !started else { return }
        started = true
        guard let runtime else { return deliver(.start) }
        guard let (start, configuration) = guestStart(scale: runtime.layer?.contentsScale ?? 1) else {
            return couldNotStart("its base.apk has no valid SHA-256, which names its code path")
        }
        if entry.report?.startsOnJavaPath == true, let failure = prepareJavaStart(start) {
            return couldNotStart(failure)
        }
        frameClock?.setUnlock(Float(start.frameRateUnlock))
        frameClock?.setLimit(Float(frameRateLimit))
        // Apps that present without pacing are held to the limit at their presents (ADR-0078 decision 4).
        let presentLimit = FramePacing.presentLimit(limit: Float(frameRateLimit), unlock: Float(start.frameRateUnlock))
        let presentLimitSet = minato_graphics_set_frame_rate_limit(Int32(presentLimit))
        #if DEBUG
        SessionCheck.event("present limit \(presentLimit) result \(presentLimitSet)")
        #endif
        #if DEBUG
        SessionCheck.guestStarts()
        #endif
        SessionLogTap.begin(package: entry.id)
        // Before the session begins, so the app's first check finds the stored grant and no event goes.
        permissions.seed()
        if let failure = runtime.begin(start, configuration: configuration) {
            return couldNotStart(failure)
        }
        // The records of the clones of the user's files and their watches, once the mounts are made, and the app's
        // versions kept before the guest's cleaning (ADR-0057's addendum, point 4).
        if let data = (try? LibraryPaths.standard())?.dataDirectory(for: entry.id) {
            WriteBackHost.shared.begin(package: entry.id, download: data.appending(path: "download"))
        }
        let audio = audio
        Task.detached {
            // Before the guest runs, so its first stream opens on the host.
            audio.serveRuntime()
            // After the app's versions are kept, before the guest's cleaning (ADR-0057's addendum, point 4).
            WriteBackHost.shared.waitUntilSecured()
            let failure = RuntimeSessionHost.startProgram(start)
            await MainActor.run {
                if let failure { self.couldNotStart(failure) } else { self.deliver(.start) }
            }
        }
    }

    /// The guest's insets at the start: the scene's safe area at its turn, the window's pixels and the model's housing.
    private func barInsets(scale: CGFloat) -> GuestInsets {
        let scene = UIApplication.shared.connectedScenes.first as? UIWindowScene
        let safe = scene?.keyWindow?.safeAreaInsets ?? .zero
        let orientation: InterfaceOrientations = switch scene?.effectiveGeometry.interfaceOrientation {
        case .landscapeLeft: .landscapeLeft
        case .landscapeRight: .landscapeRight
        default: .portrait
        }
        let housing = GuestInsets.Housing(environment: ProcessInfo.processInfo.environment,
                                          machine: AppReport.Device.machine)
        return GuestInsets(safeArea: .init(top: safe.top, left: safe.left, bottom: safe.bottom, right: safe.right),
                           size: PixelSize(width: Int32(windowPixels.width.rounded()),
                                           height: Int32(windowPixels.height.rounded())),
                           orientation: orientation, device: .init(housing: housing, scale: scale))
    }

    /// What the program needs for this app, activity-host for a NativeActivity app without Java code (ADR-0028,
    /// decisions 3 and 14) or app_process64 for a Java app (ADR-0039 c5) and a NativeActivity app with its own Java
    /// code (ADR-0069 step 4a), with the window's size as the screen's in the session's orientation. Nil for an app
    /// without base.apk's digest, which names its code path (ADR-0039, decision 6).
    private func guestStart(scale: CGFloat) -> (GuestStart, GuestConfiguration)? {
        guard let kind = entry.report?.runtime, let paths = try? LibraryPaths.standard(),
              let bundle = Bundle.main.resourceURL, let digest = entry.base?.sha256
        else { return nil }
        // An app imported before decision 6 gets installd's cache and code_cache now.
        do {
            try paths.prepareData(for: entry.id)
        } catch {
            log.error(
                "\(self.entry.id, privacy: .private(mask: .hash)): its data folders: \(error.localizedDescription)")
        }
        let data = paths.dataDirectory(for: entry.id)
        #if BENCHMARK
        let environment = BenchmarkMode.guestEnvironment
        #elseif DEBUG
        let environment = Self.debugGuestEnvironment()
        #else
        let environment: [String] = []
        #endif
        // The bars the guest's floating windows are laid out inside (ADR-0041 decision 8).
        let bars = barInsets(scale: scale).barInsetsEnvironment
        let guestEnvironment = environment + [bars] + (Self.startIntent.map { ["MINATO_START_INTENT=\($0)"] } ?? [])
        #if DEBUG
        SessionCheck.event("guest \(bars)")
        #endif
        let version = paths.versionDirectory(for: entry)
        // An installed set keeps each split beside base.apk as split_<name>.apk (ADR-0048 decision 9).
        let splits = ((try? FileManager.default.contentsOfDirectory(atPath: version.path)) ?? [])
            .filter { $0.hasPrefix("split_") && $0.hasSuffix(".apk") }.sorted()
            .map { version.appending(path: $0).path }
        let start: GuestStart?
        switch kind {
        case .nativeActivity(let library) where entry.report?.startsOnJavaPath != true:
            start = GuestStart(
                package: entry.id, library: library, function: entry.report?.nativeFunction,
                apk: version.appending(path: "base.apk").path, apkSHA256: digest,
                appLibraries: paths.libraryDirectory(for: entry).path,
                data: data.appending(path: "data").path, deviceData: data.appending(path: "data_de").path,
                external: data.appending(path: "external").path, obb: data.appending(path: "obb").path,
                download: data.appending(path: "download").path,
                documents: data.appending(path: "documents").path,
                guestSystem: bundle.appending(path: "Guest").path, splits: splits, environment: guestEnvironment)
        case .nativeActivity, .art:
            // An unsigned APK has no signers.json.
            let signers = version.appending(path: SignersFile.fileName)
            // The compiled code the library kept for this boot class path (ADR-0053, M6 c), if any; ART rejects a stale
            // one anyway, but not mounting it spares the load.
            let oat = GuestStart.bootClassPathChecksum(guestSystem: bundle.appending(path: "Guest").path)
                .flatMap { paths.oatFolders(for: entry, bootClassPath: $0) }
                .map { GuestStart.OatFolders(code: $0.code.path, containers: $0.containers.path) }
            start = GuestStart(
                javaApp: entry.id, apk: version.appending(path: "base.apk").path, apkSHA256: digest,
                signers: FileManager.default.fileExists(atPath: signers.path) ? signers.path : nil,
                appLibraries: paths.libraryDirectory(for: entry).path,
                data: data.appending(path: "data").path, deviceData: data.appending(path: "data_de").path,
                external: data.appending(path: "external").path, obb: data.appending(path: "obb").path,
                download: data.appending(path: "download").path,
                documents: data.appending(path: "documents").path,
                guestData: paths.guestDataDirectory(for: entry.id).path,
                guestSystem: bundle.appending(path: "Guest").path,
                // The kept pack slices and the feature modules' splits, which prepareJavaStart lays out in
                // local_testing (ADR-0050 decisions 2 and 3).
                localTesting: entry.usesLocalTesting, splits: splits, environment: guestEnvironment, oat: oat)
        }
        guard var start else { return nil }
        // ES 3.1 and up on ANGLE's Vulkan backend, by the installed set's highest glEsVersion (ADR-0044 d)).
        start.angleBackend = ANGLEBackend(requiredGLESVersion: entry.report?.requiredGLESVersion)
        // The app's sockets without INTERNET answer EPERM, as on Android (ADR-0054 c2a).
        start.internet = entry.report?.usesInternet ?? true
        let screenMaximum = (UIApplication.shared.connectedScenes.first as? UIWindowScene)?.screen
            .maximumFramesPerSecond ?? 60
        #if BENCHMARK
        // A benchmark run is judged at the app's own settings; only a capped run takes its FPS unlock, as an app's
        // profile hands it (ADR-0066 step 4).
        if let run = BenchmarkMode.run {
            let unlock = BenchmarkConditions.frameRateUnlock(for: run.configuration.scene)
            start.apply(AppProfile(frameRate: AppProfile.FrameRate(rawValue: unlock)), screenMaximum: screenMaximum)
        }
        #else
        // The user's choices for this app (ADR-0065, ADR-0066).
        start.apply(AppProfile.load(for: entry.id, in: paths), screenMaximum: screenMaximum)
        #endif
        #if BENCHMARK
        // A benchmark run keeps its own fixed setup.
        frameRateLimit = 0
        #else
        frameRateLimit = FramePacing.limit(stored: UserDefaults.standard.integer(forKey: Self.frameRateLimitKey),
                                           screenMaximum: screenMaximum)
        #endif
        let displayRate = FramePacing.displayRate(screenMaximum: Float(screenMaximum), limit: Float(frameRateLimit),
                                                  unlock: Float(start.frameRateUnlock))
        backgroundVsyncPeriod = FramePacing.backgroundVsyncPeriod(displayRate: displayRate)
        #if DEBUG
        SessionCheck.event("profile device \(start.deviceProfile ?? "default") unlock \(start.frameRateUnlock)")
        SessionCheck.event("frame rate limit \(frameRateLimit) unlock \(start.frameRateUnlock) display "
            + "\(Int(displayRate)) screen \(screenMaximum)")
        #endif
        // Android's locale is the first preferred language, with the region's settings where it names none.
        let language = Locale(identifier: Locale.preferredLanguages.first ?? "en")
        let configuration = GuestConfiguration(
            scale: Double(scale), width: Int32(windowPixels.width.rounded()), height: Int32(windowPixels.height.rounded()),
            dark: UITraitCollection.current.userInterfaceStyle == .dark,
            refreshRate: Int32(displayRate),
            languageCode: language.language.languageCode?.identifier,
            regionCode: language.region?.identifier ?? Locale.current.region?.identifier)
        return (start, configuration)
    }

    /// A Java app's /data in Caches and its read-only files, at every start, since iOS may empty Caches (ADR-0039
    /// c5): nil once they are there, else why the app cannot start.
    private func prepareJavaStart(_ start: GuestStart) -> String? {
        do {
            _ = try LibraryPaths.standard().prepareJavaStart(for: entry, codePath: start.codePath)
            return nil
        } catch {
            return "its folders could not be made: \(error.localizedDescription)"
        }
    }

    #if DEBUG
    /// tmp/guest-environment's MINATO_* entries for the guest (ADR-0030 V5's data step), such as libvulkan's
    /// MINATO_VULKAN_BGRA8_FIRST=1: a restarted process gets no launch arguments, so a file in Minato's
    /// container carries them. Each entry and each skipped line is logged. Release builds have none of it.
    private static func debugGuestEnvironment() -> [String] {
        let file = URL.temporaryDirectory.appending(path: "guest-environment")
        let text = (try? String(contentsOf: file, encoding: .utf8)) ?? ""
        let parsed = DebugGuestEnvironment.parse(text)
        for entry in parsed.entries {
            log.notice("guest environment (Debug): \(entry, privacy: .private(mask: .hash))")
            SessionCheck.event("guest environment \(entry)")
        }
        for skipped in parsed.skipped {
            log.error("guest environment (Debug): \(skipped, privacy: .public) skipped, only MINATO_* keys pass")
            SessionCheck.event("guest environment skipped \(skipped)")
        }
        // Minato's own switches (MINATO_AUDIO_MUTE) are read in this process, before the session starts.
        DebugGuestEnvironment.exportToHost(parsed.entries)
        // The session check's WebView trace (guest-log) is the guest's too: its provider reads the guest's environment.
        var entries = parsed.entries
        if getenv("MINATO_WEBVIEW_TRACE").map({ String(cString: $0) }) == "1",
           !entries.contains(where: { $0.hasPrefix("MINATO_WEBVIEW_TRACE=") }) {
            entries.append("MINATO_WEBVIEW_TRACE=1")
            SessionCheck.event("guest environment MINATO_WEBVIEW_TRACE=1 (the check's guest log)")
        }
        return entries
    }
    #endif

    /// The guest cannot start: the library tells why at its next start (decision 8).
    private func couldNotStart(_ reason: String) {
        log.error(
            "\(self.entry.id, privacy: .private(mask: .hash)) cannot start: \(reason, privacy: .private(mask: .hash))")
        #if DEBUG
        SessionCheck.event("could not start \(reason)")
        #endif
        #if BENCHMARK
        if let benchmark { return benchmark.ended(nil, reason) }
        #endif
        startFailure = reason
        SessionEndReport.startFailed(reason)
        restart(after: .startFailed)
    }

    /// Back to the library, once the exports to Photos under way are done or 5 s have passed (ADR-0057 step e) and the
    /// app's edits of the user's files are written back, 5 s at most (its addendum). After a clean end of an app that
    /// is not compiled for this Minato, through compile mode (ADR-0053, M6 c, E5): the user just left it, so nothing
    /// waits.
    private func restart(after end: SessionEnd) {
        // The end is the user's or the app's: no notice at the library's next start (ADR-0032, decision 8). Get Info
        // names an app's own end soon after its start.
        SessionEndReport.ended(end, byUser: quitAsked)
        SessionLogTap.end()
        if end.asksForCompile, startFailure == nil { requestCompileIfNeeded() }
        Task { [weak self, photos = runtime?.photos] in
            await photos?.settle(within: 5)
            await WriteBackHost.shared.endSession()
            Restart.now { [weak self] in self?.restartFailed = true }
        }
    }

    /// The launch request of compile mode for this app, when it has Java code without compiled code for the bundle's
    /// boot class path and its compile did not fail for it.
    private func requestCompileIfNeeded() {
        #if DEBUG
        if SessionCheck.withoutCompile { return }
        #endif
        guard let paths = try? LibraryPaths.standard(), let guest = Bundle.main.resourceURL?.appending(path: "Guest"),
              let bootClassPath = GuestStart.bootClassPathChecksum(guestSystem: guest.path),
              let entry = ((try? Library.entries(in: paths)) ?? []).first(where: { $0.id == self.entry.id }),
              paths.needsCompiling(entry, bootClassPath: bootClassPath)
        else { return }
        do {
            try LaunchRequestStore(folder: paths.applicationSupport)
                .write(LaunchRequest(package: entry.id, time: .now, kind: .compile))
        } catch {
            log.error(
                "\(entry.id, privacy: .private(mask: .hash)): no compile request: \(error.localizedDescription)")
        }
    }

    /// The program ended, after onDestroy or by itself (ADR-0032, decision 7): back to the library. A crash
    /// ends the process without this.
    func programEnded(status: Int32) {
        log.info("\(self.entry.id, privacy: .private(mask: .hash)) ended with status \(status)")
        SessionEndReport.ended()
        #if DEBUG
        SessionCheck.event("program ended \(status)")
        SessionCheck.event("angle swapchains \(minato_graphics_angle_vulkan_swapchains())")
        #endif
        #if BENCHMARK
        if let benchmark {
            return benchmark.ended(status, status == 0 ? nil : "the variant ended with status \(status)")
        }
        #endif
        restart(after: .exited(status))
    }

    /// The guest started: the first session shows how to reach the menu for 3 s.
    private func guestStarted() {
        #if DEBUG
        SessionCheck.event(showsHint ? "hint shown" : "hint not shown")
        SessionCheck.gameModeStarted(self)
        #endif
        guard showsHint else { return }
        UserDefaults.standard.set(true, forKey: Self.hintShownKey)
        Task {
            try? await Task.sleep(for: .seconds(3))
            showsHint = false
        }
    }

    /// iOS moved the scene from `old` to `new`.
    func sceneChanged(from old: ScenePhase, to new: ScenePhase) {
        switch new {
        case .active:
            if old == .background { deliver(.foreground) }
            deliver(.active)
            var parked: UInt32 = 0
            var longest: UInt64 = 0
            apkrt_background_gate(&parked, &longest)
            if let trip = trace.returned(at: clock_gettime_nsec_np(CLOCK_UPTIME_RAW), gateParked: parked,
                                         gateLongest: longest) {
                traceReturn(of: trip)
            }
            if started { permissions.foreground() }
            #if DEBUG
            if menuWaitsOnReturn { SessionCheck.returned(to: self) }
            #endif
            menuWaitsOnReturn = false
        case .inactive:
            deliver(old == .background ? .foreground : .inactive)
        case .background:
            if old == .active { deliver(.inactive) }
            deliver(.background)
            showMenuForTheReturn()
        @unknown default:
            break
        }
    }

    /// iOS moved the scene to the background; SwiftUI's scene phase follows later, which then changes
    /// nothing.
    private func enteredBackground() {
        SessionLogTap.own(trace.entered(at: clock_gettime_nsec_np(CLOCK_UPTIME_RAW), memory: Self.memorySummary()))
        controllers.enteredBackground()
        deliver(.inactive)
        deliver(.background)
        // The frame clock stopped, but Android answers a requested vsync for a stopped app too: SurfaceFlinger's
        // EventThread (requestNextVsync, its dispatch loop, shouldConsumeEvent) has no gate for a stopped activity
        // or an invisible window and falls back to a synthetic vsync at about 60 Hz with the display off, and
        // ViewRootImpl's scheduleTraversals posts a sync barrier that only a delivered vsync removes (doTraversal).
        // Without it, every event after STOP (trim, save state) waits behind that barrier until the return. The
        // runtime answers each request until the display link's first tick at the return; iOS's suspension stops it
        // with the process. A Java app only for now: a native app's render loop would then keep drawing here.
        if entry.report?.startsOnJavaPath == true { apkrt_vsync_background(backgroundVsyncPeriod) }
        showMenuForTheReturn()
    }

    /// The return shows Minato's menu over the app, which the background paused and stopped and which starts again
    /// only with Continue (ADR-0032, decision 7, the menu's pause).
    private func showMenuForTheReturn() {
        guard bridge.lifecycle.menuIsOpen, !menuIsOpen else { return }
        #if BENCHMARK
        guard benchmark == nil else { return }
        #endif
        menuIsOpen = true
        menuIsAtRoot = false
        menuWaitsOnReturn = true
        menuIsForTheReturn = true
        #if DEBUG
        SessionCheck.event("menu opened for the return")
        #endif
    }

    func memoryWarning() {
        // Minato's own give-back answers every warning (patch 0022: ANGLE parks as in its emergency band for a
        // second, which keeps a burst cheap); the guest's onLowMemory has the bridge's 60 s limit after it.
        let graphics = minato_graphics_memory_warning()
        #if DEBUG
        let handled = bridge.handle(.memoryWarning, host: host)
        let note = MemoryWarningCheck.note(passedOn: handled.callbacks.contains(.onLowMemory),
                                           since: bridge.lowMemoryHeldFor)
        SessionCheck.event("memory warning delivered: \(note); ANGLE \(graphics == 0 ? "parks" : "has no 0022")")
        report(handled)
        #else
        _ = graphics
        deliver(.memoryWarning)
        #endif
    }

    func openMenu(atRoot: Bool = false) {
        guard !menuIsOpen else { return }
        #if BENCHMARK
        guard benchmark == nil else { return }
        #endif
        menuIsOpen = true
        menuIsAtRoot = atRoot
        #if DEBUG
        SessionCheck.event("menu opened")
        #endif
        controllers.cancelTouches()
        deliver(.menuOpened)
    }

    func closeMenu() {
        guard menuIsOpen else { return }
        menuIsOpen = false
        menuIsAtRoot = false
        menuIsForTheReturn = false
        #if DEBUG
        SessionCheck.event("menu closed")
        #endif
        deliver(.menuClosed)
        // A sheet may have taken the keyboard's focus.
        if softKeyboard.isShown, let textView, !textView.isFirstResponder { textView.becomeFirstResponder() }
    }

    /// The system's back (ADR-0041 decision 10), as Android's back button gives it, for the edge gesture (step b2),
    /// once a menu that is open has given the focus back. With UIKit's keyboard up it only puts the keyboard away, as
    /// Android's input method takes the first BACK.
    func back() {
        let keyboardTook = softKeyboard.takesBack()
        closeMenu()
        if keyboardTook {
            textView?.hide()
            #if DEBUG
            SessionCheck.event("back hid the keyboard")
            #endif
            keyboardHidden()
            return
        }
        #if DEBUG
        SessionCheck.event("back")
        #endif
        let wasBroken = bridge.isBroken
        let handled = bridge.back(.commit, progress: 0, edge: 0, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    /// "Show FPS" or "Hide FPS" in the menu.
    func showFPS(_ on: Bool) {
        showsFPS = on
        UserDefaults.standard.set(on, forKey: Self.showsFPSKey)
        #if DEBUG
        SessionCheck.event(on ? "fps shown" : "fps hidden")
        #endif
        countFrames()
    }

    #if DEBUG
    /// The returns check's line of what the session holds (SessionCheck.liveCounts), nil without the runtime's host.
    var liveCounts: String? { (host as? RuntimeSessionHost)?.liveCounts }
    #endif

    /// While the label is on, samples the presents of the guest's window about once a second.
    private func countFrames() {
        frameRateTask?.cancel()
        frameRate = FrameRateMeter()
        fps = nil
        guard isOpen, showsFPS else { return }
        frameRateTask = Task { [weak self] in
            while !Task.isCancelled, self != nil {
                self?.sampleFrameRate()
                try? await Task.sleep(for: .seconds(1))
            }
        }
    }

    /// The window or SurfaceView surface with the most presents (ADR-0041 decision 3; ADR-0043 c4).
    private func sampleFrameRate() {
        let (window, count) = ([bridge.window] + bridge.surfaceWindows).map { ($0, presents($0)) }
            .max { $0.1 < $1.1 } ?? (0, 0)
        fps = frameRate.sample(window: window, presents: count, at: Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9)
        #if DEBUG
        SessionCheck.event("fps window \(window) presents \(count) value \(fps.map(String.init) ?? "none")")
        #endif
    }

    /// Quit in the menu: the guest ends, then Minato restarts into the library. In the menu of a back at the task's
    /// root, the app stops as Android leaves a task in the back, and ends without onDestroy (ADR-0041 decision 10).
    func quit() {
        quitAsked = true
        let atRoot = menuIsAtRoot
        menuIsOpen = false
        menuIsAtRoot = false
        #if DEBUG
        SessionCheck.event(atRoot ? "quit at root" : "quit")
        #endif
        deliver(atRoot ? .quitAtRoot : .quit)
    }

    /// A touch callback of the window, with its pixels per point.
    func touched(_ phase: TouchPhase, _ changes: [TouchChange], scale: Double) {
        #if DEBUG
        if phase == .began { changes.forEach { SessionCheck.touchClock($0.samples.last?.timestamp ?? 0) } }
        #endif
        touches.scale = scale
        // SDL's field keeps the keyboard at a tap outside, as on Android 15, and the tap goes to the game.
        outsideTap.keepsKeyboard = softKeyboard.keepsKeyboardAtOutsideTap
        let decision = outsideTap.touched(phase, changes, keyboardShown: softKeyboard.isShown)
        // A touch that may put the keyboard away waits in outsideTap until it is known, then reaches the guest.
        for callback in outsideTap.release() { post(touches.translate(callback.phase, callback.changes)) }
        switch decision {
        case .none:
            break
        case .hide:
            hideForTap()
        case .hideAfterGrace(let token):
            DispatchQueue.main.asyncAfter(deadline: .now() + OutsideTap.grace) { [weak self] in
                guard let self, outsideTap.graceEnded(token) else { return }
                hideForTap()
            }
        }
    }

    /// A tap outside the field (ADR-0068 a): UIKit's keyboard goes as by the user's hide, which the guest hears of after
    /// the tap itself, as on Android.
    private func hideForTap() {
        #if DEBUG
        SessionCheck.event("keyboard tapped away")
        #endif
        _ = textView?.resignFirstResponder()
    }

    /// A press callback of a hardware keyboard's keys, on the main thread.
    func keyed(_ phase: KeyPhase, _ presses: [HardwareKeyPress]) {
        let events: [KeyboardEvent]
        switch phase {
        case .down, .up:
            events = presses.flatMap {
                keyboard.press(usage: $0.usage, down: phase == .down, time: HardwareKeyboard.nanoseconds($0.timestamp))
            }
        case .cancelled:
            events = keyboard.releaseAll(time: HardwareKeyboard.nanoseconds(presses.last?.timestamp ?? 0))
        }
        let passed = events.compactMap { event -> KeyboardEvent? in
            guard case .key(let key) = event else { return event }
            return keyFocus.pass(key).map(KeyboardEvent.key)
        }
        guard !passed.isEmpty else { return }
        keySink.channel = bridge.inputChannel ?? 0
        keySink.post(passed)
    }

    /// The game controllers' records, on the main thread.
    private func post(_ events: [PadEvent]) {
        let passed = events.compactMap { event -> PadEvent? in
            switch event {
            case .key(let key): padFocus.pass(key).map(PadEvent.key)
            case .axes(let axes): padFocus.passes(axes) ? event : nil
            case .deviceAdded, .deviceRemoved: event
            }
        }
        padSink.channel = bridge.inputChannel ?? 0
        padSink.post(passed)
    }

    /// The guest's window gained or lost the focus: on a loss, the keys it holds end with a cancelled up, as Android's
    /// InputDispatcher gives them (onFocusChangedLocked), after the focus's callback here.
    private func focusKeys(_ focused: Bool) {
        let time = Int64(clock_gettime_nsec_np(CLOCK_UPTIME_RAW))
        let keys = keyFocus.focus(focused, time: time)
        if !keys.isEmpty {
            keySink.channel = bridge.inputChannel ?? 0
            keySink.post(keys.map(KeyboardEvent.key))
        }
        let pads = padFocus.focus(focused, time: time)
        if !pads.isEmpty {
            padSink.channel = bridge.inputChannel ?? 0
            padSink.post(pads.map(PadEvent.key))
        }
    }

    private func post(_ events: [MotionEvent]) {
        guard !events.isEmpty else { return }
        motionSink.channel = bridge.inputChannel ?? 0
        motionSink.post(events)
    }

    #if DEBUG
    /// The layer's opacity, as session-check logs it.
    var layerIsOpaque: Bool { layer?.isOpaque ?? false }

    /// The guest's size and the letterbox, as session-check logs them (ADR-0041, decision 12).
    var sizeLine: String {
        let guest = bridge.guestSize
        guard let box = bridge.letterbox else { return "guest \(guest.width)x\(guest.height) letterbox none" }
        return "guest \(guest.width)x\(guest.height) letterbox \(box.frame.left),\(box.frame.top),\(box.frame.right),"
            + "\(box.frame.bottom) scale " + String(format: "%.4f", box.scale)
    }
    #endif

    /// A request of the guest (ADR-0028, decision 4), on the main thread.
    func received(_ request: SessionRequest) {
        #if DEBUG
        SessionCheck.event("request \(request.checkLine)")
        #endif
        switch request {
        case .finish:
            deliver(.finish)
        case .keepScreenOn(let on):
            UIApplication.shared.isIdleTimerDisabled = on
        case .frameRate:
            // The request handler gave it to the frame clock already.
            break
        case .windowOpaque(let opaque):
            if let runtime { runtime.windowOpaque = opaque } else { layer?.isOpaque = opaque }
            #if DEBUG
            SessionCheck.event("layer opaque \(layerIsOpaque ? 1 : 0)")
            #endif
        case .startFailed(let reason):
            log.error(
                "\(self.entry.id, privacy: .private(mask: .hash)) cannot start: \(reason)")
            startFailure = reason
            SessionEndReport.startFailed(reason)
        case .open(let id, let text):
            opens.requested(id: id, text: text, inBackground: bridge.isInBackground)
        case .openCancel(let id):
            opens.cancelled(id: id)
        case .pick(let id, let text):
            picks.requested(id: id, text: text)
        case .pickCancel(let id):
            picks.cancelled(id: id)
        case .ime(let serial, let text):
            imeRequested(serial: serial, text: text)
        case .backAtRoot:
            // Where Android moves the task to the back, which would end Minato's session (ADR-0041 decision 10).
            openMenu(atRoot: true)
        case .orientation(let value):
            orientationRequested(Int(value))
        case .permission(let id, let text):
            permissions.requested(id: id, text: text)
        case .permissionCancel(let id):
            permissions.cancelled(id: id)
        case .notification(let text):
            if let request = NotificationRequest(text: text) {
                NotificationHost.shared.handle(request, package: entry.id, appName: entry.displayName)
            }
        case .askInstallSources(let id, let text):
            installs.requested(.askSources(id: id, text: text))
        case .confirmInstall(let id, let text):
            installs.requested(.confirm(id: id, text: text))
        case .uninstall(let id, let text):
            installs.requested(.uninstall(id: id, text: text))
        case .startingWindow(let splash, let iconBackground):
            startingWindowSent(splash: splash, iconBackground: iconBackground)
        }
    }

    /// The top activity's setRequestedOrientation: for a value that forces a side, iOS is asked to hold that side
    /// (ADR-0032's per-app orientation) and the bridge takes the layout in it as a turn, which reaches Java as the
    /// configuration and the resize, as apk-run turns its window. Other values leave the session as it is.
    private func orientationRequested(_ value: Int) {
        #if DEBUG
        SessionCheck.event("orientation request \(value)")
        #endif
        guard let side = SessionOrientation(requested: value), side != bridge.requested,
              let scene = UIApplication.shared.connectedScenes.first as? UIWindowScene
        else { return }
        bridge.requested = side
        // A refusal keeps the side the window has; the guest keeps its size then.
        heldOrientation = AppDelegate.hold(side, in: scene) {}
    }

    /// The guest's input method (ADR-0068 step 2c): UIKit's keyboard follows its served editor, the bar above it the
    /// field's text (keyboard plan b), and a tap outside the keyboard and the field puts it away (plan a). An extract's
    /// text is never logged, only its length.
    private func imeRequested(serial: Int64, text: String) {
        guard let request = ImeRequest(text: text, serial: serial) else { return }
        switch request {
        case .show:
            outsideTap.showRequested()
        case .start, .stop:
            outsideTap.field = nil  // the new editor's view comes with its next field
        case .field:
            _ = softKeyboard.handle(request)
            outsideTap.field = softKeyboard.field.map(inPoints)
            showBar()
            return
        case .extract:
            _ = softKeyboard.handle(request)
            #if DEBUG
            SessionCheck.event("keyboard \(softKeyboard.bar.map(String.init(describing:)) ?? "no text bar")")
            #endif
            showBar()
            return
        case .hide:
            break
        }
        guard let command = softKeyboard.handle(request) else { return }
        #if DEBUG
        SessionCheck.event("keyboard \(command)")
        #endif
        switch command {
        case .show(let traits): textView?.show(traits)
        case .update(let traits): textView?.update(traits)
        case .hide: textView?.hide()
        case .release:
            // A restart's start comes within this, so the keyboard stays up through it (SoftKeyboard).
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.1) { [weak self] in
                guard let self, softKeyboard.releaseExpired() else { return }
                textView?.hide()
            }
        }
    }

    /// A rectangle in the window's pixels in the session view's points.
    private func inPoints(_ rect: FieldRect) -> FieldRect {
        let scale = Double(runtime?.layer?.contentsScale ?? 1)
        return FieldRect(left: rect.left / scale, top: rect.top / scale, right: rect.right / scale,
                         bottom: rect.bottom / scale)
    }

    /// The bar's text, or none where the field shows its own (SoftKeyboard.showsBar): the keyboard's top without the
    /// bar in the guest's pixels, from the cover, which takes the bar in while it shows.
    private func showBar() {
        guard let textView else { return }
        var top: Double?
        if keyboardCover > 0 {
            let scale = Double(runtime?.layer?.contentsScale ?? 1) / Double(bridge.letterbox?.scale ?? 1)
            top = Double(bridge.guestSize.height) - Double(keyboardCover) + Double(textView.barHeight) * scale
        }
        textView.showText(softKeyboard.showsBar(keyboardTop: top) ? softKeyboard.bar : nil)
    }

    /// UIKit took the keyboard away on its own: a tap outside the field (hideForTap), an iPad's dismiss key. The menu's
    /// sheet and the background give it back afterwards, so they change nothing.
    private func keyboardDismissed() {
        guard !menuIsOpen, UIApplication.shared.applicationState == .active, softKeyboard.isShown else { return }
        softKeyboard.userHid()
        textView?.hide()
        #if DEBUG
        SessionCheck.event("keyboard dismissed")
        #endif
        keyboardHidden()
    }

    /// The guest hears of the user's hide as Android's input method hiding itself on BACK (ADR-0068): an app that tracks
    /// its keyboard itself asks for it again at the next tap.
    private func keyboardHidden() {
        let wasBroken = bridge.isBroken
        let handled = bridge.keyboardHidden(host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    private func type(_ records: [TextRecord]) {
        guard !records.isEmpty else { return }
        textSink.channel = bridge.inputChannel ?? 0
        textSink.post(records)
    }

    /// The answer to a pick request (ADR-0057): the number of files the manifest names, nil for a cancel.
    private func pickAnswered(_ id: UInt64, _ picked: Int?) {
        let outcome = picked.map { "\($0) picked" } ?? "cancelled"
        log.info("\(self.entry.id, privacy: .private(mask: .hash)): pick \(id) \(outcome, privacy: .public)")
        let wasBroken = bridge.isBroken
        let handled = bridge.pickAnswered(id: id, picked: picked, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    private func installSourcesAnswered(_ id: UInt64, _ granted: Bool) {
        let wasBroken = bridge.isBroken
        let handled = bridge.installSourcesAnswered(id: id, granted: granted, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    private func installAnswered(_ id: UInt64, _ outcome: InstallOutcome, _ reason: InstallFailureReason) {
        let wasBroken = bridge.isBroken
        let handled = bridge.installAnswered(id: id, outcome, reason: reason, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    private func uninstallAnswered(_ id: UInt64, _ outcome: UninstallOutcome) {
        let wasBroken = bridge.isBroken
        let handled = bridge.uninstallAnswered(id: id, outcome, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    /// The app removed itself with the user's yes (ADR-0077): as Android stops a package it removes, the session ends
    /// at once, without the app's own teardown, which would write into the data folder that just went.
    private func removedItself() {
        #if DEBUG
        SessionCheck.event("uninstall removed the app itself")
        #endif
        quitAsked = true
        restart(after: .lifecycleEnded)
    }

    /// UIKit's keyboard covers `pixels` of the session's view (ADR-0068 step 2d): every window's ime() inset.
    func keyboardCovers(_ pixels: Int32) {
        #if DEBUG
        SessionCheck.event("keyboard covers \(pixels)")
        #endif
        keyboardCover = pixels
        showBar()
        let wasBroken = bridge.isBroken
        let handled = bridge.keyboardCovers(pixels: pixels, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    /// The answer to an open request (ADR-0062), which the guest's framework activity finishes with.
    private func openAnswered(_ id: UInt64, _ outcome: OpenOutcome) {
        log.info(
            "\(self.entry.id): open \(id) \(String(describing: outcome), privacy: .public)")
        let wasBroken = bridge.isBroken
        let handled = bridge.openAnswered(id: id, outcome, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    /// A SurfaceView's request (ADR-0043 c4), on the main thread, in the order the runtime took them.
    func surfaceRequested(_ request: SurfaceRequest) {
        #if DEBUG
        SessionCheck.event("surface \(request.operation) token \(request.token) z \(request.z)")
        #endif
        let wasBroken = bridge.isBroken
        let handled = bridge.surfaceRequested(request, host: host)
        // A post that broke the channel ends the session, as a callback's does.
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    /// A window request of the guest's (ADR-0041), on the main thread, in the order the runtime took them.
    func windowRequested(_ request: WindowRequest) {
        #if DEBUG
        SessionCheck.event("window \(request.operation) token \(request.token) type \(request.type)")
        #endif
        let wasBroken = bridge.isBroken
        let handled = bridge.windowRequested(request, host: host)
        if !wasBroken, bridge.isBroken { report(handled) }
    }

    private func deliver(_ event: Lifecycle.Event) {
        report(bridge.handle(event, host: host))
    }

    /// Whether the frame clock runs: the lifecycle's rule for the app's kind (ADR-0041, decision 2), a Java app's
    /// frames while the scene is in the foreground (the c6 host fixes), and none once the channel broke.
    private var framesRun: Bool {
        let javaApp = entry.report?.startsOnJavaPath == true
        return !bridge.isBroken && bridge.lifecycle.framesRun(javaApp: javaApp)
    }

    /// Logs what the guest was sent, runs the wait for its answer, and returns to the library once the
    /// guest has ended or its channel broke.
    private func report(_ handled: SessionBridge.Handled) {
        for callback in handled.callbacks {
            log.info(
                "\(self.entry.id, privacy: .private(mask: .hash)): \(String(describing: callback), privacy: .public)")
            #if DEBUG
            SessionCheck.event("callback \(callback)")
            #endif
        }
        #if DEBUG
        // The bridge's own waits at the background come after the callbacks they answered.
        for answer in handled.answers {
            SessionCheck.answer(answer.callback, result: answer.result, seconds: answer.seconds)
        }
        #endif
        for (callback, serial) in zip(handled.callbacks, handled.serials) where trace.times(callback) {
            traceAnswer(to: callback, serial: serial)
        }
        if handled.callbacks.contains(.onCreate) { guestStarted() }
        // The input channel comes with the first onResume: the pads connected before it join the guest's devices.
        if handled.callbacks.contains(.onResume), let channel = bridge.inputChannel {
            padSink.channel = channel
            padSink.offerAll()
        }
        frameClock?.run(framesRun)
        // A gesture that is open when the focus goes ends with a CANCEL (ADR-0036, decision 3).
        if handled.callbacks.contains(.onWindowFocusChanged(false)) {
            post(touches.focusLost(at: Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9))
        }
        for case .onWindowFocusChanged(let focused) in handled.callbacks { focusKeys(focused) }
        if let wait = handled.wait { waitForGuest(wait) }
        if bridge.isBroken {
            log.error("\(self.entry.id, privacy: .private(mask: .hash)): the session's channel broke")
        }
        if bridge.lifecycle.hasEnded || bridge.isBroken {
            #if BENCHMARK
            if let benchmark { return benchmark.ended(nil, bridge.isBroken ? "the session's channel broke" : nil) }
            #endif
            restart(after: bridge.isBroken ? .channelBroke : .lifecycleEnded)
        }
    }

    /// apkrt_memory_summary's line now: the footprint and ANGLE's counts.
    private static func memorySummary() -> String {
        var line = [CChar](repeating: 0, count: 512)
        guard apkrt_memory_summary(&line, line.count) > 0 else { return "" }
        return String(cString: line)
    }

    /// The guest's answer to the trip's pause or stop, `serial`, waited for off the main thread for as long as the
    /// trip lasts and the process runs (iOS's suspension freezes the wait with it), then its line.
    private func traceAnswer(to callback: Lifecycle.Callback, serial: UInt32) {
        guard serial != 0, let enteredAt = trace.enteredAt else { return }
        let trip = trace.trip
        let thread = Thread {
            let result = apkrt_session_wait(serial, 600)
            var at = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
            if result == 1 { _ = apkrt_session_answer_time(serial, &at) }
            SessionLogTap.own(BackgroundTrace.answerLine(trip: trip, callback: callback, result: result, at: at,
                                                        enteredAt: enteredAt))
        }
        thread.name = "MinatoTripAnswer"
        thread.start()
    }

    /// The trip's return: the memory 10 s later beside the memory before it, unless another trip began meanwhile.
    private func traceReturn(of trip: Int) {
        Task { [weak self] in
            try? await Task.sleep(for: BackgroundTrace.afterReturn)
            guard let self, isOpen, let line = trace.returnLine(trip: trip, after: Self.memorySummary()) else { return }
            SessionLogTap.own(line)
        }
    }

    /// Waits for the guest's answer off the main thread, at most Lifecycle.answerTimeout; a background task
    /// holds the time, so iOS does not suspend the process meanwhile (ADR-0032, decision 7).
    private func waitForGuest(_ wait: SessionBridge.Wait) {
        let app = UIApplication.shared
        let task = app.beginBackgroundTask(withName: "Answer to \(wait.callback)")
        let seconds = Double(Lifecycle.answerTimeout.components.seconds)
        Task.detached { [waitForAnswer] in
            #if DEBUG
            let start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)
            #endif
            let result = waitForAnswer(wait.serial, seconds)
            #if DEBUG
            SessionCheck.answer(wait.callback, result: result, since: start)
            #endif
            await MainActor.run {
                self.report(self.bridge.finished(wait, result: result, host: self.host))
                if task != .invalid { app.endBackgroundTask(task) }
            }
        }
    }
}

/// The frame clock for the runtime's request handler, which calls it on the guest's thread without blocking:
/// empty until the session opens.
private final class FrameClockSlot: Sendable {
    private let clock = Mutex<DisplayLinkClock?>(nil)
    private let asked = Mutex<Float>(0)

    /// The last rate the guest asked for, 0 when it asked none: a benchmark run's requested_rate.
    var askedRate: Float { asked.withLock { $0 } }

    func set(_ clock: DisplayLinkClock) {
        self.clock.withLock { $0 = clock }
    }

    func setPreferredRate(_ rate: Float) {
        if rate > 0 { asked.withLock { $0 = rate } }
        clock.withLock { $0 }?.setPreferredRate(rate)
    }
}

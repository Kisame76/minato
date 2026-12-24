#if DEBUG
import APKLibrary
import APKSession
import Darwin
import Foundation
import GameController
import Metal
import Synchronization
import UIKit

/// Answers tools/session-check.sh in the Simulator and on the iPhone (ADR-0032, test 6). A restarted process
/// gets no launch arguments, so the script leaves its requests as files in tmp/session-check/, which every process
/// reads; nothing happens without that folder. On the iPhone, where each copy is a session with the phone's file
/// service, the script can hand them in at launch and as minato://check URLs instead (CheckRequests,
/// takeLaunchRequests, take) and read the events and the guest's output from the console (CheckConsole). Each process
/// appends what it does to tmp/session-check/events, one line per event: "<seconds since 1970> <pid> <event>".
///   way      "url", "workspace" or "none": the only way both modes restart (Restart.requestedWay).
///   tap      a package: the library taps that app once its entries are loaded, and removes the file.
///   quit     game mode opens its menu 1.5 s after its start, or 0.5 s plus the seconds the file names,
///            and chooses Quit 1.5 s later.
///   confirm  the fallback's alert, once it is up, answers OK by itself after the seconds the file names
///            (1 when it names none), which ends the process.
///   orientation  "landscape" or "portrait": game mode holds that instead of the app's own.
///   unanswered   the next restart's first request goes unanswered, so it times out; the file is removed.
///   frame-rate-limit  a step, 120, 60 or 30 (0 for the screen's highest): each process stores it as Settings' Frame
///            Rate Limit at its launch, as the user's pick does, and logs "frame rate limit stored <n>"; the file
///            stays.
///   forget-hint  the next process forgets that game mode showed its hint and that the FPS label is on, as
///            before the first session, and removes the file.
///   crash    an exit status: game mode ends at its start as the runtime ends a program, reporting that
///            status, and removes the file.
///   start-failed  a reason: game mode's app reports that it cannot start, and the file is removed.
///   tone     game mode plays a test tone through the audio host for the seconds the file names (2 when it
///            names none), then logs the frames its render block read.
///   fps      a rate, or "hide": without a guest, every window presents that many frames a second, and game
///            mode turns the FPS label on through its menu; "hide" turns it off there.
///   no-guest game mode runs without a guest, as before ADR-0028 d): every post and wait is answered at once.
///   guest-log  the guest's log (its stderr, logcat's tag format) goes to tmp/session-check/guest-log, and its
///            stdout to tmp/session-check/guest-out: a Java app's System.out, which Android sends to the log. The
///            WebView trace goes there too (MINATO_WEBVIEW_TRACE: each load's scheme, page events, the view's place).
///   extra-session  once the guest starts, game mode builds a second GameSession for the same app and keeps
///            it, as SwiftUI may build a view's state more than once; it must change nothing.
///   turn-library  the library asks its scene to turn to landscape, as a turned device would, logs whether iOS
///            refused and the orientation a second later, and removes the file (ADR-0038, decision 1.1).
///   turn-session  2 s after the guest's start, game mode asks its scene to turn to landscape, as a turned
///            device would, then a second after that layout back to portrait, logging the orientation and the
///            window's pixels after each, and removes the file (ADR-0038, test 3).
///   status-bar  game mode shows the status bar, for the Game Mode check of ADR-0038 step e.
///   audio-disconnect  that many seconds after the guest's start (1 for "yes"), the audio host disconnects every
///            open stream, as a reroute that changes the rate does, for audio-live's error callback; the file goes.
///   resize   <width>x<height> in pixels: 2 s after the guest's start, game mode takes that size as a layout would,
///            as the iPhone Duo's fold gives one (ADR-0041, decision 12), and logs the guest's size and the letterbox;
///            the file goes. The view itself keeps its size.
///   compile-hold  seconds: compile mode waits that long before dex2oat starts, with its screen up and its
///            background task held, so that a check sees the screen, cancels or goes to the background meanwhile.
///   no-compile  game mode's sessions ask for no compile mode, so that the next guest log is the app's own, not
///            dex2oat's (ADR-0053, M6 c, E5); compile mode itself still runs for a request already there.
///   footprint-log  every 10 s from the guest's start the process's physical footprint, the memory iOS counts
///            against it, and every iOS memory warning, one line each in tmp/session-check/footprint-log:
///            "<seconds since 1970> footprint <bytes>" and "<seconds since 1970> warning <bytes>".
///   ping     once a second while game mode runs: when the file is there, it goes and the event "pong presents <n>
///            scene <state> surfaces <k> surface frames <m>" says that the host's main thread answers, how many frames
///            the guest's windows have presented so far, the scene's state, and the SurfaceView surfaces the guest has
///            with their frames (the resume round of tools/java-start-check.sh waits for an app's own first frame).
///   warning  the same poll posts iOS's memory warning (didReceiveMemoryWarningNotification) as many times as the file
///            says (1 to 10, 1 for none), so GameModeView's handler and the session's rate limit see it as iOS's own;
///            each logs "memory warning delivered: <what the bridge did>" (MemoryWarningCheck); the file goes.
///   menu     the same poll opens game mode's menu, logs "menu opened" and closes it 0.5 s later, as the three-finger
///            gesture and the menu's Continue do; the file goes.
///   menu-hold  the same poll opens game mode's menu and leaves it open, logs "menu held"; the file goes. A menu that
///            is open when Minato goes to the background stays open over the paused app at the return, and `menu`
///            closes it (Continue), as the resume round's leave with the menu open does.
///   keyboard-views  the same poll logs "keyboard views <views>", the keyboard bar's views that are on screen in any
///            of the app's windows: each visible KeyboardBarView and each other visible glass (UIVisualEffectView), by
///            class and frame in screen points, or "none"; the file goes. Never the bar's text. While the keyboard is
///            up the bar is there; once it went, none may stay (device-regressions entry 2, a piece of the bar's glass
///            left behind). The event ends with " focus yes" or " focus no": whether the session's text view holds
///            the keyboard (is the first responder), so that a bar without it shows as left behind.
///   continue  the menu that waits over the app at a return from the background (ADR-0032 decision 7, the menu's
///            pause) chooses Continue after the seconds the file names (1 when it names none) and logs "menu
///            continued"; the file stays for every return.
///   window-crc  with guest-log, graphics/host writes a line per post of a window drawn by the CPU, with the
///            CRC-32 of its pixels (minato_graphics_set_window_crc), into the guest log from the guest's start on
///            (ADR-0043 b5, step f).
///   window-by-drawables  graphics/host draws the windows' buffers into drawables, as before ADR-0043 b5, from the
///            guest's start on (minato_graphics_set_window_by_drawables), for step f's footprint comparison.
///   window-by-contents  graphics/host shows the windows' buffers as contents in the Simulator too, the iPhone's
///            way, from the guest's start on (minato_graphics_set_window_by_contents).
///   window-trace  graphics/host traces the first posts of each window to stderr, how each ended and what decided
///            it, from the guest's start on (minato_graphics_set_window_trace), for a device run of a window that
///            stays black; with guest-log the lines go to its file.
///   window-dump  the poll has graphics/host dump each window's last shown buffer into
///            tmp/session-check/window-dump-files/ (minato_graphics_window_dump), logs "window dump <n>" and removes
///            the file (step f's screenshots compare with it).
///   pick-allow  a save's or a folder's alert (ADR-0057 step d) chooses Save or Allow by itself 1 s after it is up,
///            as the user's tap does, and logs "pick allowed"; the file stays for every alert.
///   install-allow  an app installer's alerts, whether it may install apps and the install, and the alert for an
///            app's request to remove an app (ADR-0077) choose Allow, Install and Delete by themselves 1 s after they
///            are up and log "install alert answered <key>".
///   install-deny  the same alerts choose their other button (Don't Allow, Cancel) by themselves, as the user's
///            refusal, and log the same line with that key; install-allow wins where both are there.
///   pad      the same poll connects a hidden GCVirtualController and plays tools/gamepad-check.sh's steps on it
///            (ADR-0068 decision 5): each button down for 60 ms, then the sticks, triggers and d-pad, each back to
///            rest, then disconnects it; it logs "virtual pad lacks <element>" for each button a touch controller
///            does not have (GCInputButtonHome, which its configuration refuses, and the stick clicks), "virtual pad
///            connected" and "virtual pad done". The file goes.
///   notification-cold-tap  a package: Minato taps that app's newest delivered notification as it launches, before
///            the library has its entries, as UNUserNotificationCenter's didReceive does when the tap launched it
///            (ADR-0074 decision 4), and removes the file. The response goes to the delegate at once, on the main
///            thread, while the scene is not active yet.
///   notification-foreground-tap  a package: the same when the scene next enters the foreground, as didReceive comes
///            for a tap in Notification Center while Minato is in the background; the file goes. Both take the
///            response notification-response-save kept, when there is one, so they come as fast as iOS's.
///   notification-response-save  a package: at launch Minato keeps the response to that app's newest delivered
///            notification in tmp/notification-response and logs "notification response saved"; the file goes.
///   notification-repost  "<package> <seconds>": at launch, or by the session's poll, Minato hands that app's newest
///            delivered notification to iOS once more, delivered after the seconds, so that its banner comes while
///            Minato is in the background or not running, for a tap through SpringBoard; the file goes.
///   notification-tap  the same poll taps the app's newest delivered notification, as UNUserNotificationCenter's
///            didReceive would (ADR-0074 decision 4); the file goes.
///   pad-rumble  the pad request's virtual pad gets a fake for haptics that logs its motors' commands ("pad <id>
///            rumble run <strong> <weak>", "... stop", "... release"); before it goes, the pad plays a one-shot of
///            300 ms at amplitude 255, then the waveform 100, 100, 100 ms at 255, 0, 128 repeating from its second
///            step, cancelled after 650 ms, as an app's InputDevice vibrator would ask. It logs "virtual pad
///            vibrators <ids>" first. The file stays.
///   java-path  a NativeActivity app without code starts on the Java path, through app_process, and the library
///            says so (APKReport.nativeActivityOnJavaPath, ADR-0069's flip before the iPhone's numbers). The file
///            stays: every process of the check reads it at its start.
///   pad-only  game mode hands the guest only the controllers that connect during a pad request, none that were
///            there before (the Simulator lists one of its own).
///   permission-allow  Minato's alert for a permission request (ADR-0063 decision 2) chooses Allow by itself 1 s
///            after it is up, as the user's tap does, and logs "permission allowed"; the file stays for every alert.
///   permission-deny  the same alert chooses Don't Allow by itself, and logs "permission denied".
///   end      a package: the library removes that app, then the whole folder, which ends the check. On the
///            iPhone the script cannot delete files in the app's container itself.
/// A request's file says "yes" when it names nothing; an empty file is none.
enum SessionCheck {
    static let folder = URL.temporaryDirectory.appending(path: "session-check", directoryHint: .isDirectory)

    private static var isOn: Bool { FileManager.default.fileExists(atPath: folder.path) }
    /// Whether a check runs (its folder is there): code outside this file asks before it gathers anything for an event.
    static var checking: Bool { isOn }

    /// The launch's requests (MINATO_CHECK_REQUESTS, CheckRequests) become the files the script's copy would have
    /// made, the folder with them, so a device check needs no copy through the phone's file service at its start.
    /// Only the process the script launched has them; a process that iOS or the script starts later finds the files.
    static func takeLaunchRequests(environment: [String: String] = ProcessInfo.processInfo.environment) {
        if console.isOn {
            let copy = fcntl(2, F_DUPFD_CLOEXEC, 3)
            if copy >= 0 { consoleDescriptor.store(copy, ordering: .releasing) }
        }
        let requests = CheckRequests.launch(environment: environment)
        guard !requests.isEmpty else { return }
        do {
            try CheckRequests.write(requests, into: folder)
            event("requests from launch \(requests.map(\.name).joined(separator: " "))")
        } catch {
            FileHandle.standardError.write(Data("minato-check: launch requests not written: \(error)\n".utf8))
        }
    }

    /// A minato://check/<name>?<value> URL (CheckRequests) during a check: its request as the file the script's copy
    /// would have made; the session's poll or the next reader takes it as always. True for every minato://check URL,
    /// taken or not (no check runs, or a name that is no plain file name), so it is never opened as a file.
    @MainActor
    static func take(_ url: URL) -> Bool {
        guard CheckRequests.isCheck(url) else { return false }
        guard isOn, let request = CheckRequests.request(from: url) else { return true }
        do {
            try CheckRequests.write([request], into: folder)
            event("request from url \(request.name)")
        } catch {
            event("request from url \(request.name) not written")
        }
        return true
    }

    /// An empty file is no request: on the iPhone the script cannot delete one, only empty it.
    private static func requested(_ name: String) -> Bool {
        text(of: name) != nil
    }

    private static func text(of name: String) -> String? {
        guard isOn, let text = try? String(contentsOf: folder.appending(path: name), encoding: .utf8) else { return nil }
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? nil : trimmed
    }

    /// Whether game mode runs without a guest.
    static var withoutGuest: Bool { requested("no-guest") }

    /// Whether game mode's sessions ask for no compile mode.
    static var withoutCompile: Bool { requested("no-compile") }

    /// Whether a NativeActivity app without code starts on the Java path (ADR-0069's flip; the request "java-path").
    static var nativeActivityOnJavaPath: Bool { requested("java-path") }

    /// Whether Minato's permission alert answers Allow by itself (ADR-0063 decision 2).
    static var allowsPermissions: Bool { requested("permission-allow") }

    /// Whether it answers Don't Allow by itself (the user's refusal).
    static var deniesPermissions: Bool { requested("permission-deny") }

    /// Whether a save's or a folder's alert answers by itself (ADR-0057 step d).
    static var allowsPicks: Bool { requested("pick-allow") }

    /// Whether an app installer's alerts (whether it may install apps, and the install) answer yes by themselves.
    static var allowsInstalls: Bool { requested("install-allow") }

    /// Whether they answer no by themselves (the user's refusal).
    static var deniesInstalls: Bool { requested("install-deny") }

    /// How long compile mode waits before dex2oat starts; 0 without the request.
    static var compileHold: Double { text(of: "compile-hold").flatMap(Double.init) ?? 0 }

    /// Whether game mode shows the status bar (ADR-0038, step e).
    static var showsStatusBar: Bool { requested("status-bar") }

    /// The guest is about to start: its stderr, which the runtime hands it as descriptor 2, goes to the
    /// file the script reads, and its stdout, descriptor 1, to guest-out (ADR-0039 c5).
    static func guestStarts() {
        if requested("window-by-drawables"), minato_graphics_set_window_by_drawables(1) == 0 {
            event("window by drawables")
        }
        if requested("window-by-contents"), minato_graphics_set_window_by_contents(1) == 0 {
            event("window by contents")
        }
        if requested("window-trace"), minato_graphics_set_window_trace(1) == 0 {
            event("window trace on")
        }
        guard requested("guest-log") else { return }
        for (name, descriptor, prefix) in [("guest-log", Int32(2), CheckConsole.guestLogPrefix),
                                           ("guest-out", Int32(1), CheckConsole.guestOutPrefix)] {
            let file = open(folder.appending(path: name).path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0o644)
            guard file >= 0 else { return event("\(name) failed") }
            if console.isOn, teeToConsole(descriptor, file: file, prefix: prefix) { continue }
            dup2(file, descriptor)
            close(file)
        }
        event("guest log on")
        // The WebView trace of the guest's provider and graphics/host (webview.m), into the same log.
        setenv("MINATO_WEBVIEW_TRACE", "1", 1)
        if requested("window-crc"), minato_graphics_set_window_crc("-") == 0 {
            event("window crc on")
        }
        startFootprintLog()
    }

    /// With the console (MINATO_CHECK_CONSOLE=1): `descriptor` becomes a pipe that a thread of its own copies to
    /// `file`, which it then owns, and a line at a time to the console behind `prefix`, so the device check reads the
    /// guest's log from the console with no copy through the phone's file service. False when no pipe could be made.
    private static func teeToConsole(_ descriptor: Int32, file: Int32, prefix: String) -> Bool {
        var ends: [Int32] = [-1, -1]
        guard pipe(&ends) == 0 else { return false }
        _ = fcntl(ends[0], F_SETFD, FD_CLOEXEC)
        _ = fcntl(ends[1], F_SETFD, FD_CLOEXEC)
        dup2(ends[1], descriptor)
        close(ends[1])
        let readEnd = ends[0]
        let thread = Thread {
            var lines = CheckConsole.Lines(prefix: prefix)
            var buffer = [UInt8](repeating: 0, count: 16 * 1024)
            while true {
                let count = buffer.withUnsafeMutableBytes { read(readEnd, $0.baseAddress, $0.count) }
                if count < 0, errno == EINTR { continue }
                guard count > 0 else { break }
                _ = buffer.withUnsafeBytes { write(file, $0.baseAddress, count) }
                console.guest(&lines, buffer[0..<count])
            }
            console.end(&lines)
            close(readEnd)
            close(file)
        }
        thread.name = "MinatoCheckConsole"
        thread.start()
        return true
    }

    /// Where the footprint log's sampler lives while the process runs.
    private static let footprintTimer = Mutex<DispatchSourceTimer?>(nil)

    /// The footprint-log request: a line now and every 10 s, and one per memory warning, in the file the script reads.
    private static func startFootprintLog() {
        guard requested("footprint-log") else { return }
        let file = folder.appending(path: "footprint-log")
        try? Data().write(to: file)
        @Sendable func line(_ kind: String) {
            let text = String(format: "%.3f", Date.now.timeIntervalSince1970) + " \(kind) \(physFootprint)\n"
            guard let handle = try? FileHandle(forWritingTo: file) else { return }
            defer { try? handle.close() }
            _ = try? handle.seekToEnd()
            try? handle.write(contentsOf: Data(text.utf8))
        }
        _ = NotificationCenter.default.addObserver(
            forName: UIApplication.didReceiveMemoryWarningNotification, object: nil, queue: nil
        ) { _ in
            line("warning")
            event("memory warning")
        }
        let timer = DispatchSource.makeTimerSource(queue: .global(qos: .utility))
        timer.schedule(deadline: .now(), repeating: 10)
        timer.setEventHandler { line("footprint") }
        timer.resume()
        footprintTimer.withLock { $0 = timer }
    }

    /// The process's physical footprint in bytes, -1 when the kernel does not say.
    private static var physFootprint: Int64 {
        var info = task_vm_info_data_t()
        var count = mach_msg_type_number_t(MemoryLayout<task_vm_info_data_t>.size / MemoryLayout<integer_t>.size)
        let result = withUnsafeMutablePointer(to: &info) { pointer in
            pointer.withMemoryRebound(to: integer_t.self, capacity: Int(count)) {
                task_info(mach_task_self_, task_flavor_t(TASK_VM_INFO), $0, &count)
            }
        }
        return result == KERN_SUCCESS ? Int64(info.phys_footprint) : -1
    }

    /// The returns check (java-start-check's glsurface-returns-test round): with the file "live-counts", game mode
    /// logs a line a second of what the session holds (liveCounts).
    static var wantsLiveCounts: Bool { requested("live-counts") }

    /// The surfaces' and requested windows' layers made so far, held weakly: a layer of a window that went must be
    /// gone, with its drawables, once the registry and graphics/host let it go.
    private struct MadeLayer {
        weak var layer: CALayer?
    }

    /// Used on the main thread only (SurfaceLayers, the live line's loop), in Debug builds.
    nonisolated(unsafe) private static var madeLayers: [MadeLayer] = []

    static func layerMade(_ layer: CALayer) {
        madeLayers.append(MadeLayer(layer: layer))
    }

    /// "live windows <n> surfaces <n> layers <alive> of <made> gpu <MiB> foot <MiB>": the registry's windows on the
    /// session's layer, the surfaces' and requested windows' layers in the session view, the made layers still alive,
    /// the Metal device's allocated bytes (the drawables and textures of every layer and of ANGLE) and the footprint.
    @MainActor static func liveCounts(windows: Int, surfaces: Int) -> String {
        let alive = madeLayers.filter { $0.layer != nil }.count
        let gpu = MTLCreateSystemDefaultDevice().map { Double($0.currentAllocatedSize) / 1_048_576 } ?? -1
        let foot = Double(physFootprint) / 1_048_576
        return String(format: "live windows %d surfaces %d layers %d of %d gpu %.1f foot %.1f", windows, surfaces,
                      alive, madeLayers.count, gpu, foot)
    }

    /// The way the script asks for.
    static var requestedWay: Restart.Way? { text(of: "way").flatMap(Restart.Way.init) }

    /// The orientation the script asks game mode to hold.
    static var requestedOrientation: SessionOrientation? {
        switch text(of: "orientation") {
        case "landscape": .landscape
        case "portrait": .portrait
        default: nil
        }
    }

    /// Whether the restart's first request goes unanswered, once.
    @MainActor
    static func dropsAnswer() -> Bool {
        guard requested("unanswered") else { return false }
        try? FileManager.default.removeItem(at: folder.appending(path: "unanswered"))
        event("answer dropped")
        return true
    }

    /// Events come from the main thread, the audio host's queue and guest threads: one at a time, so that no
    /// line overwrites another at the file's end, and in the order of their times.
    private static let writing = Mutex(())

    /// UIApplication's state, for the events of a notification's tap and the restart it makes (trace only).
    @MainActor static var appState: String {
        switch UIApplication.shared.applicationState {
        case .active: "active"
        case .inactive: "inactive"
        case .background: "background"
        @unknown default: "unknown"
        }
    }

    /// What the apps other than Minato's own test apps are known by (CheckEventPrivacy): cut from every event, so
    /// that a folder left on a device after a check holds nothing of the apps someone uses.
    private static let keptOut = Mutex(Set<String>())

    /// Keeps `entries`' names, packages and files out of the events for the rest of the process.
    static func keepOut(_ entries: [LibraryEntry]) {
        keepOut(entries.flatMap(CheckEventPrivacy.names(of:)))
    }

    static func keepOut(_ names: [String]) {
        guard !names.isEmpty else { return }
        keptOut.withLock { $0.formUnion(names) }
    }

    /// `text` with every kept-out name as "<app>".
    static func redacted(_ text: String) -> String {
        CheckEventPrivacy.redact(text, names: keptOut.withLock { $0 })
    }

    /// The events on stderr too with MINATO_CHECK_CONSOLE=1, for the device check's console (CheckConsole).
    private static let console = CheckConsole(environment: ProcessInfo.processInfo.environment) { line in
        var text = line
        text.withUTF8 { bytes in
            var done = 0
            while done < bytes.count {
                let wrote = write(consoleDescriptor.load(ordering: .acquiring), bytes.baseAddress! + done,
                                  bytes.count - done)
                if wrote < 0, errno == EINTR { continue }
                guard wrote > 0 else { return }
                done += wrote
            }
        }
    }

    /// The console that devicectl or simctl gave the process, descriptor 2 as it was at the launch: the guest's start
    /// moves descriptor 2 to its log (guestStarts, SessionLogTap), and the console's lines must not go there.
    private static let consoleDescriptor = Atomic<Int32>(2)

    static func event(_ text: String) {
        guard isOn else { return }
        let text = redacted(text)
        writing.withLock { _ in
            let line = CheckConsole.line(time: Date.now.timeIntervalSince1970, pid: getpid(), text: text)
            console.event(line)
            let file = folder.appending(path: "events")
            if let handle = try? FileHandle(forWritingTo: file) {
                defer { try? handle.close() }
                _ = try? handle.seekToEnd()
                try? handle.write(contentsOf: Data(line.utf8))
            } else {
                try? Data(line.utf8).write(to: file)
            }
        }
    }

    /// The mode chosen at launch, and the seconds since the launch request was written.
    static func processStarted(_ mode: LaunchMode, request: LaunchRequest?) {
        if let text = text(of: "frame-rate-limit"), let limit = Int(text) {
            UserDefaults.standard.set(limit, forKey: GameSession.frameRateLimitKey)
            event("frame rate limit stored \(limit)")
        }
        if requested("forget-hint") {
            UserDefaults.standard.removeObject(forKey: GameSession.hintShownKey)
            UserDefaults.standard.removeObject(forKey: GameSession.showsFPSKey)
            try? FileManager.default.removeItem(at: folder.appending(path: "forget-hint"))
        }
        let seconds = request.map { String(format: " %.3f", Date.now.timeIntervalSince($0.time)) } ?? ""
        switch mode {
        case .gameMode(let entry), .compileMode(let entry), .library(.appNotReady(let entry)): keepOut([entry])
        case .library(.appNotFound(let package)): keepOut(CheckEventPrivacy.names(package: package))
        case .library(.quitUnexpectedly(let notice)):
            keepOut(CheckEventPrivacy.names(package: notice.package ?? "", others: [notice.name]))
        case .library(nil): break
        }
        switch mode {
        case .gameMode(let entry): event("process gameMode \(entry.id)\(seconds)")
        case .compileMode(let entry): event("process compileMode \(entry.id)\(seconds)")
        case .library(nil): event("process library\(seconds)")
        case .library(.appNotFound(let package)): event("process library appNotFound \(package)\(seconds)")
        case .library(.appNotReady(let entry)): event("process library appNotReady \(entry.id)\(seconds)")
        case .library(.quitUnexpectedly(let notice)):
            // The cause only: no app's name or package (CheckEventPrivacy).
            event("process library quitUnexpectedly \(notice.checkEvent)\(seconds)")
            // The runtime's record of the end, which Report a Problem shows: its size and its cause line only.
            if let cause = notice.record.first {
                event("process library lastSessionRecord \(notice.record.count) lines: \(cause)")
            }
        }
    }

    /// A cold tap (ADR-0074 decision 4) as Minato launches: the app's newest delivered notification, tapped before
    /// the library is made, as iOS's didReceive comes when the tap launched Minato.
    @MainActor static func coldTapIfRequested() {
        // The scene's steps with UIApplication's state, which a notification's tap and the restart it makes are read
        // against (java-start-check's notify-tap-test rounds).
        event("launched state \(appState)")
        for (name, label) in [(UIScene.willEnterForegroundNotification, "willEnterForeground"),
                              (UIScene.didActivateNotification, "didActivate"),
                              (UIScene.willDeactivateNotification, "willDeactivate"),
                              (UIScene.didEnterBackgroundNotification, "didEnterBackground")] {
            NotificationCenter.default.addObserver(forName: name, object: nil, queue: .main) { _ in
                MainActor.assumeIsolated { event("scene \(label) state \(appState)") }
            }
        }
        repostIfRequested()
        if let package = text(of: "notification-response-save") {
            try? FileManager.default.removeItem(at: folder.appending(path: "notification-response-save"))
            NotificationHost.shared.saveNewestResponse(package: package, to: savedResponse)
        }
        NotificationCenter.default.addObserver(forName: UIScene.willEnterForegroundNotification, object: nil,
                                               queue: .main) { _ in
            MainActor.assumeIsolated {
                guard let package = text(of: "notification-foreground-tap") else { return }
                try? FileManager.default.removeItem(at: folder.appending(path: "notification-foreground-tap"))
                event("notification foreground tap requested \(package) state \(appState)")
                tapNow(package: package)
            }
        }
        guard let package = text(of: "notification-cold-tap") else { return }
        try? FileManager.default.removeItem(at: folder.appending(path: "notification-cold-tap"))
        event("notification cold tap requested \(package) state \(appState)")
        tapNow(package: package)
    }

    /// notification-repost's request, taken once.
    private static func repostIfRequested() {
        guard let words = text(of: "notification-repost")?.split(separator: " "), let package = words.first else {
            return
        }
        try? FileManager.default.removeItem(at: folder.appending(path: "notification-repost"))
        let seconds = words.dropFirst().first.flatMap { Double($0) } ?? 8
        NotificationHost.shared.repostNewest(package: String(package), after: seconds)
    }

    /// The response notification-response-save kept, next to the requests' folder, which the check empties.
    private static var savedResponse: URL {
        folder.deletingLastPathComponent().appending(path: "notification-response")
    }

    /// A tap at once: the saved response, as fast as iOS's didReceive, else the newest delivered notification's.
    @MainActor private static func tapNow(package: String) {
        if NotificationHost.shared.tapSaved(from: savedResponse) { return }
        event("notification tap: no saved response")
        NotificationHost.shared.tapNewestNow(package: package)
    }

    /// The library taps the requested app once, as the user would.
    @MainActor
    static func tapIfRequested(in library: LibraryModel) async {
        let file = folder.appending(path: "tap")
        guard let package = text(of: "tap"), let entry = library.entries.first(where: { $0.id == package }) else { return }
        try? FileManager.default.removeItem(at: file)
        event("tap \(package)")
        switch await library.launch(entry) {
        case nil: break
        case .openSigning: event("blocked openSigning")
        case .explain(_, let reason): event("blocked \(reason)")
        }
    }

    /// The library asks to turn to landscape once; in portrait only, iOS refuses and the scene stays portrait.
    @MainActor
    static func turnLibraryIfRequested() async {
        guard requested("turn-library"),
              let scene = UIApplication.shared.connectedScenes.first(where: { $0 is UIWindowScene }) as? UIWindowScene
        else { return }
        try? FileManager.default.removeItem(at: folder.appending(path: "turn-library"))
        scene.requestGeometryUpdate(.iOS(interfaceOrientations: .landscape)) { @Sendable error in
            event("library turn refused \(error.localizedDescription)")
        }
        try? await Task.sleep(for: .seconds(1))
        event("library orientation \(orientationName(scene.effectiveGeometry.interfaceOrientation))")
    }

    /// Turns game mode's scene to landscape and back, as the emulator's reference turns the device
    /// (tools/android-reference.sh): rotation-test is ready a second after its first focus.
    @MainActor
    private static func turn(_ session: GameSession) {
        try? FileManager.default.removeItem(at: folder.appending(path: "turn-session"))
        guard let scene = UIApplication.shared.connectedScenes.first(where: { $0 is UIWindowScene }) as? UIWindowScene
        else { return event("session turn without a scene") }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(2))
            await turn(scene, of: session, to: .landscape)
            try? await Task.sleep(for: .seconds(1))
            await turn(scene, of: session, to: .portrait)
        }
    }

    /// Asks `scene` for `mask` and waits at most 3 s for the window's layout in it.
    @MainActor
    private static func turn(_ scene: UIWindowScene, of session: GameSession, to mask: UIInterfaceOrientationMask) async {
        scene.requestGeometryUpdate(.iOS(interfaceOrientations: mask)) { @Sendable error in
            event("session turn refused \(error.localizedDescription)")
        }
        let wide = mask == .landscape
        for _ in 0..<30 where (session.windowPixels.width > session.windowPixels.height) != wide {
            try? await Task.sleep(for: .seconds(0.1))
        }
        event("session orientation \(orientationName(scene.effectiveGeometry.interfaceOrientation)) "
            + "window \(Int(session.windowPixels.width))x\(Int(session.windowPixels.height))")
    }

    /// Hands game mode's session the size `text` names, 2 s after the guest's start, as a fold's layout would.
    @MainActor
    private static func resize(_ session: GameSession, to text: String) {
        try? FileManager.default.removeItem(at: folder.appending(path: "resize"))
        let parts = text.split(separator: "x").compactMap { Double($0) }
        guard parts.count == 2, parts.allSatisfy({ $0 > 0 }) else { return event("resize malformed \(text)") }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(2))
            session.windowLaidOut(CGSize(width: parts[0], height: parts[1]))
            event("resize \(text) \(session.sizeLine)")
        }
    }

    private static func orientationName(_ orientation: UIInterfaceOrientation) -> String {
        switch orientation {
        case .portrait: "portrait"
        case .portraitUpsideDown: "portraitUpsideDown"
        case .landscapeLeft: "landscapeLeft"
        case .landscapeRight: "landscapeRight"
        default: "unknown"
        }
    }

    /// The check is over: the library removes the requested apps, one package per line, then the folder.
    @MainActor
    static func endIfRequested(in library: LibraryModel) async {
        guard let text = text(of: "end") else { return }
        let packages = Set(text.split(whereSeparator: \.isNewline).map(String.init))
        let entries = library.entries.filter { packages.contains($0.id) }
        if !entries.isEmpty { await library.remove(entries) }
        // The last event: a device check that reads the console has no folder to watch for.
        event("check ended")
        try? FileManager.default.removeItem(at: folder)
    }

    /// The sessions "extra-session" built, kept for the process's life.
    @MainActor private static var extraSessions: [GameSession] = []

    /// Game mode's guest starts: the window's size in pixels it starts with, the window's facts, then the
    /// menu and Quit when the script asks for them.
    @MainActor
    static func gameModeStarted(_ session: GameSession) {
        guard isOn else { return }
        event("start window \(Int(session.windowPixels.width))x\(Int(session.windowPixels.height))")
        event("layer opaque \(session.layerIsOpaque ? 1 : 0)")
        if let status = text(of: "crash").flatMap(Int32.init) {
            try? FileManager.default.removeItem(at: folder.appending(path: "crash"))
            event("crash \(status)")
            SessionEndReport.endAsTheRuntimeWould(status)
        }
        if let status = text(of: "self-kill").flatMap(Int32.init) {
            try? FileManager.default.removeItem(at: folder.appending(path: "self-kill"))
            event("self-kill \(status)")
            // As the runtime ends a program that kills itself (ADR-0028, decision 5): its report, then the end handler.
            SessionEndReport.reportAsTheRuntimeWould(status)
            session.programEnded(status: status)
        }
        if let reason = text(of: "start-failed") {
            try? FileManager.default.removeItem(at: folder.appending(path: "start-failed"))
            event("start failed \(reason)")
            session.received(.startFailed(reason))
        }
        if requested("tone") { playTone(session.audio, seconds: text(of: "tone").flatMap(Double.init) ?? 2) }
        if requested("turn-session") { turn(session) }
        if let size = text(of: "resize") { resize(session, to: size) }
        if requested("audio-disconnect") {
            let seconds = text(of: "audio-disconnect").flatMap(Double.init) ?? 1
            try? FileManager.default.removeItem(at: folder.appending(path: "audio-disconnect"))
            Task { @MainActor in
                try? await Task.sleep(for: .seconds(seconds))
                event("audio disconnect forced")
                session.audio.disconnectAll()
            }
        }
        poll(session)
        if requested("extra-session") {
            extraSessions.append(GameSession(entry: session.entry))
            event("extra session made")
        }
        if wantsLiveCounts {
            Task { @MainActor [weak session] in
                while let line = session?.liveCounts {
                    event(line)
                    try? await Task.sleep(for: .seconds(1))
                }
            }
        }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(0.5))
            recordWindow()
            if let fps = text(of: "fps") {
                event("fps at start \(session.showsFPS ? "shown" : "hidden")")
                // As the user would: the menu, then its button, which closes it.
                if (fps == "hide") == session.showsFPS {
                    session.openMenu()
                    try? await Task.sleep(for: .seconds(0.5))
                    session.showFPS(!session.showsFPS)
                    session.closeMenu()
                }
            }
            guard requested("quit") else { return }
            try? await Task.sleep(for: .seconds(text(of: "quit").flatMap(Double.init) ?? 1))
            session.openMenu()
            try? await Task.sleep(for: .seconds(1.5))
            session.quit()
        }
    }

    /// The ping, window-dump and menu requests, which come while the session runs: once a second the files are
    /// looked for.
    @MainActor
    private static func poll(_ session: GameSession) {
        Task { @MainActor [weak session] in
            while let session {
                try? await Task.sleep(for: .seconds(1))
                if requested("ping") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "ping"))
                    let state = switch UIApplication.shared.applicationState {
                    case .active: "active"
                    case .inactive: "inactive"
                    default: "background"
                    }
                    let surfaces = session.surfacePresents
                    event("pong presents \(session.allPresents) scene \(state) surfaces \(surfaces.surfaces) "
                          + "surface frames \(surfaces.frames)")
                }
                if requested("window-dump") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "window-dump"))
                    let files = folder.appending(path: "window-dump-files").path
                    event("window dump \(minato_graphics_window_dump(files))")
                }
                if requested("notification-tap") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "notification-tap"))
                    NotificationHost.shared.tapNewest(package: session.entry.id)
                }
                repostIfRequested()
                if requested("pad") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "pad"))
                    await playVirtualPad(session)
                }
                if requested("warning") {
                    // iOS's memory warning as iOS posts it, so GameModeView's handler and everything after it run.
                    let count = MemoryWarningCheck.count(of: text(of: "warning"))
                    try? FileManager.default.removeItem(at: folder.appending(path: "warning"))
                    for _ in 0..<count {
                        NotificationCenter.default.post(name: UIApplication.didReceiveMemoryWarningNotification,
                                                        object: UIApplication.shared)
                    }
                }
                if requested("menu") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "menu"))
                    session.openMenu()
                    event("menu opened")
                    try? await Task.sleep(for: .seconds(0.5))
                    session.closeMenu()
                }
                if requested("keyboard-views") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "keyboard-views"))
                    let views = keyboardViews()
                    event("keyboard views \(views.isEmpty ? "none" : views.joined(separator: ", ")) "
                        + "focus \(keyboardFocus() ? "yes" : "no")")
                }
                if requested("menu-hold") {
                    try? FileManager.default.removeItem(at: folder.appending(path: "menu-hold"))
                    session.openMenu()
                    event("menu held")
                }
            }
        }
    }

    /// Whether a pad request plays now: with pad-only, the controllers that connect meanwhile reach the guest.
    @MainActor private static var padPlays = false

    /// Whether game mode keeps a controller from the guest (pad-only, outside a pad request).
    @MainActor static var ignoresController: Bool { requested("pad-only") && !padPlays }

    /// The pad request: gamepad-check's steps on a hidden virtual controller, a real GCController to the app.
    @MainActor
    private static func playVirtualPad(_ session: GameSession) async {
        // gamepad-check's order; a touch controller has no home button (its configuration refuses it).
        let buttons = [GCInputButtonA, GCInputButtonB, GCInputButtonX, GCInputButtonY, GCInputLeftShoulder,
                       GCInputRightShoulder, GCInputButtonMenu, GCInputButtonOptions, GCInputButtonHome,
                       GCInputLeftThumbstickButton, GCInputRightThumbstickButton]
        let refused: Set = [GCInputButtonHome]
        for element in buttons where refused.contains(element) { event("virtual pad lacks \(element)") }
        let configuration = GCVirtualController.Configuration()
        configuration.elements = Set(buttons).subtracting(refused).union(
            [GCInputLeftThumbstick, GCInputRightThumbstick, GCInputLeftTrigger, GCInputRightTrigger,
             GCInputDirectionPad])
        configuration.isHidden = true
        let pad = GCVirtualController(configuration: configuration)
        padPlays = true
        let rumble = requested("pad-rumble")
        ControllerHost.fakeHaptics = rumble
        defer {
            padPlays = false
            ControllerHost.fakeHaptics = false
        }
        do {
            try await pad.connect()
        } catch {
            return event("virtual pad failed \(error.localizedDescription)")
        }
        event("virtual pad connected")
        if let gamepad = pad.controller?.extendedGamepad {
            for element in buttons where !refused.contains(element) && gamepad.buttons[element] == nil {
                event("virtual pad lacks \(element)")
            }
        }
        try? await Task.sleep(for: .seconds(1.5))
        for element in buttons where !refused.contains(element) {
            pad.setValue(1, forButtonElement: element)
            try? await Task.sleep(for: .milliseconds(60))
            pad.setValue(0, forButtonElement: element)
            try? await Task.sleep(for: .milliseconds(200))
        }
        // Android's AXIS_X 0.5, Y -1, Z 0.25, RZ -0.5, LTRIGGER 0.5, RTRIGGER 1, HAT_X -1, HAT_Y 1, X 1 with Y -0.5,
        // in GameController's terms (up positive).
        let steps: [(String, CGPoint?, CGFloat)] = [
            (GCInputLeftThumbstick, CGPoint(x: 0.5, y: 0), 0), (GCInputLeftThumbstick, CGPoint(x: 0, y: 1), 0),
            (GCInputRightThumbstick, CGPoint(x: 0.25, y: 0), 0), (GCInputRightThumbstick, CGPoint(x: 0, y: 0.5), 0),
            (GCInputLeftTrigger, nil, 0.5), (GCInputRightTrigger, nil, 1),
            (GCInputDirectionPad, CGPoint(x: -1, y: 0), 0), (GCInputDirectionPad, CGPoint(x: 0, y: -1), 0),
            (GCInputLeftThumbstick, CGPoint(x: 1, y: 0.5), 0),
        ]
        for (element, position, value) in steps {
            if let position {
                pad.setPosition(position, forDirectionPadElement: element)
                try? await Task.sleep(for: .milliseconds(150))
                pad.setPosition(.zero, forDirectionPadElement: element)
            } else {
                pad.setValue(value, forButtonElement: element)
                try? await Task.sleep(for: .milliseconds(150))
                pad.setValue(0, forButtonElement: element)
            }
            try? await Task.sleep(for: .milliseconds(150))
        }
        if rumble, let controller = pad.controller, let id = session.controllers.deviceID(of: controller) {
            await playRumble(session.controllers, id)
        }
        pad.disconnect()
        event("virtual pad done")
    }

    /// pad-rumble's vibrations, as an app's InputDevice vibrator asks them through the runtime.
    @MainActor
    private static func playRumble(_ host: ControllerHost, _ id: Int32) async {
        event("virtual pad vibrators \(host.vibratorIDs(of: id).map(String.init).joined(separator: ","))")
        guard let shot = PadVibration(durations: [300], amplitudes: [255], repeatIndex: -1, token: 1),
              let wave = PadVibration(durations: [100, 100, 100], amplitudes: [255, 0, 128], repeatIndex: 1,
                                      token: 2)
        else { return }
        host.vibrate(id, shot)
        try? await Task.sleep(for: .milliseconds(500))
        host.vibrate(id, wave)
        try? await Task.sleep(for: .milliseconds(650))
        host.cancelVibration(id, token: 2)
    }

    /// Back from the background with the menu over the app: Continue, as the user would.
    @MainActor
    static func returned(to session: GameSession) {
        guard requested("continue") else { return }
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(text(of: "continue").flatMap(Double.init) ?? 1))
            guard session.menuIsOpen else { return }
            event("menu continued")
            session.closeMenu()
        }
    }

    /// Where each window's fake presents started counting.
    private static let presentsStart = Mutex<[UInt64: Double]>([:])

    /// The presents of `window` so far when the script asks for a rate: that rate since the first look.
    static func presents(_ window: UInt64) -> UInt64 {
        guard window != 0, let rate = text(of: "fps").flatMap(Double.init) else { return 0 }
        let now = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9
        let start = presentsStart.withLock { starts in
            if let start = starts[window] { return start }
            starts[window] = now
            return now
        }
        return UInt64((now - start) * rate)
    }

    /// A 440 Hz tone at 44.1 kHz, so the mixer converts it to the hardware's rate, in a LOW_LATENCY stream.
    @MainActor
    private static func playTone(_ audio: AudioHost, seconds: Double) {
        let tone = ToneSource(sampleRate: 44_100, frequency: 440)
        // The runtime's handles are at least 64, a generation above the slot (runtime/src/audio.cpp): 1 is none.
        let id: UInt64 = 1
        guard let (stream, hardware) = audio.open(stream: id, sampleRate: 44_100, channels: 2, mode: .lowLatency,
                                                  source: tone)
        else { return event("audio tone failed") }
        event("audio tone opened \(id) rate \(Int(hardware.sampleRate)) burst \(hardware.burstFrames)")
        Task { @MainActor in
            try? await Task.sleep(for: .seconds(seconds))
            audio.close(id)
            event("audio tone frames \(tone.frames.load(ordering: .relaxed)) expected \(Int(44_100 * seconds)) xruns \(stream.xruns)")
        }
    }

    /// What the audio host did, with the hardware after it: rate, IO buffer in ms, burst in frames.
    static func audio(_ action: AudioOutput.Action, hardware: AudioHardware) {
        event("audio \(action) rate \(Int(hardware.sampleRate)) ioBuffer "
            + String(format: "%.2f", hardware.ioBufferDuration * 1000) + " burst \(hardware.burstFrames)")
    }

    /// A motion event that reached the sink: its action, its pointers' IDs and its history's rows.
    /// A motion event the input channel was given, and how many it did not take so far; then each pointer's
    /// pressure and touch major in pixels.
    static func motion(_ motion: MotionEvent, channel: UInt64, failedPosts: Int) {
        let pointers = motion.pointers.map { String(format: "%.2f/%.0f", $0.pressure, $0.touchMajor) }.joined(separator: ",")
        event("motion \(motion.action) ids \(motion.pointers.map { String($0.id) }.joined(separator: ",")) history \(motion.history.count)"
              + " channel \(channel) failed \(failedPosts) pressure/major \(pointers)")
    }

    /// ADR-0036's guess that `UITouch.timestamp` counts on CLOCK_UPTIME_RAW, the guest's CLOCK_MONOTONIC:
    /// a new touch's time before now on that clock and on CLOCK_MONOTONIC_RAW, which also counts sleep, in
    /// ms. Once the machine has slept, only the uptime clock's gap is small.
    static func touchClock(_ timestamp: TimeInterval) {
        let uptime = Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)) / 1e9
        let monotonic = Double(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)) / 1e9
        event(String(format: "touch clock uptime %.3f monotonic %.3f", (uptime - timestamp) * 1000,
                     (monotonic - timestamp) * 1000))
    }

    @MainActor private static var sceneObservers: [NSObjectProtocol] = []

    /// The scene's changes of state as UIKit posts them, for the time from the focus's loss to the background
    /// (ADR-0036 a): a frame that commits after the background waits at the gate until the foreground.
    @MainActor
    static func observeScene() {
        guard isOn, sceneObservers.isEmpty else { return }
        let names: [(Notification.Name, String)] = [
            (UIScene.willDeactivateNotification, "willDeactivate"),
            (UIScene.didEnterBackgroundNotification, "didEnterBackground"),
            (UIScene.willEnterForegroundNotification, "willEnterForeground"),
            (UIScene.didActivateNotification, "didActivate"),
        ]
        sceneObservers = names.map { name, text in
            NotificationCenter.default.addObserver(forName: name, object: nil, queue: nil) { _ in event("scene \(text)") }
        }
    }

    /// The wait for the guest's answer to `callback`, begun at `start` on CLOCK_UPTIME_RAW, ended with
    /// `apkrt_session_wait`'s `result`: whether it was answered, and how long it took in ms.
    static func answer(_ callback: Lifecycle.Callback, result: Int32, since start: UInt64) {
        answer(callback, result: result, seconds: Double(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start) / 1e9)
    }

    /// The same for a wait of `seconds`, which the bridge ran itself at the background.
    static func answer(_ callback: Lifecycle.Callback, result: Int32, seconds: Double) {
        let ms = seconds * 1000
        let outcome = switch result {
        case 1: "answered"
        case 0: "timedOut"
        default: "broken"
        }
        event("answer \(callback) \(outcome) " + String(format: "%.0f", ms))
    }

    /// 120 intervals between ticks of the frame clock, in ms: smallest, median and largest, the period
    /// the last tick had, how many were late, longer than 1.5 periods, and whether they came on the main thread.
    static func frames(_ intervals: [Int64], period: Int64, onMain: Bool) -> String {
        let sorted = intervals.sorted()
        let late = intervals.count { $0 * 2 > period * 3 }
        func ms(_ ns: Int64) -> String { String(format: "%.2f", Double(ns) / 1e6) }
        return "frames \(intervals.count) interval \(ms(sorted.first ?? 0))/\(ms(sorted[sorted.count / 2]))/\(ms(sorted.last ?? 0)) "
            + "period \(ms(period)) late \(late) main \(onMain)"
    }

    /// The restart failed: whether the fallback's alert comes up, with its title, and with the request
    /// "confirm" its OK.
    @MainActor
    static func restartFailed() {
        guard isOn else { return }
        Task { @MainActor in
            var title: String?
            for _ in 0..<50 where title == nil {
                try? await Task.sleep(for: .seconds(0.1))
                title = alertTitle()
            }
            event(title.map { "fallback shown \($0)" } ?? "fallback not shown, on top: \(topController())")
            guard requested("confirm") else { return }
            try? await Task.sleep(for: .seconds(text(of: "confirm").flatMap(Double.init) ?? 1))
            event("fallback confirmed")
            _exit(0)
        }
    }

    /// The title of the alert on top of the window, if one is up.
    @MainActor
    private static func alertTitle() -> String? {
        // Not the menu's alert, which is still on top while it goes away after Quit.
        guard let alert = topmost() as? UIAlertController, alert.preferredStyle == .alert,
              !alert.isBeingDismissed else { return nil }
        return alert.title
    }

    @MainActor
    private static func topController() -> String {
        topmost().map { String(describing: type(of: $0)) } ?? "nothing"
    }

    /// The view controller on top of the key window; UpdateCheck reads alerts through it too.
    @MainActor
    static func topmost() -> UIViewController? {
        guard let scene = UIApplication.shared.connectedScenes.first as? UIWindowScene,
              let window = scene.windows.first(where: \.isKeyWindow) ?? scene.windows.first
        else { return nil }
        var controller = window.rootViewController
        while let presented = controller?.presentedViewController { controller = presented }
        return controller
    }

    /// The layer's size in pixels and whether it covers the window, the screen's, the orientation, and
    /// what the window asks of the system: status bar, home indicator, and the edges that defer gestures.
    @MainActor
    private static func recordWindow() {
        guard let scene = UIApplication.shared.connectedScenes.first as? UIWindowScene,
              let window = scene.windows.first(where: \.isKeyWindow) ?? scene.windows.first,
              let root = window.rootViewController
        else { return event("window none") }
        let host = metalLayerView(in: window)
        let pixels = host.map { "\(Int($0.bounds.width * $0.layer.contentsScale))x\(Int($0.bounds.height * $0.layer.contentsScale))" } ?? "none"
        let covers = host.map { $0.convert($0.bounds, to: window) == window.bounds } ?? false
        let screen = scene.screen
        let edges = deciding(root) { $0.childForScreenEdgesDeferringSystemGestures }.preferredScreenEdgesDeferringSystemGestures
        let homeIndicator = deciding(root) { $0.childForHomeIndicatorAutoHidden }.prefersHomeIndicatorAutoHidden
        event("window layer \(pixels) covers \(covers) screen \(Int(screen.nativeBounds.width))x\(Int(screen.nativeBounds.height)) "
            + "scale \(host?.layer.contentsScale ?? 0)/\(screen.nativeScale) orientation \(scene.effectiveGeometry.interfaceOrientation.rawValue) "
            + "statusBarHidden \(scene.statusBarManager?.isStatusBarHidden ?? false) homeIndicatorHidden \(homeIndicator) "
            + "deferredEdges \(edges.rawValue)")
    }

    /// The keyboard bar's views on screen in the app's windows, "<class> <x>,<y> <width>x<height>" in screen points:
    /// a visible KeyboardBarView (its own glass and keys go with it) and any other visible glass.
    @MainActor
    private static func keyboardViews() -> [String] {
        var found: [String] = []
        func visit(_ view: UIView, in window: UIWindow) {
            guard !view.isHidden, view.alpha > 0.01 else { return }
            let bar = view is KeyboardBarView
            if bar || view is UIVisualEffectView {
                let frame = window.convert(view.convert(view.bounds, to: window), to: window.screen.coordinateSpace)
                if !frame.isEmpty, frame.intersects(window.screen.bounds) {
                    found.append("\(type(of: view)) \(Int(frame.minX)),\(Int(frame.minY)) "
                        + "\(Int(frame.width))x\(Int(frame.height))")
                    if bar { return }
                }
            }
            for subview in view.subviews { visit(subview, in: window) }
        }
        for case let scene as UIWindowScene in UIApplication.shared.connectedScenes {
            for window in scene.windows where !window.isHidden && window.alpha > 0.01 { visit(window, in: window) }
        }
        return found
    }

    /// Whether a session's text view (SoftKeyboardView) is the first responder, which holds UIKit's keyboard.
    @MainActor
    private static func keyboardFocus() -> Bool {
        func holds(_ view: UIView) -> Bool {
            if view is SoftKeyboardView, view.isFirstResponder { return true }
            return view.subviews.contains(where: holds)
        }
        return UIApplication.shared.connectedScenes.contains { scene in
            (scene as? UIWindowScene)?.windows.contains(where: holds) ?? false
        }
    }

    /// The view controller UIKit asks, following the children a controller hands the question to.
    @MainActor
    private static func deciding(_ controller: UIViewController, child: (UIViewController) -> UIViewController?) -> UIViewController {
        var current = controller
        while let next = child(current), next !== current { current = next }
        return current
    }

    @MainActor
    private static func metalLayerView(in view: UIView) -> UIView? {
        if view.layer is CAMetalLayer { return view }
        for subview in view.subviews {
            if let found = metalLayerView(in: subview) { return found }
        }
        return nil
    }
}

/// session-check's test tone, a render source that never runs dry. Its phase is only touched on the
/// real-time thread.
private final class ToneSource: AudioRenderSource, @unchecked Sendable {
    let frames = Atomic<Int>(0)
    private let step: Double
    private var phase = 0.0

    init(sampleRate: Double, frequency: Double) {
        step = 2 * .pi * frequency / sampleRate
    }

    func read(into buffer: UnsafeMutablePointer<Float>, frames count: Int, channels: Int, hostTime: UInt64) -> Int {
        for frame in 0..<count {
            let value = Float(sin(phase)) * 0.2
            for channel in 0..<channels { buffer[frame * channels + channel] = value }
            phase += step
            if phase >= 2 * .pi { phase -= 2 * .pi }
        }
        frames.add(count, ordering: .relaxed)
        return count
    }
}
#endif

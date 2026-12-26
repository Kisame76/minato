import APKKit
import Foundation

/// The app report of Report a Problem (ADR-0070, parts 2 and 3): plain text about Minato, the iPhone and
/// the app, its status and compatibility issues in Get Info's words, how its last session ended and that session's
/// kept log, and the URL of the issue form `app-report.yml` with the fields it can fill. The report itself goes by
/// the clipboard, as a URL holds only a few KB, and the form's source stays the user's. Nothing names a path.
///
/// The user's rule: by default the report names the engine, the SDK levels, Minato's version, the reason and counts,
/// not the app. Its name, package, version and libraries come only with `namesApp`, and the last session's log only
/// with `includesLog`, which cuts the app's names to "<app>" unless `namesApp` is on too. A library's file name can
/// name the app or its maker, so without `namesApp` only the fixed file names that engines and runtimes ship
/// (engineLibraries: never a prefix, since an emulator's core or a Cocos game's code often carries the app's own name)
/// and the platform's public ones keep their names; every other is "<library>".
/// The symbol the converter names for a refused site is "<symbol>" the same way.
/// Both are the user's own choices in the sheet, which shows the exact text. The URL never carries the app: opening
/// the form sends it.
public struct AppReport: Sendable, Equatable, Identifiable {
    /// The repository's owner and name on GitHub, written only here: the form's URL is made from it, and
    /// AppReportTests checks that the links of README, CONTRIBUTING, SECURITY and .github/ name the same one.
    public static let repository = "Kisame76/minato"
    public static let form = "https://github.com/\(repository)/issues/new"

    /// Options of the form's "What happens".
    public enum What: String, Sendable, CaseIterable {
        case incompatible = "The import fails or the app shows as incompatible"
        case doesNotStart = "It does not start"
        case crashes = "It crashes"
    }

    /// Options of the form's "File format".
    public enum Format: String, Sendable, CaseIterable {
        case apk = ".apk"
        case apks = ".apks"
        case xapk = ".xapk"
        case apkm = ".apkm"
        case splitAPKs = "Split APKs (base.apk and split_*.apk)"
        case aab = ".aab"
        case withOBBs = "With OBB files"
    }

    public struct Device: Sendable, Equatable {
        /// MinatoVersion's text.
        public var minato: String
        /// The model identifier, hw.machine: "iPhone16,2".
        public var model: String
        public var ios: String
        /// Whether this install's signature carries the increased memory limit; nil where no profile says it (the
        /// Simulator).
        public var increasedMemoryLimit: Bool?

        public init(minato: String, model: String, ios: String, increasedMemoryLimit: Bool? = nil) {
            self.minato = minato
            self.model = model
            self.ios = ios
            self.increasedMemoryLimit = increasedMemoryLimit
        }
    }

    /// How the app's last session ended.
    public enum Ending: Sendable, Equatable {
        /// Linux's signal number, with its name.
        case signal(Int32, name: String?)
        case startFailed(String)
        case endedByIOS
        case exitStatus(Int32)
        /// The app closed itself this many seconds after it opened, as Get Info's footer says (ClosedItselfStore).
        case closedItself(seconds: Int)
    }

    public var entry: LibraryEntry
    public var device: Device
    /// Get Info's status line.
    public var status: String
    /// Every compatibility issue in Get Info's words.
    public var issues: [String]
    public var ending: Ending?
    /// Why the last session stopped, where the runtime named it (StopReason).
    public var stopReason: StopReason?
    /// The kept lines of the last session's guest log.
    public var log: String?
    /// The runtime's record of the end: its cause, registers and frames (LastSessionNotice.record).
    public var record: [String]
    /// The user's choice to name the app: its name, package, version and libraries in the text (never in the URL).
    public var namesApp = false
    /// The platform's public libraries (the runtime's public.libraries.txt): Android's, never the app's, so they keep
    /// their names.
    public var platformLibraries: Set<String>
    /// The user's choice to add the last session's log.
    public var includesLog = false

    public init(entry: LibraryEntry, device: Device, status: String, issues: [String], ending: Ending?,
                log: String?, record: [String] = [], platformLibraries: Set<String> = [],
                stopReason: StopReason? = nil) {
        self.stopReason = stopReason
        self.platformLibraries = platformLibraries
        self.entry = entry
        self.device = device
        self.status = status
        self.issues = issues
        self.ending = ending
        self.log = log
        self.record = record
    }

    public var id: String { entry.id }

    public var what: What? {
        switch entry.state {
        case .incompatible, .needsSplits, .invalid: return .incompatible
        case .ready: break
        }
        switch ending {
        case .signal: return .crashes
        case .startFailed: return .doesNotStart
        case .endedByIOS, .exitStatus, .closedItself, nil: return stopReason == nil ? nil : .crashes
        }
    }

    /// A container by its kind, else OBBs, else a split set, else one APK; nil for a file that was no APK.
    public var format: Format? {
        switch (entry.source.fileName as NSString).pathExtension.lowercased() {
        case "apks": return .apks
        case "xapk": return .xapk
        case "apkm": return .apkm
        case "aab": return .aab
        case let kind:
            if !entry.obbs.isEmpty { return .withOBBs }
            if !entry.splits.isEmpty { return .splitAPKs }
            return entry.base != nil || kind == "apk" ? .apk : nil
        }
    }

    private var app: String { entry.report?.label ?? entry.displayName }

    /// What the app is known by, longest first: cut to "<app>" from every part the report did not get by choice.
    private var names: [String] {
        let all = [entry.id, package, entry.report?.label, entry.displayName, entry.source.fileName,
                   entry.base?.fileName]
        return Array(Set(all.compactMap { $0 }.filter { $0.count > 1 })).sorted { $0.count > $1.count }
    }

    /// The platform's public libraries from the runtime's public.libraries.txt, as the import reads them.
    public static func platformLibraries(from text: String) -> Set<String> {
        NativeFindings.publicLibraries(from: text)
    }

    /// The library files an engine or runtime ships under a fixed name, the same in every app made with it, so they
    /// tell the engine and nothing of the app (APKAnalyzer's engine detection reads them). Exact names only: the
    /// detection's prefixes (libcocos*, libpython3*, libnet-*, the emulator cores) also match files named after the
    /// app, which are cut.
    static let engineLibraries: Set<String> = [
        "libil2cpp.so", "libunity.so", "libmonobdwgc-2.0.so", "libmono.so", "libUE4.so", "libUnreal.so",
        "libgodot_android.so", "libgdx.so", "libyoyo.so", "libflutter.so", "libreactnativejni.so", "libmonodroid.so",
        "libxamarin-app.so", "libmonosgen-2.0.so", "libcoreclr.so", "libSDL2.so", "libSDL3.so", "libpybundle.so",
        "libcocos2dcpp.so", "libcocos2djs.so", "libcocos2dlua.so", "libluajit.so",
    ]

    /// Whether the library file `name` keeps its name without the user's choice: an engine's or the platform's.
    private func keepsName(_ name: String) -> Bool {
        platformLibraries.contains(name) || Self.engineLibraries.contains(name)
    }

    /// `text` with the app's names and its own libraries' names cut, unless the user chose to name the app.
    private func cut(_ text: String) -> String {
        guard !namesApp else { return text }
        var named = names.reduce(text) { $0.replacingOccurrences(of: $1, with: "<app>") }
        // The converter names the symbol that holds a site, " in name+0x1c (.text)": the offset and the section stay.
        named = named.replacingOccurrences(of: #" in \S+\+(0x[0-9a-f]+)"#, with: " in <symbol>+$1",
                                           options: .regularExpression)
        guard let files = try? NSRegularExpression(pattern: #"\blib[A-Za-z0-9_+\-.]*?\.so\b"#) else { return named }
        var result = named
        for match in files.matches(in: named, range: NSRange(named.startIndex..., in: named)).reversed() {
            guard let range = Range(match.range, in: result), !keepsName(String(result[range])) else { continue }
            result.replaceSubrange(range, with: "<library>")
        }
        return result
    }

    /// A library as System.loadLibrary or the manifest names it ("unity" for libunity.so), cut as `cut` cuts files.
    private func shown(library name: String) -> String {
        namesApp || keepsName("lib\(name).so") ? name : "<library>"
    }

    private var package: String? { entry.id.hasPrefix("file:") ? nil : entry.id }

    private var version: String? {
        guard let report = entry.report else { return nil }
        guard let name = report.versionName, !name.isEmpty else { return "\(report.versionCode)" }
        return name
    }

    private var endingLine: String? {
        switch ending {
        case .signal(let number, let name): "it ended with signal \(number)" + (name.map { " (\($0))" } ?? "")
        case .startFailed(let reason): "it could not start: \(reason)"
        case .endedByIOS: "iOS ended it, maybe because it used too much memory"
        case .exitStatus(let status): "it ended with status \(status)"
        case .closedItself(let seconds): "it closed itself \(seconds) second\(seconds == 1 ? "" : "s") after it opened"
        case nil: nil
        }
    }

    private var stopReasonLine: String? {
        switch stopReason {
        case .secondProcess: "it tried to start a second process, which iOS does not allow"
        case .addressSpace:
            "it probably needed more address space than iOS gives this install"
                + (device.increasedMemoryLimit.map { " (\($0 ? "with" : "no") increased memory limit)" } ?? "")
        case nil: nil
        }
    }

    /// Everything but the log, which the sheet shows under its own heading.
    public var summary: String {
        var lines = ["Minato: \(device.minato)", "iPhone: \(device.model), iOS \(device.ios)", ""]
        if namesApp {
            lines.append("App: \(app)")
            if let package { lines.append("Package: \(package)") }
        }
        if let report = entry.report {
            let code = "\(report.versionCode)"
            if namesApp { lines.append("Version: " + (version == code ? code : "\(version ?? "") (\(code))")) }
            lines.append("SDK: min \(report.minSdk), target \(report.targetSdk)")
            lines.append("ABIs: \(report.abis.isEmpty ? "none" : report.abis.joined(separator: ", "))")
            switch report.runtime {
            case .nativeActivity(let library):
                lines.append("Runtime: NativeActivity (\(shown(library: library)))"
                    + (report.startsOnJavaPath ? " with Java" : ""))
            case .art: lines.append("Runtime: ART (Java and Kotlin)")
            }
            if let engine = report.engine { lines.append("Engine: \(engine)") }
            if let libraries = report.javaLibraries, !libraries.isEmpty {
                lines.append("Java loads: " + libraries.map(shown(library:)).joined(separator: ", "))
            }
        }
        if let format { lines.append("Format: \(format.rawValue)") }
        lines.append("Status: \(cut(status))")
        if !issues.isEmpty {
            // Get Info's word for the list (its Compatibility section): its points may block, degrade or only inform,
            // and the status line above says which it is.
            lines.append("Compatibility:")
            lines += issues.map { "- " + cut($0).replacingOccurrences(of: "\n", with: "\n  ") }
        }
        if let endingLine {
            lines.append("Last session: \(cut(endingLine))")
            lines += record.map { "  " + cut($0) }
        }
        if let stopReasonLine { lines.append("Stop reason: \(stopReasonLine)") }
        return lines.joined(separator: "\n") + "\n"
    }

    /// The log as the report carries it: none without the user's choice, else with the app's names cut unless the
    /// user named the app.
    public var shownLog: String? { includesLog ? log.map(cut) : nil }

    public var text: String { Self.text(summary: summary, log: shownLog) }

    /// The report from its two parts, as the user may have edited them.
    public static func text(summary: String, log: String?) -> String {
        guard let log, !log.isEmpty else { return summary }
        return summary + "\nLog of the last session\n" + log + (log.hasSuffix("\n") ? "" : "\n")
    }

    /// The form with minato, device and ios, and what, format and details where known: never the app's name, package
    /// or version, whatever the user chose for the text, as opening the form sends its URL before the user sends
    /// anything; those fields stay the user's to fill.
    public var url: URL {
        var fields: [(String, String)] = [("template", "app-report.yml")]
        fields += [("minato", device.minato), ("device", device.model), ("ios", device.ios)]
        if let what { fields.append(("what", what.rawValue)) }
        if let format { fields.append(("format", format.rawValue)) }
        var named = self
        named.namesApp = false
        let details = ["Minato shows: \(named.cut(status))", endingLine.map { "Last session: \(named.cut($0))" },
                       stopReasonLine.map { "Stop reason: \($0)" }]
            .compactMap { $0 }
        fields.append(("details", details.joined(separator: "\n")))
        let query = fields.map { "\(Self.encoded($0.0))=\(Self.encoded($0.1))" }.joined(separator: "&")
        return URL(string: "\(Self.form)?\(query)")!
    }

    /// Everything but ASCII letters, digits and -._~ percent-encoded, so that "+" stays a plus and "&" no field's end.
    private static func encoded(_ value: String) -> String {
        value.addingPercentEncoding(withAllowedCharacters: unreserved) ?? ""
    }

    private static let unreserved = CharacterSet(
        charactersIn: "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~")
}

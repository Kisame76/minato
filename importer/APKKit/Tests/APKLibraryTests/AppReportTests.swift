import APKKit
import APKTestSupport
import Foundation
import Testing

@testable import APKLibrary

/// ADR-0070, part 4: the app report's text and the issue form's URL from fixed entries, every prefilled
/// dropdown value one of the options .github/ISSUE_TEMPLATE/app-report.yml lists, and MinatoVersion's two forms.
@Suite("App report")
struct AppReportTests {
    typealias Sandbox = LibraryTests.Sandbox

    let device = AppReport.Device(minato: "1.0.0 (Beta 1)", model: "iPhone16,2", ios: "27.2")

    /// An app imported from one APK.
    private func entry(_ sandbox: Sandbox, label: String = "Sample Game") async throws -> LibraryEntry {
        let library = try Library(paths: sandbox.paths)
        _ = try await library.importFile(sandbox.file(SampleAPK.make(package: "org.example.game", versionCode: 7,
                                                                     label: label), named: "game.apk"))
        return try #require(await library.entries.first)
    }

    /// The dropdown's options in the issue form, by the field's id.
    private func options(of id: String) throws -> [String] {
        let root = URL(filePath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        let form = try String(contentsOf: root.appending(path: ".github/ISSUE_TEMPLATE/app-report.yml"),
                              encoding: .utf8)
        let lines = form.split(separator: "\n", omittingEmptySubsequences: false).map(String.init)
        let start = try #require(lines.firstIndex { $0.trimmingCharacters(in: .whitespaces) == "id: \(id)" })
        var options: [String] = []
        var inOptions = false
        for line in lines[(start + 1)...] {
            let trimmed = line.trimmingCharacters(in: .whitespaces)
            if trimmed.hasPrefix("- type:") { break }
            if trimmed == "options:" { inOptions = true; continue }
            if inOptions, trimmed.hasPrefix("- ") { options.append(String(trimmed.dropFirst(2))) }
            else if inOptions { inOptions = false }
        }
        return options
    }

    private func fields(_ url: URL) throws -> [String: String] {
        let components = try #require(URLComponents(url: url, resolvingAgainstBaseURL: false))
        return Dictionary((components.queryItems ?? []).map { ($0.name, $0.value ?? "") }) { first, _ in first }
    }

    @Test func minatoVersionHasABetaFormAndADevelopersForm() {
        #expect(MinatoVersion(short: "1.0.0", build: "7", label: "Beta 1").text == "1.0.0 (Beta 1)")
        #expect(MinatoVersion(short: "1.0.0", build: "7", label: "").text == "1.0.0 (build 7)")
        #expect(MinatoVersion(short: "1.0.0", build: "7", label: nil).text == "1.0.0 (build 7)")
        let info: [String: Any] = ["CFBundleShortVersionString": "1.2.0", "CFBundleVersion": "12",
                                   "MinatoReleaseLabel": "Beta 3"]
        #expect(MinatoVersion(info: info).text == "1.2.0 (Beta 3)")
        #expect(MinatoVersion(info: nil).text == "? (build ?)")
    }

    @Test func everyPrefilledValueIsAnOptionOfTheForm() throws {
        let what = try options(of: "what")
        let format = try options(of: "format")
        #expect(!what.isEmpty && !format.isEmpty)
        for value in AppReport.What.allCases { #expect(what.contains(value.rawValue), "\(value.rawValue)") }
        for value in AppReport.Format.allCases { #expect(format.contains(value.rawValue), "\(value.rawValue)") }
    }

    /// The user's rule: by default a report names the engine, the SDK levels, Minato's version, the reason and counts,
    /// not the app, and no URL ever carries the app (the form opens before the user sends anything).
    @Test func byDefaultNeitherTheTextNorTheURLNamesTheApp() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox, label: "Holiday Photos")
        let report = AppReport(entry: entry, device: device, status: "Ready, without libfoo.so",
                               issues: ["Holiday Photos's org.example.game data: libfoo.so will not load"],
                               ending: .startFailed("org.example.game could not open game.apk"),
                               log: "I/tag: /data/data/org.example.game/files for Holiday Photos\n",
                               record: ["#0 libc.so+0x68f0c in org.example.game"])
        let url = report.url.absoluteString.removingPercentEncoding ?? ""
        for text in [report.text, url] {
            for name in ["Holiday Photos", "org.example.game", "game.apk", "Version: 7"] {
                #expect(!text.contains(name), "\(name) in \(text)")
            }
        }
        for part in ["Minato: 1.0.0 (Beta 1)", "SDK: min ", "ABIs: arm64-v8a", "Status: Ready, without <library>",
                     "<library> will not load", "Last session: it could not start"] {
            #expect(report.text.contains(part), "\(part)")
        }
        #expect(!report.text.contains("Log of the last session"), "the log only by the user's choice")
        let fields = try fields(report.url)
        #expect(fields["app"] == nil && fields["package"] == nil && fields["version"] == nil)
    }

    /// Naming the app, and adding the last session's log, are the user's own choices; the log without that choice
    /// has the app's names cut; the URL names the app in no case.
    @Test func theAppsNameAndTheLogComeOnlyByTheUsersChoice() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox, label: "Holiday Photos")
        var report = AppReport(entry: entry, device: device, status: "Ready", issues: [], ending: nil,
                               log: "I/tag: /data/data/org.example.game/files for Holiday Photos\n")
        report.includesLog = true
        #expect(report.text.contains("Log of the last session\nI/tag: /data/data/<app>/files for <app>\n"))
        report.namesApp = true
        for part in ["App: Holiday Photos", "Package: org.example.game", "Version: 7.0 (7)",
                     "I/tag: /data/data/org.example.game/files for Holiday Photos"] {
            #expect(report.text.contains(part), "\(part)")
        }
        let url = report.url.absoluteString.removingPercentEncoding ?? ""
        #expect(!url.contains("Holiday Photos") && !url.contains("org.example.game"))
    }

    /// A library's file name can name the app or its maker, so by default only the libraries the importer's engine
    /// detection names an engine by, and the platform's public ones, keep their names; every other is "<library>".
    /// The user's choice to name the app brings every name back, in the text only.
    @Test func onlyEngineAndPlatformLibrariesKeepTheirNamesUnlessTheAppIsNamed() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        var entry = try await entry(sandbox)
        entry.report?.javaLibraries = ["unity", "holidaygame"]
        var report = AppReport(entry: entry, device: device, status: "Ready, without libholidaygame.so",
                               issues: ["libholidaygame.so needs libunity.so and libc.so"],
                               ending: .startFailed("libholidaygame.so is missing"),
                               log: "I/tag: dlopen libholidaygame.so and libSDL2.so\n",
                               record: ["#0 libholidaygame.so+0x10", "#1 libc.so+0x20"],
                               platformLibraries: ["libc.so"])
        report.includesLog = true
        let text = report.text
        let url = report.url.absoluteString.removingPercentEncoding ?? ""
        #expect(!text.contains("holidaygame") && !url.contains("holidaygame"))
        for part in ["Java loads: unity, <library>", "Status: Ready, without <library>",
                     "- <library> needs libunity.so and libc.so", "it could not start: <library> is missing",
                     "#0 <library>+0x10", "#1 libc.so+0x20", "I/tag: dlopen <library> and libSDL2.so"] {
            #expect(text.contains(part), "\(part)")
        }
        report.namesApp = true
        for part in ["Java loads: unity, holidaygame", "- libholidaygame.so needs libunity.so and libc.so",
                     "#0 libholidaygame.so+0x10", "I/tag: dlopen libholidaygame.so and libSDL2.so"] {
            #expect(report.text.contains(part), "\(part)")
        }
        #expect(!(report.url.absoluteString.removingPercentEncoding ?? "").contains("holidaygame"))
    }

    /// The converter's refusal names the symbol that holds a site ("in name+0x10 (.text)") when the library has a
    /// symbol table, and a symbol can name the app, its maker or its classes. Without the user's choice to name the
    /// app the report keeps the offset and the section and cuts the symbol; the counts, the address and the word stay.
    @Test func aSymbolInARefusalIsCutUnlessTheAppIsNamed() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        let refusal = "incompatible: x18 at 0x42380 in _ZN7Holiday5Photo4drawEv+0x1c (.text) cannot run on iOS: "
            + "x18 is read [word 0xd53b4112, mrs]; of the 1: 0 defined in their loop, .symtab; "
            + "x18 cannot run on iOS in 2 places: 2 where x18 is read (0x1000 in sub_a+0x4 (.text) and "
            + "0x1010 in other-name+0x8)"
        var report = AppReport(entry: entry, device: device, status: "Incompatible", issues: [refusal],
                               ending: nil, log: nil)
        let text = report.text
        #expect(!text.contains("Holiday") && !text.contains("sub_a") && !text.contains("other-name"))
        for part in ["x18 at 0x42380 in <symbol>+0x1c (.text) cannot run on iOS", "[word 0xd53b4112, mrs]",
                     "0x1000 in <symbol>+0x4 (.text) and 0x1010 in <symbol>+0x8", ".symtab"] {
            #expect(text.contains(part), "\(part)")
        }
        report.namesApp = true
        #expect(report.text.contains("in _ZN7Holiday5Photo4drawEv+0x1c (.text)"))
        #expect(!(report.url.absoluteString.removingPercentEncoding ?? "").contains("Holiday"))
    }

    /// An engine's or emulator's library can carry the app's own name (an emulator app ships its core as
    /// libppsspp_jni.so, a Cocos game its code as libcocos<game>.so): only the fixed file names the engines ship keep
    /// theirs without the user's choice, never a name that merely starts like one.
    @Test func aLibraryThatOnlyStartsLikeAnEnginesKeepsNoPartOfItsName() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        let issues = ["libppsspp_jni.so calls 19 functions that Minato does not have yet",
                      "libcocosholidaygame.so will not load", "libpython3holiday.so cannot be read",
                      "libnet-holiday.so needs libcoreclr.so", "libgodot_android.so calls 2 functions",
                      "libcocosholidaygame.so: x18 at 0x10 in HolidayDraw+0x8 (.text) cannot run on iOS"]
        var report = AppReport(entry: entry, device: device, status: "Ready", issues: issues,
                               ending: .startFailed("libppsspp_jni.so is missing"), log: nil)
        let text = report.text
        let url = report.url.absoluteString.removingPercentEncoding ?? ""
        for name in ["ppsspp", "holiday", "Holiday", "cocosholiday"] {
            #expect(!text.contains(name) && !url.contains(name), "\(name)")
        }
        for part in ["- <library> calls 19 functions", "- <library> will not load", "- <library> cannot be read",
                     "- <library> needs libcoreclr.so", "- libgodot_android.so calls 2 functions",
                     "it could not start: <library> is missing",
                     "- <library>: x18 at 0x10 in <symbol>+0x8 (.text) cannot run on iOS"] {
            #expect(text.contains(part), "\(part)")
        }
        report.namesApp = true
        for part in ["- libppsspp_jni.so calls 19", "- libcocosholidaygame.so will not load",
                     "- libpython3holiday.so cannot be read", "- libnet-holiday.so needs libcoreclr.so",
                     "- libcocosholidaygame.so: x18 at 0x10 in HolidayDraw+0x8 (.text)"] {
            #expect(report.text.contains(part), "\(part)")
        }
        #expect(!(report.url.absoluteString.removingPercentEncoding ?? "").contains("ppsspp"))
    }

    /// Every name the report keeps is an engine's or runtime's own file: the importer's detection names an engine by
    /// it alone, or it is a part of an engine that the detection reads with another (Unity's Mono, Kivy's bundle).
    @Test func everyKeptLibraryNameIsAnEnginesOwnFile() {
        let parts: Set<String> = ["libmonobdwgc-2.0.so", "libmono.so", "libpybundle.so"]
        for name in AppReport.engineLibraries.subtracting(parts) {
            #expect(APKAnalyzer.engine(ofLibrary: name) != nil, "\(name)")
        }
        #expect(parts.isSubset(of: AppReport.engineLibraries))
    }

    @Test func theTextHoldsTheAppTheIPhoneTheStatusTheEndAndTheLog() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        var report = AppReport(entry: entry, device: device, status: "Ready, without libfoo.so",
                                issues: ["libfoo.so will not load, so the app runs without it:\nno symbol bar"],
                                ending: .signal(11, name: "SIGSEGV"), log: "I/tag: one\nF/libc: Fatal signal 11\n")
        // With both of the user's choices: the app named and the log added.
        report.namesApp = true
        report.includesLog = true
        let text = report.text
        for part in ["Minato: 1.0.0 (Beta 1)", "iPhone: iPhone16,2, iOS 27.2", "App: Sample Game",
                     "Package: org.example.game", "Version: 7.0 (7)", "SDK: min ", "target ", "ABIs: arm64-v8a",
                     "Runtime: ", "Format: .apk", "Status: Ready, without libfoo.so",
                     // Under Get Info's word for the list: blocking, degrading and informational points alike.
                     "\nCompatibility:\n- libfoo.so will not load, so the app runs without it:\n  no symbol bar",
                     "Last session: it ended with signal 11 (SIGSEGV)",
                     "Log of the last session\nI/tag: one\nF/libc: Fatal signal 11\n"] {
            #expect(text.contains(part), "\(part)")
        }
        // Nothing of the Mac's or the iPhone's folders.
        #expect(!text.contains(sandbox.root.path) && !text.contains("/Users/") && !text.contains("/var/"))
    }

    /// An app that closed itself soon after it opened, as Get Info's footer says it.
    @Test func anAppThatClosedItselfSaysAfterHowLong() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        func line(_ seconds: Int) -> String {
            AppReport(entry: entry, device: device, status: "Ready", issues: [],
                      ending: .closedItself(seconds: seconds), log: nil).summary
        }
        #expect(line(3).contains("Last session: it closed itself 3 seconds after it opened\n"))
        #expect(line(1).contains("Last session: it closed itself 1 second after it opened\n"))
    }

    /// The runtime's stop reason has its own line in the text and in the form's details, also from Get Info, where
    /// no end is known, and makes the end a crash in the form's "What happens".
    @Test func aStopReasonIsNamedInTheTextAndTheForm() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        func report(_ ending: AppReport.Ending?) -> AppReport {
            AppReport(entry: entry, device: device, status: "Ready", issues: [], ending: ending, log: nil,
                      stopReason: .secondProcess)
        }
        let line = "Stop reason: it tried to start a second process, which iOS does not allow"
        let crash = report(.signal(11, name: "SIGSEGV"))
        #expect(crash.summary.contains("Last session: it ended with signal 11 (SIGSEGV)\n\(line)\n"))
        #expect(try fields(crash.url)["details"]?.hasSuffix("\n" + line) == true)
        #expect(report(nil).summary.hasSuffix("\n\(line)\n") && report(nil).what == .crashes)
    }

    /// The address-space reason names whether the install has the increased memory limit: without it (A) and with
    /// it (B), and without either where no profile says it.
    @Test func theAddressSpaceReasonNamesTheMemoryLimit() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let entry = try await entry(sandbox)
        func line(_ limit: Bool?) -> String {
            var install = device
            install.increasedMemoryLimit = limit
            return AppReport(entry: entry, device: install, status: "Ready", issues: [],
                             ending: .signal(11, name: "SIGSEGV"), log: nil, stopReason: .addressSpace).summary
        }
        let reason = "Stop reason: it probably needed more address space than iOS gives this install"
        #expect(line(false).contains("\n\(reason) (no increased memory limit)\n"))
        #expect(line(true).contains("\n\(reason) (with increased memory limit)\n"))
        #expect(line(nil).contains("\n\(reason)\n"))
    }

    /// The runtime's record of the end (LastSessionNotice.record) follows the end's line, indented, in the text the
    /// user reads and trims; the form's URL leaves it out, as it does the log.
    @Test func theEndsRecordFollowsItsLineInTheTextOnly() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let report = AppReport(entry: try await entry(sandbox), device: device, status: "Ready", issues: [],
                               ending: .signal(9, name: "SIGKILL"), log: nil,
                               record: ["killed itself with signal 9 (Killed)", "#0 libc.so+0x68f0c"],
                               platformLibraries: ["libc.so"])
        #expect(report.summary.contains("Last session: it ended with signal 9 (SIGKILL)\n"
            + "  killed itself with signal 9 (Killed)\n  #0 libc.so+0x68f0c\n"))
        #expect(!report.url.absoluteString.contains("68f0c"))
    }

    @Test func withoutALogOrAnEndTheirPartsAreLeftOut() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let report = AppReport(entry: try await entry(sandbox), device: device, status: "Ready", issues: [],
                               ending: nil, log: nil)
        #expect(!report.text.contains("Last session") && !report.text.contains("Log of the last session"))
        #expect(!report.text.contains("Compatibility") && !report.text.contains("Issues"))
    }

    @Test func theURLOpensTheFormWithItsFieldsByTheirIds() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let report = AppReport(entry: try await entry(sandbox), device: device, status: "Ready", issues: [],
                               ending: .startFailed("libmain.so is missing"), log: "I/tag: secret\n")
        let url = report.url
        #expect(url.absoluteString.hasPrefix("https://github.com/\(AppReport.repository)/issues/new?"))
        let fields = try fields(url)
        #expect(fields["template"] == "app-report.yml")
        // The app is never in the URL: opening the form sends it before the user sends anything.
        #expect(fields["app"] == nil && fields["package"] == nil && fields["version"] == nil)
        #expect(fields["minato"] == "1.0.0 (Beta 1)")
        #expect(fields["device"] == "iPhone16,2")
        #expect(fields["ios"] == "27.2")
        #expect(fields["what"] == "It does not start")
        #expect(fields["format"] == ".apk")
        // libmain.so is no engine's library: its name is cut as an app's own library would be.
        #expect(fields["details"]?.contains("<library> is missing") == true)
        // The source is the user's to choose, and the report goes by the clipboard.
        #expect(fields["source"] == nil && fields["report"] == nil)
        #expect(!url.absoluteString.contains("secret"))
    }

    @Test func fieldsArePercentEncoded() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let status = "Tom & Jerry+ 100% #1 = fun?"
        let report = AppReport(entry: try await entry(sandbox), device: device, status: status,
                               issues: [], ending: nil, log: nil)
        let query = try #require(report.url.query(percentEncoded: true))
        #expect(!query.contains(" ") && !query.contains("+") && !query.contains("#") && !query.contains("?"))
        #expect(query.contains("details=Minato%20shows%3A%20Tom%20%26%20Jerry%2B%20100%25%20%231%20%3D%20fun%3F"))
        #expect(try fields(report.url)["details"] == "Minato shows: " + status)
    }

    @Test func whatHappensFollowsTheEntryAndTheEnd() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        var entry = try await entry(sandbox)
        func what(_ ending: AppReport.Ending?) -> AppReport.What? {
            AppReport(entry: entry, device: device, status: "", issues: [], ending: ending, log: nil).what
        }
        #expect(what(nil) == nil)
        #expect(what(.signal(6, name: "SIGABRT")) == .crashes)
        #expect(what(.startFailed("no")) == .doesNotStart)
        #expect(what(.exitStatus(1)) == nil)
        #expect(what(.endedByIOS) == nil)
        #expect(what(.closedItself(seconds: 3)) == nil)
        entry.state = .incompatible
        #expect(what(nil) == .incompatible)
        entry.state = .invalid("not a ZIP file")
        #expect(what(nil) == .incompatible)
    }

    @Test func theFormatFollowsHowTheAppWasPicked() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let one = try await entry(sandbox)
        func format(_ change: (inout LibraryEntry) -> Void) -> AppReport.Format? {
            var entry = one
            change(&entry)
            return AppReport(entry: entry, device: device, status: "", issues: [], ending: nil, log: nil).format
        }
        let split = PackageFile(fileName: "split_config.arm64_v8a.apk", splitName: "config.arm64_v8a", size: 1,
                                sha256: "00", kind: .config)
        let obb = PackageFile(fileName: "main.7.org.example.game.obb", splitName: nil, size: 1, sha256: "00")
        #expect(format { _ in } == .apk)
        #expect(format { $0.splits = [split] } == .splitAPKs)
        #expect(format { $0.obbs = [obb] } == .withOBBs)
        for (name, kind) in [("game.apks", AppReport.Format.apks), ("game.XAPK", .xapk), ("game.apkm", .apkm),
                             ("game.aab", .aab)] {
            #expect(format { $0.source.fileName = name; $0.splits = [split]; $0.obbs = [obb] } == kind)
        }
        let notAnAPK = format {
            $0.state = .invalid("not a ZIP file")
            $0.base = nil
            $0.source.fileName = "notes.txt"
        }
        #expect(notAnAPK == nil)
    }

    /// The repository's owner and name are written once, in AppReport.repository: Report a Problem's form URL is made
    /// from it, and every link of the repository's public files to its GitHub pages (the issue forms' config, README,
    /// CONTRIBUTING, SECURITY) must name the same one. A renamed or recreated repository is then that constant plus
    /// the files this test names, and a link left behind fails here instead of sending users to an old page.
    @Test func everyLinkToTheRepositoryNamesItsOneSlug() throws {
        let slug = AppReport.repository
        let parts = slug.split(separator: "/").map(String.init)
        #expect(parts.count == 2 && parts.allSatisfy { !$0.isEmpty })
        #expect(AppReport.form == "https://github.com/\(slug)/issues/new")
        let root = URL(filePath: #filePath).deletingLastPathComponent().deletingLastPathComponent()
            .deletingLastPathComponent().deletingLastPathComponent().deletingLastPathComponent()
        var files = ["README.md", "CONTRIBUTING.md", "SECURITY.md"]
        let github = root.appending(path: ".github")
        let walker = try #require(FileManager.default.enumerator(atPath: github.path))
        for case let path as String in walker where path.hasSuffix(".yml") || path.hasSuffix(".md") {
            files.append(".github/" + path)
        }
        // A GitHub link whose owner or name is the repository's: any other owner or name there is a stale slug.
        let link = /https:\/\/github\.com\/([A-Za-z0-9_.-]+)\/([A-Za-z0-9_.-]+)/
        var linked: Set<String> = []
        for file in files {
            guard let text = try? String(contentsOf: root.appending(path: file), encoding: .utf8) else { continue }
            for match in text.matches(of: link) {
                let owner = String(match.1), name = String(match.2)
                guard owner.lowercased() == parts[0].lowercased() || name.lowercased() == parts[1].lowercased()
                else { continue }
                #expect("\(owner)/\(name)" == slug, "\(file) links \(owner)/\(name), not \(slug)")
                linked.insert(file)
            }
        }
        // The forms' config links the security policy, and README and CONTRIBUTING the issue form: if a link is gone,
        // its file is not checked any more, which this list notices.
        #expect(linked.isSuperset(of: [".github/ISSUE_TEMPLATE/config.yml", "README.md", "CONTRIBUTING.md"]))
    }
}

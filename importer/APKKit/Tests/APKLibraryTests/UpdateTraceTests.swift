import APKKit
import APKTestSupport
import Foundation
import Synchronization
import Testing

@testable import APKLibrary

/// The update trace says why an app is "Updating…" and how long it takes, in numbers a debug build keeps on the
/// phone: a developer reads it after a sitting, so it names no app and no error text.
@Suite("Update trace")
struct UpdateTraceTests {
    typealias Sandbox = LibraryTests.Sandbox
    typealias Native = NativeCodeTests

    /// Collects the lines a library writes.
    final class Lines: @unchecked Sendable {
        private let lines = Mutex<[String]>([])
        var trace: UpdateTrace { UpdateTrace { line in self.lines.withLock { $0.append(line) } } }
        var all: [String] { lines.withLock { $0 } }
        func first(_ prefix: String) -> String? { all.first { $0.hasPrefix(prefix) } }
    }

    static func library(_ sandbox: Sandbox, stamp: String, lines: Lines) async throws -> Library {
        let library = try Library(paths: sandbox.paths)
        await library.use(checkStamp: stamp)
        await library.use(updateTrace: lines.trace)
        return library
    }

    @Test func namesThePartOfTheStampThatDiffers() {
        let recorded = "analysis-1 aaaa bbbb"
        func why(_ analysis: String = "analysis-1", pub: String? = "aaaa", export: String? = "bbbb") -> [String] {
            UpdateTrace.stampDifferences(recorded: recorded, analysis: analysis, publicLibraries: pub,
                                         exportTable: export)
        }

        #expect(why().isEmpty)
        #expect(why("analysis-2") == ["analysis"])
        #expect(why(pub: "cccc") == ["public"])
        #expect(why(export: "cccc") == ["export"])
        #expect(why("analysis-2", pub: "cccc", export: "dddd") == ["analysis", "public", "export"])
        // A list this launch could not read: its digest is missing, the recorded one is gone.
        #expect(why(export: nil) == ["list-gone"])
        #expect(why(pub: nil, export: nil) == ["list-gone"])
        #expect(UpdateTrace.stampDifferences(recorded: nil, analysis: "a", publicLibraries: nil, exportTable: nil)
            == ["unrecorded"])
        // A report that knew no list, and a launch that has one.
        #expect(UpdateTrace.stampDifferences(recorded: "analysis-1", analysis: "analysis-1", publicLibraries: "aaaa",
                                             exportTable: nil) == ["public"])
    }

    @Test func tagsAnAppByAHashNotByItsId() {
        let tag = UpdateTrace.tag("com.example.game")

        #expect(tag.count == 4 && tag.allSatisfy(\.isHexDigit))
        #expect(tag == UpdateTrace.tag("com.example.game"))
        #expect(tag != UpdateTrace.tag("com.example.other"))
    }

    @Test func aRecheckSaysWhyItRanAndWhatItDid() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let lines = Lines()
        let library = try await Self.library(sandbox, stamp: "old", lines: lines)
        await library.use(publicLibraries: "libc.so\n")
        let entry = try await RecheckTests.imported(library, in: sandbox)

        await library.use(checkStamp: "new")
        await library.use(publicLibraries: "libc.so\nlibm.so\n")
        await library.traceLaunch(conversion: "conversion-stamp-1")
        _ = await library.recheckAll()

        let launch = try #require(lines.first("launch "))
        #expect(launch.contains("analysis=new") && launch.contains("conversion=conversi")
                && launch.contains("apps=1 stale=1"))
        let recheck = try #require(lines.first("recheck app="))
        #expect(recheck.hasPrefix("recheck app=\(UpdateTrace.tag(entry.id)) why=analysis,public result=ok state=ready"))
        #expect(recheck.contains("libs=2") && recheck.contains("kept=1") && recheck.contains(" seconds="))
        #expect(lines.first("recheck-all checked=1 failed=0") != nil)
        // Nothing of an app, its libraries or the sandbox is in the trace.
        #expect(!lines.all.joined().contains(entry.id))
        #expect(!lines.all.joined().contains("libactivity"))
        #expect(!lines.all.joined().contains(sandbox.paths.caches.path))
    }

    /// A recheck that fails keeps its old stamp, so it runs again at every launch and the trace shows it each time.
    @Test func aFailingRecheckIsTracedAtEveryLaunch() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let lines = Lines()
        let library = try await Self.library(sandbox, stamp: "old", lines: lines)
        let entry = try await RecheckTests.imported(library, in: sandbox)
        let version = sandbox.paths.versionDirectory(for: entry)
        try FileManager.default.removeItem(at: version.appendingPathComponent("base.apk"))

        await library.use(checkStamp: "new")
        let first = await library.recheckAll()
        let second = await library.recheckAll()

        #expect(first.failures.count == 1 && second.failures.count == 1)
        let failed = lines.all.filter { $0.hasPrefix("recheck app=") }
        #expect(failed.count == 2)
        #expect(failed.allSatisfy { $0.contains("why=analysis result=fail error=") })
        #expect(!failed.joined().contains("base.apk"))
    }

    @Test func aResignSaysHowManyLibrariesAndHowLong() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let lines = Lines()
        let library = try await Self.library(sandbox, stamp: "build", lines: lines)
        let entry = try await RecheckTests.imported(library, in: sandbox)

        _ = try await library.resign(id: entry.id, fingerprint: "ff", with: Native.signing().converter)

        let resign = try #require(lines.first("resign app="))
        #expect(resign.hasPrefix("resign app=\(UpdateTrace.tag(entry.id)) result=ok libs=2 bytes="))
        #expect(resign.contains(" slowest=") && resign.contains(" seconds="))
    }

    @Test func theFileKeepsItsLastLinesWithTheirTimes() throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let url = sandbox.paths.caches.appendingPathComponent("update-trace.txt")
        let trace = UpdateTrace.file(at: url, keeping: 5)

        for number in 1...12 { trace.write("line \(number)") }

        let lines = try String(contentsOf: url, encoding: .utf8).split(separator: "\n").map(String.init)
        #expect(lines.count < 10)
        #expect(lines.last?.hasSuffix(" line 12") == true)
        #expect(lines.allSatisfy { $0.split(separator: " ").first.flatMap { Int($0) } != nil })
    }

    /// A tap during the pass: its app is checked at once, ahead of the entries still waiting, the pass stops after that
    /// instead of checking another entry first, and a tap that starts no app lets it go on.
    @Test func aTappedAppIsCheckedAheadAndThePassStopsUntilResumed() async throws {
        let sandbox = try Sandbox()
        defer { sandbox.remove() }
        let lines = Lines()
        let library = try await Self.library(sandbox, stamp: "old", lines: lines)
        var ids: [String] = []
        for name in ["one", "two", "three"] {
            let file = try sandbox.file(SampleAPK.make(package: "org.example.\(name)"), named: "\(name).apk")
            ids.append(try await library.importFile(file).entry.id)
        }
        await library.use(checkStamp: "new")
        let tapped = try #require(await library.entriesToRecheck().last)

        // The pass is held where it announces its first entry, as the app's "Updating" mark does.
        let (opened, open) = AsyncStream<Void>.makeStream()
        let (reached, reach) = AsyncStream<Void>.makeStream()
        let first = Mutex(true)
        let pass = Task {
            await library.recheckAll { _ in
                guard first.withLock({ let was = $0; $0 = false; return was }) else { return }
                reach.yield()
                for await _ in opened { break }
            }
        }
        for await _ in reached { break }
        let checked = try await library.recheckFirst(id: tapped)
        open.yield()
        let summary = await pass.value

        #expect(checked)
        #expect(summary.checked.isEmpty)
        let waiting = await library.entriesToRecheck()
        #expect(waiting.count == 2 && !waiting.contains(tapped))
        #expect(lines.all.filter { $0.hasPrefix("recheck app=") }.count == 1)
        #expect(lines.first("recheck-all paused remaining=2") != nil)

        await library.resumeRecheck()
        let rest = await library.recheckAll()
        #expect(Set(rest.checked) == Set(waiting))
        #expect(await library.entriesToRecheck().isEmpty)
    }
}

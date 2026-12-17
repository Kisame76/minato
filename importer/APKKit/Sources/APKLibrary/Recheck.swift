import APKFormats
import APKKit
import Foundation

/// What `recheckAll` did.
public struct RecheckSummary: Sendable, Equatable {
    /// The entries checked again, in their order in the library.
    public var checked: [String]
    /// "<entry>: <reason>" for each entry that could not be checked again; it keeps its report and its stamp, so the
    /// next pass tries it again.
    public var failures: [String]

    public init(checked: [String], failures: [String]) {
        self.checked = checked
        self.failures = failures
    }
}

/// An entry's installed APKs could not be read back as they were installed.
struct RecheckUnreadable: Error, LocalizedError {
    var errorDescription: String? { "its installed APKs cannot be read" }
}

extension Library {
    /// The entries whose report another Minato made (ADR-0055 decision 5): its stamp differs from `checkStamp`, or it
    /// has none. Nothing while the app has set no stamp.
    public func entriesToRecheck() -> [String] {
        guard let stamp = recheckStamp else { return [] }
        return entries.filter { $0.report != nil && $0.report?.checkedBy != stamp }.map(\.id)
    }

    /// Checks again, entry by entry, every entry another Minato checked (`entriesToRecheck`). `starting` hears of each
    /// one before it runs, to show it as checking; while it is awaited, the library serves other calls, such as an
    /// import. An entry that fails keeps its report and is reported; the others go on.
    public func recheckAll(starting: @Sendable (String) async -> Void = { _ in }) async -> RecheckSummary {
        var summary = RecheckSummary(checked: [], failures: [])
        let all = ContinuousClock.now
        for id in entriesToRecheck() {
            // A tap may have checked it meanwhile (`recheckFirst`, ahead of the others): nothing to announce.
            guard entriesToRecheck().contains(id) else { continue }
            guard !recheckPaused else { break }
            await starting(id)
            // `starting` suspends: a tap that came in meanwhile has paused the pass, and the app it starts is not
            // to compete with this entry's check for the processor.
            guard !recheckPaused else { break }
            let started = ContinuousClock.now
            let why = stampDifferences(of: id)
            do {
                if try recheck(id: id) { summary.checked.append(id) }
                traceRecheck(id, why: why, since: started, failure: nil)
            } catch {
                summary.failures.append("\(id): \(error.localizedDescription)")
                traceRecheck(id, why: why, since: started, failure: error)
            }
        }
        if recheckPaused { trace("recheck-all paused remaining=\(entriesToRecheck().count)") }
        trace("recheck-all checked=\(summary.checked.count) failed=\(summary.failures.count) "
            + "seconds=\(UpdateTrace.seconds(ContinuousClock.now - all))")
        return summary
    }

    /// A tap on an app that waits for its recheck: checks it now, ahead of the others, and stops `recheckAll` after the
    /// entry it is checking, so that the app starts without the rest competing and the rest is checked at the next
    /// launch or tap. One call to the library, nothing awaited between the pause and the check: a second call
    /// would let the pass check another entry in between. The tap that does not start the app calls `resumeRecheck`.
    /// Returns whether the entry was checked; throws as `recheck(id:)` does.
    @discardableResult
    public func recheckFirst(id: String) throws -> Bool {
        recheckPaused = true
        let started = ContinuousClock.now
        let why = stampDifferences(of: id)
        do {
            let checked = try recheck(id: id)
            traceRecheck(id, why: why, since: started, failure: nil)
            return checked
        } catch {
            traceRecheck(id, why: why, since: started, failure: error)
            throw error
        }
    }

    /// Lets `recheckAll` check again after a tap that did not start an app (`recheckFirst`).
    public func resumeRecheck() {
        recheckPaused = false
    }

    /// Which part of the recheck stamp the entry's report differs in (`UpdateTrace.stampDifferences`).
    private func stampDifferences(of id: String) -> [String] {
        guard updateTrace != nil, let checkStamp, let entry = entries.first(where: { $0.id == id }) else { return [] }
        return UpdateTrace.stampDifferences(recorded: entry.report?.checkedBy, analysis: checkStamp,
                                            publicLibraries: listDigests.publicLibraries,
                                            exportTable: listDigests.exportTable)
    }

    /// One line of the update trace for a recheck that ended: why it ran, and what it did or why it failed. An entry
    /// that fails keeps its old stamp, so its line comes again at every launch.
    private func traceRecheck(_ id: String, why: [String], since started: ContinuousClock.Instant,
                              failure: (any Error)?) {
        guard updateTrace != nil else { return }
        var line = "recheck app=\(UpdateTrace.tag(id)) why=\(why.isEmpty ? "none" : why.joined(separator: ","))"
        if let failure {
            line += " result=fail error=\(UpdateTrace.kind(of: failure))"
        } else if let entry = entries.first(where: { $0.id == id }) {
            let files = libraryFiles(of: id)
            let bytes = files.reduce(0) {
                $0 + ((try? FileManager.default.attributesOfItem(atPath: $1.path)[.size] as? NSNumber)?.intValue ?? 0)
            }
            let state = switch entry.state {
            case .ready: "ready"
            case .needsSplits: "needs-splits"
            case .incompatible: "incompatible"
            case .invalid: "invalid"
            }
            line += " result=ok state=\(state) libs=\(files.count) bytes=\(bytes) "
                + "kept=\(entry.signedWith == nil ? 0 : 1)"
        }
        trace(line + " seconds=\(UpdateTrace.seconds(ContinuousClock.now - started))")
    }

    /// Checks the entry again as an import of its installed APKs would (ADR-0055 decision 5): the analyzer over the APK
    /// or the set, then, for a ready app, the converter's check of its libraries into a new lib/ of originals. When
    /// every library there is the same as before, its containers and the record of who signed them stay, so the next
    /// tap starts at once; otherwise the next tap signs them, as after a certificate change. The new report, with this
    /// Minato's stamp, replaces the old one, and the state follows it: Ready, Ready with degraded libraries, or
    /// Incompatible, which drops lib/ but keeps the APKs, as an import the converter refuses does: a Minato that
    /// refuses wrongly must not cost the app, the next one checks it again. An entry without APKs (an incompatible
    /// import) only takes the stamp; one an earlier Minato's converter refused also asks to be imported again, as this
    /// one cannot check it. Returns whether it was checked; throws when its APKs cannot be read, and then nothing
    /// changes.
    @discardableResult
    public func recheck(id: String) throws -> Bool {
        guard let stamp = recheckStamp, let entry = entries.first(where: { $0.id == id }),
              let old = entry.report, old.checkedBy != stamp else { return false }
        guard entry.base != nil else {
            // Refused by the converter before its version kept its APKs (ADR-0032, addendum of 2026-12-17).
            let refused = entry.state == .incompatible && !old.compatibility.issues.contains(.refusedByEarlierMinato)
                && old.compatibility.issues.contains { if case .conversionFailed = $0 { true } else { false } }
            try record(id: id) { entry in
                entry.report?.checkedBy = stamp
                if refused { entry.report?.compatibility.issues.insert(.refusedByEarlierMinato, at: 0) }
            }
            return false
        }
        let apks = installedAPKs(of: entry)
        guard !apks.isEmpty else { throw RecheckUnreadable() }
        let archives = Dictionary(uniqueKeysWithValues: apks.map { ($0.member.splitName, $0.archive) })
        var report: APKReport
        if entry.splits.isEmpty {
            report = try APKAnalyzer.analyze(apks[0].archive, preferredLanguages: preferredLanguages)
        } else {
            guard case .success(let set) = SetChecks.check(apks.map(\.member)) else { throw RecheckUnreadable() }
            let choice = SplitSelector.choose(set, for: device)
            report = try SetAnalysis.analyze(set, choice: choice, preferredLanguages: preferredLanguages) {
                archives[$0.splitName]!
            }.report
            if let reason = choice.incompatibility {
                report.compatibility.issues.append(.splitChoice(reason))
                report.compatibility.status = .incompatible
            }
        }
        report.checkedBy = stamp
        var keptContainers = false
        if report.compatibility.status == .ready {
            do {
                let installed = try installNativeCode(of: report, from: archives,
                                                      into: paths.versionDirectory(for: entry), signing: nil,
                                                      keepingContainers: true)
                keptContainers = installed.keptContainers
                report.compatibility.issues += installed.findings
                report.compatibility.checks = installed.checks
            } catch let refusal as RefusedLibrary {
                report.compatibility.status = .incompatible
                report.compatibility.issues += refusal.issues
            }
        }
        let checked = report
        try record(id: id) { entry in
            entry.report = checked
            entry.state = switch checked.compatibility.status {
            case .ready: .ready
            case .needsSplits: .needsSplits
            case .incompatible: .incompatible
            }
            // Libraries that are the same as before keep their containers and the record of who signed them, so the
            // next tap starts at once; otherwise it converts and signs them, as after a certificate change.
            if !keptContainers || checked.compatibility.status != .ready {
                entry.signedWith = nil
                entry.containerVersion = nil
                entry.convertedBy = nil
            }
        }
        if checked.compatibility.status == .incompatible {
            try? FileManager.default.removeItem(at: paths.libraryDirectory(for: entry))
        }
        return true
    }
}

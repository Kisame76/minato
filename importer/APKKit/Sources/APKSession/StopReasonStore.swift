import APKLibrary
import Foundation

/// The stop reasons of apps' last sessions, by package, in `stop-reasons.json` in Library/Application Support: the
/// library records one when it shows the notice of a session the runtime named a reason for, and Get Info says it in
/// its footer until the app's next start, as for an app that closed itself (ClosedItselfStore).
public struct StopReasonStore: Sendable {
    public let folder: URL

    public init(folder: URL) {
        self.folder = folder
    }

    var file: URL { folder.appending(path: "stop-reasons.json") }

    /// The reason the app `package`'s last session stopped for, nil when the runtime named none.
    public func reason(of package: String) -> StopReason? {
        read()[package]
    }

    public func record(package: String, reason: StopReason) {
        var records = read()
        records[package] = reason
        write(records)
    }

    /// At the app's next start, and when its data is cleared or it is deleted.
    public func forget(package: String) {
        var records = read()
        guard records.removeValue(forKey: package) != nil else { return }
        write(records)
    }

    private func read() -> [String: StopReason] {
        (try? Data(contentsOf: file)).flatMap { try? JSONDecoder().decode([String: StopReason].self, from: $0) } ?? [:]
    }

    private func write(_ records: [String: StopReason]) {
        guard !records.isEmpty else {
            try? FileManager.default.removeItem(at: file)
            return
        }
        try? JSONEncoder().encode(records).write(to: file, options: .atomic)
    }
}

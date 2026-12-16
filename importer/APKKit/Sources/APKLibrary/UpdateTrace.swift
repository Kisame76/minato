import Foundation

/// A record of why the library says "Updating…" and how long each step takes, for the debug build the developer
/// installs: numbers and short hashes only, never an app's name, package, path or an error's text. An app shows as
/// `tag` (four hex digits of a hash of its id), a stamp or list digest as its first eight hex digits, a time in
/// seconds. The library writes lines when it has one (`Library.use(updateTrace:)`); the app sets it in debug builds
/// only, so a release build writes nothing.
public struct UpdateTrace: Sendable {
    /// Takes one line, without its time.
    public let write: @Sendable (String) -> Void

    public init(write: @escaping @Sendable (String) -> Void) {
        self.write = write
    }

    /// A trace that appends "<seconds since 1970> <line>" to the file at `url`, and keeps its last `keeping` lines
    /// when it has grown to twice that.
    public static func file(at url: URL, keeping: Int = 500) -> UpdateTrace {
        let lock = NSLock()
        return UpdateTrace { line in
            lock.lock()
            defer { lock.unlock() }
            let entry = "\(Int(Date.now.timeIntervalSince1970)) \(line)\n"
            if let handle = try? FileHandle(forWritingTo: url) {
                defer { try? handle.close() }
                _ = try? handle.seekToEnd()
                try? handle.write(contentsOf: Data(entry.utf8))
            } else {
                try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(),
                                                         withIntermediateDirectories: true)
                try? Data(entry.utf8).write(to: url)
            }
            guard let text = try? String(contentsOf: url, encoding: .utf8) else { return }
            let lines = text.split(separator: "\n", omittingEmptySubsequences: true)
            if lines.count >= 2 * keeping {
                try? Data((lines.suffix(keeping).joined(separator: "\n") + "\n").utf8).write(to: url, options: .atomic)
            }
        }
    }

    /// An app's mark in the trace: four hex digits of a hash of its id, the same in every line and every launch, and
    /// not the id.
    public static func tag(_ id: String) -> String {
        var hash: UInt32 = 2_166_136_261
        for byte in id.utf8 {
            hash = (hash ^ UInt32(byte)) &* 16_777_619
        }
        return String(format: "%04x", (hash >> 16) ^ (hash & 0xffff))
    }

    /// A stamp or digest as the trace shows it: its first eight characters, "none" without one.
    public static func short(_ digest: String?) -> String {
        digest.map { String($0.prefix(8)) } ?? "none"
    }

    /// Seconds as "12.34".
    public static func seconds(_ duration: Duration) -> String {
        let parts = duration.components
        return String(format: "%.2f", Double(parts.seconds) + Double(parts.attoseconds) / 1e18)
    }

    /// What an error is, without its text: its domain and code, as `NSError` names them.
    public static func kind(of error: any Error) -> String {
        let bridged = error as NSError
        return "\(bridged.domain):\(bridged.code)"
    }

    /// Which part of the stamp `recorded` (a report's `checkedBy`) differs from the one the library checks with now
    /// (`Library.recheckStamp`: the analysis stamp, then the digest of each list that is there): "analysis" for the
    /// code, "public" or "export" for a list that is new or changed, "list-gone" for a list the report knew and this
    /// launch has not read, "unrecorded" for a report without a stamp. Empty when nothing differs.
    public static func stampDifferences(recorded: String?, analysis: String, publicLibraries: String?,
                                        exportTable: String?) -> [String] {
        guard let recorded, let first = recorded.split(separator: " ").first else { return ["unrecorded"] }
        let lists = Set(recorded.split(separator: " ").dropFirst().map(String.init))
        var differences: [String] = []
        if String(first) != analysis { differences.append("analysis") }
        var changed = 0
        var current: Set<String> = []
        for (label, digest) in [("public", publicLibraries), ("export", exportTable)] {
            guard let digest else { continue }
            current.insert(digest)
            if !lists.contains(digest) {
                differences.append(label)
                changed += 1
            }
        }
        // A recorded digest that no list has now is either a list that changed (named above) or one that is gone.
        if lists.subtracting(current).count > changed { differences.append("list-gone") }
        return differences
    }
}

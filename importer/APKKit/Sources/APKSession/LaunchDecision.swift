import APKKit
import APKLibrary

/// What signs converted code now (ADR-0023): the imported certificate once it passed its self-test, or
/// ad hoc in the Simulator; nothing yet otherwise.
public enum CurrentSigner: Equatable, Sendable {
    case certificate(sha256: String)
    case adHoc
    case none
    /// Nothing yet, and the first look at the certificate after launch has not ended: it may still
    /// bring a signer without a tap, e.g. from the certificate SideStore embeds.
    case pending

    /// What `signedWith` records for code this signer signed.
    public var fingerprint: String? {
        switch self {
        case .certificate(let sha256): sha256
        case .adHoc: "ad hoc"
        case .none, .pending: nil
        }
    }
}

/// What one tap on an app in the library does (ADR-0032, decision 3).
public enum LaunchDecision: Equatable, Sendable {
    /// Why the app does not start.
    public enum Reason: Equatable, Sendable {
        case updating
        case needsSplits
        case incompatible
        case invalid
    }

    case start
    /// Sign the app's native code with the current signer, then start without another tap.
    case signFirst
    case openSigning
    /// Wait until the first look at the certificate ends, then decide again.
    case waitForSigner
    case explain(Reason)

    /// What of an entry's record differs from what the current signer and converter would write, which is what makes a
    /// tap sign first: "signedWith" (another certificate, or none), "containerVersion" (another format, or none),
    /// "convertedBy" (another converter build, or none), each with ":other" or ":none". Empty for an entry that
    /// starts at once, and for a signer that is none yet.
    public static func differences(entry: LibraryEntry, signer: CurrentSigner, containerVersion: UInt32,
                                   converterStamp: String?) -> [String] {
        guard let fingerprint = signer.fingerprint else { return [] }
        var differences: [String] = []
        if entry.signedWith != fingerprint {
            differences.append(entry.signedWith == nil ? "signedWith:none" : "signedWith:other")
        }
        if entry.containerVersion != containerVersion {
            differences.append(entry.containerVersion == nil ? "containerVersion:none" : "containerVersion:other")
        }
        if entry.convertedBy != converterStamp {
            differences.append(entry.convertedBy == nil ? "convertedBy:none" : "convertedBy:other")
        }
        return differences
    }

    /// The decision as one word for the update trace; never the entry's text.
    public var traceName: String {
        switch self {
        case .start: "start"
        case .signFirst: "signFirst"
        case .openSigning: "openSigning"
        case .waitForSigner: "waitForSigner"
        case .explain(let reason): "explain-\(reason)"
        }
    }

    /// An app that cannot start says why before anything else, so it needs no certificate; a ready app, a
    /// NativeActivity app or one with Java code (ADR-0039 c5), starts once the current signer signed its native code
    /// in the containers' format `containerVersion`, which the converter writes now. Code of another format, or signed
    /// before the format was recorded, is converted again from its originals first, so that every installed app gets
    /// the converter's current containers without the user doing anything. So is code an older converter build made
    /// (`converterStamp`, ADR-0055 decision 5, amended 2026-12-14); nil compares as a build that does not say.
    public init(entry: LibraryEntry, isUpdating: Bool, signer: CurrentSigner, containerVersion: UInt32,
                converterStamp: String? = nil) {
        switch entry.state {
        case .invalid:
            self = .explain(.invalid)
        case .incompatible:
            self = .explain(.incompatible)
        case .needsSplits:
            self = .explain(.needsSplits)
        case .ready:
            if isUpdating {
                self = .explain(.updating)
            } else if signer.fingerprint != nil {
                let current = Self.differences(entry: entry, signer: signer, containerVersion: containerVersion,
                                               converterStamp: converterStamp).isEmpty
                self = current ? .start : .signFirst
            } else if signer == .pending {
                self = .waitForSigner
            } else {
                self = .openSigning
            }
        }
    }
}

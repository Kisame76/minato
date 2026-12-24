import APKLibrary
import Foundation
import Testing

@testable import APKSession

/// The runtime's reason for an app's last stop: Get Info keeps it until the app's next start, as for an app that
/// closed itself.
@Suite("StopReasonStore")
struct StopReasonStoreTests {
    let folder: URL
    let store: StopReasonStore

    init() throws {
        folder = FileManager.default.temporaryDirectory.appending(path: "stop-reasons-\(UUID().uuidString)")
        try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        store = StopReasonStore(folder: folder)
    }

    /// Kept per app until its next start (or Clear App Data, or Delete) forgets it; the other apps' stay, and the
    /// file goes with the last one.
    @Test func aReasonHoldsUntilItsAppIsForgotten() {
        store.record(package: "org.example.app", reason: .secondProcess)
        store.record(package: "org.example.other", reason: .secondProcess)
        #expect(StopReasonStore(folder: folder).reason(of: "org.example.app") == .secondProcess)
        store.forget(package: "org.example.app")
        #expect(store.reason(of: "org.example.app") == nil)
        #expect(store.reason(of: "org.example.other") == .secondProcess)
        store.forget(package: "org.example.other")
        #expect(!FileManager.default.fileExists(atPath: store.file.path))
    }
}

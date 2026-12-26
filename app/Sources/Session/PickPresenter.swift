import APKSession
import PhotosUI
import UIKit
import os

private let log = Logger(subsystem: "io.github.kisame76.minato", category: "session")

/// ADR-0057's host for the guest's pickers over game mode, one request at a time (PickQueue), each answered once.
/// Documents (kinds 1 and 2) in UIDocumentPickerViewController, opened in place, so that each file is read under its
/// own security scope and coordination and cloned into the app's Download folder (DocumentClones). A save and a folder
/// (kinds 3 and 4, step d) ask in an alert with DocumentsUI's words whether the app may use its Documents folder, the
/// place of both (LocationAnswer). Photos and videos (kind 5, step c) in PHPickerViewController, which needs no access
/// to the photo library: each pick is loaded as a file, made a JPEG or an MP4 where the guest has no decoder for it,
/// and cloned into the app's ".minato/photos" (PhotoClones). A request in the background answers RESULT_CANCELED. The
/// picker takes its turn with the open requests' sheets (SheetTurns).
@MainActor
final class PickPresenter: NSObject {
    /// One presentation of a request: its ID, a token of its own, as the guest may use an ID again after a cancel, the
    /// most picks it takes, its picker or alert once shown, whether its files are being cloned, and its cancel, which
    /// the clone work reads.
    private struct Shown {
        let id: UInt64
        let token: UInt64
        let most: Int
        var picker: UIViewController?
        var cloning = false
        let cancel = Cancel()
    }

    /// Set once the guest no longer wants a request; it also cancels the coordinated read of the file being cloned,
    /// which may wait for a download, and the photo being loaded, so that the next request's clones do not wait behind
    /// it.
    private final class Cancel: @unchecked Sendable {
        private let lock = NSLock()
        private var set = false
        private var coordinator: NSFileCoordinator?
        private var progress: Progress?

        var isSet: Bool { lock.withLock { set } }

        func callAsFunction() {
            let (coordinator, progress) = lock.withLock {
                set = true
                return (self.coordinator, self.progress)
            }
            coordinator?.cancel()
            progress?.cancel()
        }

        /// `progress` loads a photo now (nil when it is done); false, and it is cancelled, when the request is.
        func loading(_ progress: Progress?) -> Bool {
            let going = lock.withLock {
                self.progress = progress
                return !set
            }
            if !going { progress?.cancel() }
            return going
        }

        /// `coordinator` reads the file now (nil when it is done); false when the request is cancelled already.
        func reading(with coordinator: NSFileCoordinator?) -> Bool {
            lock.withLock {
                self.coordinator = coordinator
                return !set
            }
        }
    }

    private var queue = PickQueue()
    private var shown: Shown?
    private var tokens: UInt64 = 0
    private let clones: DocumentClones?
    private let photos: PhotoClones?
    private let locations: LocationAnswer?
    /// The app's name in the alerts.
    private let appName: String
    /// The clones of one request after the other's, each to its end.
    private let work = SerialWork()
    private let answer: (UInt64, Int?) -> Void
    private lazy var steps = SheetSteps<PickQueue.Step>(owner: self) { [unowned self] in perform($0) }

    /// `dataFolder`, `download` and `documents` are the app's, from the host's records, `appName` its name; `answer`
    /// gets a request's number of picks, nil for a cancel.
    init(dataFolder: URL?, download: URL?, documents: URL?, appName: String,
         answer: @escaping (UInt64, Int?) -> Void) {
        clones = dataFolder.flatMap { data in
            download.map {
                // A document picked again keeps its clone unless the user changed it elsewhere, and no new clone takes
                // a name a write-back record holds (ADR-0057's addendum).
                DocumentClones(dataFolder: data, download: $0,
                               reusable: { WriteBackHost.shared.reusable($0, originalNow: $1) },
                               busy: { WriteBackHost.shared.busy($0) })
            }
        }
        photos = dataFolder.map { PhotoClones(dataFolder: $0) }
        locations = dataFolder.flatMap { data in documents.map { LocationAnswer(dataFolder: data, documents: $0) } }
        self.appName = appName
        self.answer = answer
    }

    /// The guest's request `id` with the runtime's checked text.
    func requested(id: UInt64, text: String) {
        guard clones != nil else { return answer(id, nil) }
        steps.run(queue.requested(id: id, text: text,
                                  inBackground: UIApplication.shared.applicationState == .background))
    }

    /// The guest no longer wants request `id`: it goes without an answer, its picker with it.
    func cancelled(id: UInt64) {
        steps.run(queue.cancelled(id: id))
    }

    /// One step; a dismissal gives the turn once its picker is gone (SheetSteps).
    private func perform(_ step: PickQueue.Step) -> SheetSteps<PickQueue.Step>.Outcome {
        switch step {
        case .answer(let id, let picked):
            log.info("pick \(id): \(picked.map { "\($0) picked" } ?? "cancelled", privacy: .public)")
            answer(id, picked)
        case .dismiss(let id):
            guard let shown, shown.id == id else { return .next }
            self.shown = nil
            shown.cancel()
            return .gone(shown.picker.map(OpenPresenter.dismissal))
        case .present(let id, let request):
            tokens += 1
            let token = tokens
            shown = Shown(id: id, token: token, most: request.picksAllowed)
            SheetTurns.shared.take(self) { [weak self] in self?.show(request, token) }
        }
        return .next
    }

    /// Presents the picker over the top controller once nothing of ours is on its way in or out there; after 2 s of
    /// waiting, or without a scene in front, or in the background, the request ends as a cancel.
    private func show(_ request: PickRequest, _ token: UInt64, attempt: Int = 0) {
        // A presentation that ended has given its turn; the turn now is a newer one's, or another owner's.
        guard shown?.token == token else { return }
        guard UIApplication.shared.applicationState != .background else { return ended(token, nil) }
        guard let top = OpenPresenter.topController(), top.presentedViewController == nil else {
            guard attempt < 40 else { return ended(token, nil) }
            DispatchQueue.main.asyncAfter(deadline: .now() + 0.05) { [weak self] in
                self?.show(request, token, attempt: attempt + 1)
            }
            return
        }
        if request.kind == .createDocument || request.kind == .openTree {
            let alert = locationAlert(request, token)
            shown?.picker = alert
            top.present(alert, animated: true)
            #if DEBUG
            SessionCheck.event("pick alert \(alert.title ?? "")")
            if SessionCheck.allowsPicks {
                DispatchQueue.main.asyncAfter(deadline: .now() + 1) { [weak self, weak alert] in
                    guard let self, let alert, self.shown?.token == token else { return }
                    SessionCheck.event("pick allowed")
                    alert.presentingViewController?.dismiss(animated: true)
                    self.allowed(request, token)
                }
            }
            #endif
            return
        }
        if request.kind == .photos {
            let picker = PHPickerViewController(configuration: Self.configuration(request))
            picker.delegate = self
            shown?.picker = picker
            top.present(picker, animated: true)
            picker.presentationController?.delegate = self
            return
        }
        let picker = UIDocumentPickerViewController(forOpeningContentTypes: request.contentTypes, asCopy: false)
        picker.allowsMultipleSelection = request.several
        picker.delegate = self
        shown?.picker = picker
        top.present(picker, animated: true)
        // A swipe down ends the picker without a word to its delegate.
        picker.presentationController?.delegate = self
    }

    /// The photo picker for `request`: pictures, videos or both, up to its limit, in the form the library holds them
    /// (`.current`: the host makes JPEGs and MP4s itself, without waiting for iOS to encode videos again).
    private static func configuration(_ request: PickRequest) -> PHPickerConfiguration {
        var configuration = PHPickerConfiguration()
        configuration.selectionLimit = request.picksAllowed
        configuration.preferredAssetRepresentationMode = .current
        switch request.photoKinds {
        case .images: configuration.filter = .images
        case .videos: configuration.filter = .videos
        case .both: configuration.filter = .any(of: [.images, .videos])
        }
        return configuration
    }

    /// DocumentsUI's question for a folder (open_tree_dialog_title and _message, "Allow"), and for a save its "Save"
    /// with the title the app proposed; Cancel is a cancel, as DocumentsUI's back is.
    private func locationAlert(_ request: PickRequest, _ token: UInt64) -> UIAlertController {
        let folder = LocationAnswer.folderName
        let tree = request.kind == .openTree
        let name = DocumentClones.plainName(Array(request.title.utf8))
        let title = tree ? "Allow “\(appName)” to access files in “\(folder)”?" : "Save “\(name)” in “\(folder)”?"
        let message = "This will let “\(appName)” access current and future content stored in “\(folder)”."
        let alert = UIAlertController(title: title, message: tree ? message : nil, preferredStyle: .alert)
        alert.addAction(UIAlertAction(title: "Cancel", style: .cancel) { [weak self] _ in self?.ended(token, nil) })
        let allow = UIAlertAction(title: tree ? "Allow" : "Save", style: .default) { [weak self] _ in
            self?.allowed(request, token)
        }
        alert.addAction(allow)
        alert.preferredAction = allow
        return alert
    }

    /// The user allowed presentation `token`'s save or folder: its place made and named in the manifest, or a cancel.
    private func allowed(_ request: PickRequest, _ token: UInt64) {
        guard let shown, shown.token == token else { return }
        let picked = locations?.answer(id: shown.id, request)
        if picked == nil { log.error("pick \(shown.id): no place in Documents") }
        ended(token, picked)
    }

    /// Presentation `token` ended with `picked` files, nil for a cancel; nothing for one that is no longer shown.
    private func ended(_ token: UInt64, _ picked: Int?) {
        guard let shown, shown.token == token else { return }
        self.shown = nil
        SheetTurns.shared.give(self)
        steps.run(queue.ended(id: shown.id, picked: picked))
    }

    /// The picked files cloned off the main thread, after the clones of the requests before (SerialWork), so that a
    /// cancelled request's work never removes a clone the next answer names; a cancel before the manifest leaves no
    /// clone, one after it takes the answer back.
    private func clone(_ urls: [URL], token: UInt64) {
        guard let clones, let shown else { return ended(token, nil) }
        self.shown?.cloning = true
        let id = shown.id, most = shown.most, cancel = shown.cancel
        work.run { [weak self] in
            let answer = clones.answer(id: id, count: urls.count, most: most, cancelled: { cancel.isSet }) { i in
                Self.cloned(urls[i], id: id, into: clones, cancel: cancel)
            }
            let taken = await MainActor.run { [weak self] in
                guard let self, self.shown?.token == token else { return false }
                self.ended(token, answer.picked)
                return true
            }
            if !taken { clones.withdraw(answer, id: id) }
        }
    }

    /// One file under its security scope and a coordinated read; nil when it cannot be read or cloned.
    private nonisolated static func cloned(_ url: URL, id: UInt64, into clones: DocumentClones,
                                           cancel: Cancel) -> DocumentClones.Clone? {
        let scoped = url.startAccessingSecurityScopedResource()
        defer { if scoped { url.stopAccessingSecurityScopedResource() } }
        let coordinator = NSFileCoordinator()
        guard cancel.reading(with: coordinator) else { return nil }
        defer { _ = cancel.reading(with: nil) }
        var clone: DocumentClones.Clone?
        var failure: NSError?
        coordinator.coordinate(readingItemAt: url, options: .withoutChanges, error: &failure) { read in
            clone = clones.clone(DocumentClones.Pick(key: url.standardizedFileURL.path,
                                                     name: url.lastPathComponent, file: read))
        }
        // Its write-back record (ADR-0057's addendum) and bookmark after the coordinated read, still in the file's
        // scope, from the clone's own version: what was cloned is what the original is compared with later.
        if let clone, let version = clone.version {
            WriteBackHost.shared.track(clone: clone.name, original: url, version: version)
        }
        if clone == nil {
            let reason = failure?.localizedDescription ?? "no clone"
            log.error("pick \(id): a file could not be read: \(reason, privacy: .private(mask: .hash))")
        }
        return clone
    }
}

/// An item provider handed to the photo work off the main thread; PHPicker's providers load from any thread.
private struct PhotoPick: @unchecked Sendable {
    let provider: NSItemProvider
}

extension PickPresenter: @MainActor PHPickerViewControllerDelegate {
    func picker(_ picker: PHPickerViewController, didFinishPicking results: [PHPickerResult]) {
        guard let shown, shown.picker === picker, !shown.cloning else { return }
        // PHPicker leaves its view to its delegate; with no picks it is a cancel, as a swipe down is.
        picker.presentingViewController?.dismiss(animated: true)
        guard !results.isEmpty else { return ended(shown.token, nil) }
        placePhotos(results.map { PhotoPick(provider: $0.itemProvider) }, token: shown.token)
    }

    /// The picks loaded, made and cloned off the main thread, after the requests before (SerialWork); a cancel before
    /// the manifest leaves no clone, one after it takes the answer back, as for documents.
    private func placePhotos(_ picks: [PhotoPick], token: UInt64) {
        guard let photos, let shown else { return ended(token, nil) }
        self.shown?.cloning = true
        let id = shown.id, cancel = shown.cancel
        let taken = Array(picks.prefix(shown.most))
        work.run { [weak self] in
            let answer = await photos.answer(id: id, count: taken.count, cancelled: { cancel.isSet }) { i, folder in
                await Self.loaded(taken[i], into: folder, cancel: cancel)
            }
            let done = await MainActor.run { [weak self] in
                guard let self, self.shown?.token == token else { return false }
                self.ended(token, answer.picked)
                return true
            }
            if !done { photos.withdraw(answer, id: id) }
        }
    }

    /// One pick as a file in `folder`: a picture in a kind the guest serves when the provider has one, else as it is
    /// (PhotoClones makes it a JPEG), and only then a video, as a Live Photo registers its picture and its movie and a
    /// video no picture. The provider's file lasts only for its callback, so it is copied there, which APFS makes a
    /// clone.
    private nonisolated static func loaded(_ pick: PhotoPick, into folder: URL,
                                           cancel: Cancel) async -> PhotoClones.Loaded {
        let provider = pick.provider
        let registered = provider.registeredContentTypes
        func first(_ kinds: [UTType]) -> UTType? {
            kinds.first { kind in registered.contains { $0.conforms(to: kind) } }
        }
        let type = first([.jpeg, .png, .gif, .webP, .bmp]) ?? registered.first { $0.conforms(to: .image) }
            ?? first([.mpeg4Movie]) ?? registered.first { $0.conforms(to: .movie) }
        guard let type else { return .failed }
        let name = provider.suggestedName ?? "Photo"
        return await withCheckedContinuation { continuation in
            let progress = provider.loadFileRepresentation(for: type, openInPlace: false) { url, _, error in
                guard let url else {
                    let reason = error?.localizedDescription ?? "no file"
                    log.error("photo pick: not loaded: \(reason, privacy: .private(mask: .hash))")
                    return continuation.resume(returning: .failed)
                }
                let staged = folder.appending(path: UUID().uuidString).appendingPathExtension(url.pathExtension)
                do {
                    try FileManager.default.copyItem(at: url, to: staged)
                    continuation.resume(returning: .file(staged, name: name + "." + url.pathExtension))
                } catch let error as CocoaError where error.code == .fileWriteOutOfSpace {
                    continuation.resume(returning: .full)
                } catch {
                    continuation.resume(returning: .failed)
                }
            }
            _ = cancel.loading(progress)
        }
    }
}

extension PickPresenter: @MainActor UIDocumentPickerDelegate {
    func documentPicker(_ controller: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) {
        guard let shown, shown.picker === controller, !shown.cloning else { return }
        guard !urls.isEmpty else { return ended(shown.token, nil) }
        clone(urls, token: shown.token)
    }

    func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
        guard let shown, shown.picker === controller, !shown.cloning else { return }
        ended(shown.token, nil)
    }
}

extension PickPresenter: @MainActor UIAdaptivePresentationControllerDelegate {
    func presentationControllerDidDismiss(_ presentationController: UIPresentationController) {
        // By its picker: once dismissed, the picker's presentationController is no longer this one.
        guard let shown, let picker = shown.picker, presentationController.presentedViewController === picker,
              !shown.cloning
        else { return }
        ended(shown.token, nil)
    }
}

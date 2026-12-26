@preconcurrency import AVFoundation
import Darwin
import Foundation
import ImageIO
import Synchronization
import UniformTypeIdentifiers

/// The answer to a photo request (ADR-0057 step c, kind 5) on the iPhone. Each picture or video the user picked comes
/// as a file in the host's own staging folder, is made a kind the guest serves (guest_interface.h: jpg, jpeg, png,
/// gif, webp, bmp, mp4, webm and 3gp stay as they are; another picture, HEIC above all, becomes a JPEG, another video,
/// QuickTime above all, an MP4 of the same tracks), is cloned into ".minato/photos" below the app's data folder, and
/// is named in the manifest ".minato/picks/<ID>" with its width, height, duration, time taken and orientation, which
/// the guest, without decoders of its own for them, cannot find out. Its place (GPS tags, a video's location) is taken
/// out, as Android's media provider redacts it in the files its photo picker gives an app. As for the documents
/// (DocumentClones), the folders are opened from the data folder's descriptor without following a link, a clone is
/// made new (a failing fclonefileat, or a copy with O_EXCL), and the manifest goes to "<ID>.partial" and is renamed. A
/// pick that cannot be read or made is left out; a full disk ends the answer as a cancel. runtime/tools/pick_host.h is
/// the Mac's same host.
public final class PhotoClones: Sendable {
    /// What the picker gave for one pick: its file in the staging folder with the name the user's photo has, or
    /// nothing for a pick that could not be read, or a full disk.
    public enum Loaded: Sendable {
        case file(URL, name: String)
        case failed
        case full
    }

    /// One pick's manifest line without its name: the stored picture's or the video track's size, the duration (0 for
    /// a picture), the time taken in milliseconds since 1970 and the orientation in degrees, as Android's MediaStore
    /// columns give them.
    public struct Facts: Sendable, Equatable {
        public var width = 0
        public var height = 0
        public var durationMs: Int64 = 0
        public var takenMs: Int64 = 0
        public var orientation = 0
    }

    /// A clone in ".minato/photos" and its line.
    public struct Item: Sendable, Equatable {
        public let name: String
        public let facts: Facts

        /// The manifest's line (guest_interface.h): the name and the five numbers, tab-separated, "\n"-ended.
        var line: String {
            "\(name)\t\(facts.width)\t\(facts.height)\t\(facts.durationMs)\t\(facts.takenMs)\t\(facts.orientation)\n"
        }
    }

    /// An answer: the number of picks its manifest names, nil for a cancel, and the clones it made.
    public struct Answer: Sendable {
        public let picked: Int?
        let made: [Item]
    }

    private let dataFolder: URL
    private let staging: URL
    /// The staging folders emptied once in this process, before their first answer.
    private static let emptied = Mutex<Set<String>>([])
    /// The bytes free on the data folder's volume.
    private let freeSpace: @Sendable (URL) -> UInt64?

    /// `staging` is a folder of the host's own, which the guest cannot reach.
    public init(dataFolder: URL, staging: URL = FileManager.default.temporaryDirectory.appending(path: "photo-picks"),
                freeSpace: @escaping @Sendable (URL) -> UInt64? = PhotoClones.freeSpace) {
        self.dataFolder = dataFolder
        self.staging = staging
        self.freeSpace = freeSpace
    }

    /// The answer to request `id` with `count` picks, which `load` gives one by one into the staging folder it is
    /// passed: a cancel when there are none or more than the manifest takes, when none could be made, when the disk is
    /// full, or when `cancelled`, asked before each pick and before the manifest, says the guest no longer wants it; a
    /// cancel leaves none of the clones it made.
    public func answer(id: UInt64, count: Int, cancelled: @escaping @Sendable () -> Bool,
                       load: (Int, URL) async -> Loaded) async -> Answer {
        let none = Answer(picked: nil, made: [])
        guard (1...DocumentClones.pickLimit).contains(count) else { return none }
        // A process that was killed while it answered left the user's picks there.
        if Self.emptied.withLock({ $0.insert(staging.path).inserted }) {
            try? FileManager.default.removeItem(at: staging)
        }
        let folder = staging.appending(path: UUID().uuidString)
        guard (try? FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)) != nil else {
            return none
        }
        defer { try? FileManager.default.removeItem(at: folder) }
        var made: [Item] = []
        for i in 0..<count {
            guard !cancelled(), (freeSpace(dataFolder) ?? 0) >= DocumentClones.copyReserve else {
                discard(made)
                return none
            }
            let placed: Placed
            switch await load(i, folder) {
            case .file(let file, let name): placed = await place(file, name: name, in: folder, cancelled: cancelled)
            case .failed: placed = .failed
            case .full: placed = .full
            }
            switch placed {
            case .item(let item):
                made.append(item)
            case .failed:
                continue
            case .full:
                discard(made)
                return none
            }
        }
        guard !cancelled(), !made.isEmpty,
              DocumentClones.writeManifest(in: dataFolder, id: id, made.map(\.line).joined())
        else {
            discard(made)
            return none
        }
        return Answer(picked: made.count, made: made)
    }

    /// Takes back `answer` to request `id`, for a cancel that came once its manifest was written.
    public func withdraw(_ answer: Answer, id: UInt64) {
        guard answer.picked != nil else { return }
        discard(answer.made)
        guard let picks = open([".minato", "picks"], make: false) else { return }
        defer { close(picks) }
        unlinkat(picks, String(id), 0)
    }

    /// Removes the clones an answer that ends as a cancel made.
    func discard(_ items: [Item]) {
        guard !items.isEmpty, let photos = open([".minato", "photos"], make: false) else { return }
        defer { close(photos) }
        for item in items { unlinkat(photos, item.name, 0) }
    }

    /// A pick placed in ".minato/photos", or not.
    enum Placed: Equatable {
        case item(Item)
        case failed
        case full
    }

    /// One staged pick made a kind the guest serves without its place, its facts read (from the pick as the user has
    /// it) and its clone made in ".minato/photos"; `.failed` for one that cannot be made, `.full` for a full disk.
    func place(_ file: URL, name: String, in folder: URL, cancelled: @escaping @Sendable () -> Bool) async -> Placed {
        guard let kind = Self.kind(of: file) else { return .failed }
        // The guest names a pick by its clone's extension; Android's picker calls a JPEG ".jpg", also one in ".jpeg".
        var ext = file.pathExtension.lowercased() == "jpeg" ? "jpg" : file.pathExtension.lowercased()
        let isVideo = kind == .video || ["mp4", "webm", "3gp"].contains(ext)
        guard let facts = isVideo ? await Self.videoFacts(file) : Self.pictureFacts(file) else { return .failed }
        var made = file
        if isVideo {
            var export = kind == .video
            if !export, ext != "webm" { export = await Self.videoHasPlace(file) }
            if export {
                made = folder.appending(path: UUID().uuidString + ".mp4")
                ext = "mp4"
                guard await Self.mp4(from: file, to: made, cancelled: cancelled) else { return .failed }
            }
        } else {
            if kind == .picture {
                made = folder.appending(path: UUID().uuidString + ".jpg")
                ext = "jpg"
                guard Self.jpeg(from: file, to: made) else { return .failed }
            }
            if let without = Self.pictureWithoutPlace(made, in: folder) {
                made = without
            } else {
                // A kind ImageIO cannot write without its place (WebP) becomes a JPEG, which keeps none.
                let jpeg = folder.appending(path: UUID().uuidString + ".jpg")
                guard Self.jpeg(from: made, to: jpeg), let without = Self.pictureWithoutPlace(jpeg, in: folder)
                else { return .failed }
                made = without
                ext = "jpg"
            }
        }
        let stem = (name as NSString).deletingPathExtension
        let plain = DocumentClones.plainName(Array(((stem.isEmpty ? "Photo" : stem) + "." + ext).utf8))
        switch clone(made, as: plain) {
        case .item(let cloned): return .item(Item(name: cloned.name, facts: facts))
        case let other: return other
        }
    }

    /// Clones `file` into ".minato/photos" under the first free form of `plain` (DocumentClones.numbered), else copies
    /// it there when the disk leaves room; the item's facts are left to the caller.
    func clone(_ file: URL, as plain: String) -> Placed {
        guard let photos = open([".minato", "photos"], make: true) else { return .failed }
        defer { close(photos) }
        let source = Darwin.open(file.path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)
        guard source >= 0 else { return .failed }
        defer { close(source) }
        var status = stat()
        guard fstat(source, &status) == 0, status.st_mode & S_IFMT == S_IFREG else { return .failed }
        for n in 0..<10000 {
            let name = DocumentClones.numbered(plain, n)
            if fclonefileat(source, photos, name, UInt32(CLONE_NOFOLLOW)) == 0 {
                if DocumentClones.makePlain(name, in: photos) { return .item(Item(name: name, facts: Facts())) }
                unlinkat(photos, name, 0)
            } else if errno == EEXIST {
                continue
            } else if errno == ENOSPC {
                return .full
            }
            guard DocumentClones.fits(status.st_size, free: DocumentClones.freeSpace(photos) ?? 0) else { return .full }
            let copy = openat(photos, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0o644)
            if copy < 0 {
                if errno == EEXIST { continue }
                return errno == ENOSPC ? .full : .failed
            }
            let copied = DocumentClones.copy(from: source, to: copy) && fsync(copy) == 0
            let full = !copied && errno == ENOSPC
            close(copy)
            guard copied else {
                unlinkat(photos, name, 0)
                return full ? .full : .failed
            }
            return .item(Item(name: name, facts: Facts()))
        }
        return .failed
    }

    /// The folder `names` below the data folder, opened without following a link, made when `make` says so.
    private func open(_ names: [String], make: Bool) -> Int32? {
        var folder = Darwin.open(dataFolder.path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
        guard folder >= 0 else { return nil }
        for name in names {
            let found = make ? -1 : openat(folder, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)
            let next = make ? DocumentClones.openSub(folder, name) : found >= 0 ? found : nil
            close(folder)
            guard let next else { return nil }
            folder = next
        }
        return folder
    }

    /// What a staged file is: a kind the guest serves as it is, or a picture or video to be made one.
    enum Kind: Equatable {
        case kept, picture, video
    }

    /// The guest's kinds (PhotoManifest.mimeTypeOf) by the file's extension; any other picture or video by its type;
    /// nil for anything else.
    static func kind(of file: URL) -> Kind? {
        let ext = file.pathExtension.lowercased()
        if ["jpg", "jpeg", "png", "gif", "webp", "bmp", "mp4", "webm", "3gp"].contains(ext) { return .kept }
        guard let type = UTType(filenameExtension: ext) else { return nil }
        if type.conforms(to: .image) { return .picture }
        if type.conforms(to: .movie) { return .video }
        return nil
    }

    /// The picture's first image as a JPEG, its properties (orientation, dates) kept but its GPS tags, decoded by
    /// ImageIO from the file.
    static func jpeg(from source: URL, to target: URL) -> Bool {
        let options = [kCGImageSourceShouldCache: false] as CFDictionary
        guard let image = CGImageSourceCreateWithURL(source as CFURL, options), CGImageSourceGetCount(image) > 0,
              let out = CGImageDestinationCreateWithURL(target as CFURL, UTType.jpeg.identifier as CFString, 1, nil)
        else { return false }
        CGImageDestinationAddImageFromSource(out, image, CGImageSourceGetPrimaryImageIndex(image),
                                             [kCGImageDestinationLossyCompressionQuality: 0.9,
                                              kCGImagePropertyGPSDictionary: kCFNull as Any] as CFDictionary)
        return CGImageDestinationFinalize(out)
    }

    /// The video's tracks in an MP4, as they are (the passthrough), else encoded again when MP4 cannot hold them as
    /// they are, without its place and the other metadata that names the user (AVMetadataItemFilter.forSharing);
    /// false when neither works or `cancelled` stops it.
    static func mp4(from source: URL, to target: URL, cancelled: @escaping @Sendable () -> Bool) async -> Bool {
        for preset in [AVAssetExportPresetPassthrough, AVAssetExportPresetHighestQuality] {
            try? FileManager.default.removeItem(at: target)
            if await export(source, to: target, preset: preset, cancelled: cancelled) { return true }
            if cancelled() { return false }
        }
        return false
    }

    private static func export(_ source: URL, to target: URL, preset: String,
                               cancelled: @escaping @Sendable () -> Bool) async -> Bool {
        await withTaskGroup(of: Bool.self) { group in
            // The session lives in its task alone; a cancel ends that task, and with it the export.
            group.addTask {
                guard let session = AVAssetExportSession(asset: AVURLAsset(url: source), presetName: preset) else {
                    return false
                }
                session.metadataItemFilter = .forSharing()
                return (try? await session.export(to: target, as: .mp4)) != nil
            }
            group.addTask {
                while !cancelled() && !Task.isCancelled { try? await Task.sleep(for: .milliseconds(100)) }
                return false
            }
            let done = await group.next() ?? false
            group.cancelAll()
            return done && !cancelled()
        }
    }

    /// The picture without its place, the EXIF and XMP GPS tags: `file` itself when it has none, else a copy in
    /// `folder` in its own kind. A JPEG or HEIF keeps its coded image as it is and its other metadata
    /// (CGImageDestinationCopyImageSource with the metadata less the GPS tags; kCGImageMetadataShouldExcludeGPS drops
    /// a JPEG's whole EXIF, its orientation too, and leaves a PNG's GPS); a PNG, GIF or BMP is written again, every
    /// frame, which keeps every pixel. Nil when the place cannot be taken out in its kind.
    static func pictureWithoutPlace(_ file: URL, in folder: URL) -> URL? {
        let options = [kCGImageSourceShouldCache: false] as CFDictionary
        guard let source = CGImageSourceCreateWithURL(file as CFURL, options) else { return nil }
        guard hasPlace(source) else { return file }
        let target = folder.appending(path: UUID().uuidString).appendingPathExtension(file.pathExtension)
        let count = CGImageSourceGetCount(source)
        guard let type = CGImageSourceGetType(source), count > 0,
              let out = CGImageDestinationCreateWithURL(target as CFURL, type, count, nil) else { return nil }
        let written: Bool
        if [UTType.png, .gif, .bmp].contains(where: { UTType(type as String)?.conforms(to: $0) ?? false }) {
            let container = CGImageSourceCopyProperties(source, nil) as? [CFString: Any]
            if let gif = container?[kCGImagePropertyGIFDictionary] {
                CGImageDestinationSetProperties(out, [kCGImagePropertyGIFDictionary: gif] as CFDictionary)
            }
            for index in 0..<count {
                CGImageDestinationAddImageFromSource(out, source, index,
                                                     [kCGImagePropertyGPSDictionary: kCFNull as Any] as CFDictionary)
            }
            written = CGImageDestinationFinalize(out)
        } else {
            let primary = CGImageSourceGetPrimaryImageIndex(source)
            guard let metadata = CGImageSourceCopyMetadataAtIndex(source, primary, nil)
                    .flatMap({ CGImageMetadataCreateMutableCopy($0) }) else { return nil }
            var tags: [CFString] = []
            CGImageMetadataEnumerateTagsUsingBlock(metadata, nil, nil) { path, _ in
                if (path as String).hasPrefix("exif:GPS") { tags.append(path) }
                return true
            }
            for path in tags { CGImageMetadataRemoveTagWithPath(metadata, nil, path) }
            written = CGImageDestinationCopyImageSource(out, source, [kCGImageDestinationMetadata: metadata,
                                                                      kCGImageDestinationMergeMetadata: false]
                                                            as CFDictionary, nil)
        }
        guard written, let copy = CGImageSourceCreateWithURL(target as CFURL, options), !hasPlace(copy) else {
            unlink(target.path)
            return nil
        }
        return target
    }

    /// Whether the picture's first image names a place: EXIF's GPS tags or XMP's.
    static func hasPlace(_ source: CGImageSource) -> Bool {
        let index = CGImageSourceGetPrimaryImageIndex(source)
        if let properties = CGImageSourceCopyPropertiesAtIndex(source, index, nil) as? [CFString: Any],
           properties[kCGImagePropertyGPSDictionary] != nil {
            return true
        }
        guard let metadata = CGImageSourceCopyMetadataAtIndex(source, index, nil) else { return false }
        return [kCGImagePropertyGPSLatitude, kCGImagePropertyGPSLongitude].contains { key in
            CGImageMetadataCopyTagMatchingImageProperty(metadata, kCGImagePropertyGPSDictionary, key) != nil
        }
    }

    /// Whether the video names a place: a location in its QuickTime, MP4 or 3GPP metadata.
    static func videoHasPlace(_ file: URL) async -> Bool {
        guard let items = try? await AVURLAsset(url: file).load(.metadata) else { return false }
        return items.contains { item in
            item.commonKey == .commonKeyLocation
                || (item.identifier?.rawValue.lowercased().contains("location") ?? false)
                || (item.identifier?.rawValue.contains("xyz") ?? false)
        }
    }

    /// A picture's facts: its stored size, its EXIF orientation in degrees as MediaStore's orientation column on
    /// Android 15, a mirror counted by its turn alone (measured through the photo picker: 2 is 0, 4 is 180, 5 is 90, 7
    /// is 270), and when it was taken (EXIF's original time with its offset, else this device's time zone; else the
    /// file's time).
    static func pictureFacts(_ file: URL) -> Facts? {
        let options = [kCGImageSourceShouldCache: false] as CFDictionary
        guard let image = CGImageSourceCreateWithURL(file as CFURL, options),
              let properties = CGImageSourceCopyPropertiesAtIndex(image, CGImageSourceGetPrimaryImageIndex(image), nil)
                as? [CFString: Any],
              let width = properties[kCGImagePropertyPixelWidth] as? Int,
              let height = properties[kCGImagePropertyPixelHeight] as? Int
        else { return nil }
        var facts = Facts(width: width, height: height)
        switch properties[kCGImagePropertyOrientation] as? Int ?? 1 {
        case 3, 4: facts.orientation = 180
        case 5, 6: facts.orientation = 90
        case 7, 8: facts.orientation = 270
        default: facts.orientation = 0
        }
        let exif = properties[kCGImagePropertyExifDictionary] as? [CFString: Any]
        let tiff = properties[kCGImagePropertyTIFFDictionary] as? [CFString: Any]
        let taken = (exif?[kCGImagePropertyExifDateTimeOriginal] as? String).flatMap {
            exifTime($0, offset: exif?[kCGImagePropertyExifOffsetTimeOriginal] as? String)
        } ?? (tiff?[kCGImagePropertyTIFFDateTime] as? String).flatMap {
            exifTime($0, offset: exif?[kCGImagePropertyExifOffsetTime] as? String)
        }
        facts.takenMs = taken ?? fileTime(file)
        return bounded(facts)
    }

    /// A video's facts: its first video track's size before its turn, the turn in degrees, its length, and its
    /// creation time (else the file's).
    static func videoFacts(_ file: URL) async -> Facts? {
        let asset = AVURLAsset(url: file)
        guard let duration = try? await asset.load(.duration) else { return nil }
        var facts = Facts()
        let seconds = duration.seconds
        facts.durationMs = seconds.isFinite && seconds > 0 ? Int64((seconds * 1000).rounded()) : 0
        if let track = try? await asset.loadTracks(withMediaType: .video).first,
           let loaded = try? await track.load(.naturalSize, .preferredTransform) {
            let (size, turn) = loaded
            facts.width = Int(abs(size.width).rounded())
            facts.height = Int(abs(size.height).rounded())
            let degrees = Int((atan2(turn.b, turn.a) * 180 / .pi).rounded())
            facts.orientation = ((degrees % 360) + 360) % 360
            if ![0, 90, 180, 270].contains(facts.orientation) { facts.orientation = 0 }
        }
        let created = try? await asset.load(.creationDate)
        let date = try? await created?.load(.dateValue)
        facts.takenMs = date.map { Int64(($0.timeIntervalSince1970 * 1000).rounded()) } ?? fileTime(file)
        return bounded(facts)
    }

    /// EXIF's "yyyy:MM:dd HH:mm:ss" at `offset` ("+01:00"), else in this device's time zone, in milliseconds.
    static func exifTime(_ text: String, offset: String?) -> Int64? {
        let parts = text.split(whereSeparator: { $0 == ":" || $0 == " " }).compactMap { Int($0) }
        guard parts.count == 6, parts[0] > 0 else { return nil }
        var zone = TimeZone.current
        if let offset, offset.count == 6, let sign = offset.first, sign == "+" || sign == "-",
           let hours = Int(offset.dropFirst().prefix(2)), let minutes = Int(offset.suffix(2)),
           let fixed = TimeZone(secondsFromGMT: (sign == "-" ? -1 : 1) * (hours * 3600 + minutes * 60)) {
            zone = fixed
        }
        var calendar = Calendar(identifier: .gregorian)
        calendar.timeZone = zone
        let components = DateComponents(year: parts[0], month: parts[1], day: parts[2], hour: parts[3],
                                        minute: parts[4], second: parts[5])
        return calendar.date(from: components).map { Int64(($0.timeIntervalSince1970 * 1000).rounded()) }
    }

    /// The file's modification time in milliseconds, as the Mac's host takes it.
    static func fileTime(_ file: URL) -> Int64 {
        let date = (try? file.resourceValues(forKeys: [.contentModificationDateKey]))?.contentModificationDate
        return date.map { Int64(($0.timeIntervalSince1970 * 1000).rounded()) } ?? 0
    }

    /// The facts inside what the guest accepts (PhotoManifest): none negative, a side up to 2^20, a duration up to a
    /// year, a time up to 10^14 ms; an out-of-range value becomes 0.
    static func bounded(_ facts: Facts) -> Facts {
        var out = facts
        if !(0...(1 << 20)).contains(out.width) || !(0...(1 << 20)).contains(out.height) {
            out.width = 0
            out.height = 0
        }
        if !(0...365 * 24 * 3600 * 1000).contains(out.durationMs) { out.durationMs = 0 }
        if !(0...100_000_000_000_000).contains(out.takenMs) { out.takenMs = 0 }
        return out
    }

    /// The bytes free for the app on the volume of `folder`.
    @Sendable public static func freeSpace(_ folder: URL) -> UInt64? {
        var volume = statfs()
        guard statfs(folder.path, &volume) == 0 else { return nil }
        return UInt64(volume.f_bavail) * UInt64(volume.f_bsize)
    }
}

@preconcurrency import AVFoundation
import Foundation
import ImageIO
import Testing
import UniformTypeIdentifiers

@testable import APKSession

/// ADR-0057 step c on the iPhone: the photos and videos the user picks are made kinds the guest serves, cloned into
/// the app's ".minato/photos" and named in the manifest with their facts (guest_interface.h), on small files of the
/// test's own and the retriever fixture's video.
@Suite("PhotoClones")
final class PhotoClonesTests {
    let root: URL
    let data: URL
    let source: URL

    init() throws {
        root = FileManager.default.temporaryDirectory.appending(path: "photo-clones-\(UUID().uuidString)")
        data = root.appending(path: "data")
        source = root.appending(path: "source")
        for folder in [data, source] {
            try FileManager.default.createDirectory(at: folder, withIntermediateDirectories: true)
        }
    }

    deinit {
        try? FileManager.default.removeItem(at: root)
    }

    func photos(free: UInt64 = 1 << 40) -> PhotoClones {
        PhotoClones(dataFolder: data, staging: root.appending(path: "staging"), freeSpace: { _ in free })
    }

    /// A picture of `width` x `height` as `type`, with an EXIF orientation, original time and GPS tags when given.
    func picture(_ name: String, _ type: UTType, _ width: Int, _ height: Int, orientation: Int? = nil,
                 taken: (String, String)? = nil, place: Bool = false) throws -> URL {
        let url = source.appending(path: name)
        let space = CGColorSpaceCreateDeviceRGB()
        let context = try #require(CGContext(data: nil, width: width, height: height, bitsPerComponent: 8,
                                             bytesPerRow: 0, space: space,
                                             bitmapInfo: CGImageAlphaInfo.premultipliedLast.rawValue))
        context.setFillColor(red: 1, green: 0, blue: 0, alpha: 1)
        context.fill(CGRect(x: 0, y: 0, width: width, height: height))
        let image = try #require(context.makeImage())
        let out = try #require(CGImageDestinationCreateWithURL(url as CFURL, type.identifier as CFString, 1, nil))
        var properties: [CFString: Any] = [:]
        if let orientation { properties[kCGImagePropertyOrientation] = orientation }
        if let (time, offset) = taken {
            properties[kCGImagePropertyExifDictionary] = [kCGImagePropertyExifDateTimeOriginal: time,
                                                          kCGImagePropertyExifOffsetTimeOriginal: offset]
        }
        if place {
            properties[kCGImagePropertyGPSDictionary] = [kCGImagePropertyGPSLatitude: 35.4437,
                                                         kCGImagePropertyGPSLatitudeRef: "N",
                                                         kCGImagePropertyGPSLongitude: 139.638,
                                                         kCGImagePropertyGPSLongitudeRef: "E"]
        }
        CGImageDestinationAddImage(out, image, properties as CFDictionary)
        #expect(CGImageDestinationFinalize(out))
        return url
    }

    /// `file` staged as the picker's file is: copied into the answer's folder.
    func staged(_ file: URL, as name: String, into folder: URL) -> PhotoClones.Loaded {
        let copy = folder.appending(path: UUID().uuidString).appendingPathExtension(file.pathExtension)
        guard (try? FileManager.default.copyItem(at: file, to: copy)) != nil else { return .failed }
        return .file(copy, name: name)
    }

    func hasPlace(_ file: URL) throws -> Bool {
        PhotoClones.hasPlace(try #require(CGImageSourceCreateWithURL(file as CFURL, nil)))
    }

    func manifest(_ id: UInt64) -> String? {
        try? String(contentsOf: data.appending(path: ".minato/picks/\(id)"), encoding: .utf8)
    }

    func clones() -> [String] {
        ((try? FileManager.default.contentsOfDirectory(atPath: data.appending(path: ".minato/photos").path)) ?? [])
            .sorted()
    }

    /// A HEIC becomes a JPEG with its stored size, its turn and its EXIF time at its offset; a PNG stays a PNG, its
    /// time the file's; a JPEG stays the same coded image with its turn, a mirrored one (EXIF 7) at Android's 270, and
    /// ".JPEG" becomes ".jpg" as Android's picker names a JPEG; none keeps its GPS tags; a pick that cannot be read is
    /// left out; what a killed process left in the staging folder goes.
    @Test func picturesBecomeKindsTheGuestServesWithTheirFacts() async throws {
        let left = root.appending(path: "staging/killed/IMG_0002.HEIC")
        try FileManager.default.createDirectory(at: left.deletingLastPathComponent(), withIntermediateDirectories: true)
        try Data([1]).write(to: left)
        let time = ("2026:12:24 10:20:30", "+01:00")
        let heic = try picture("IMG_0001.HEIC", .heic, 64, 48, orientation: 6, taken: time, place: true)
        let png = try picture("red.png", .png, 2, 5, place: true)
        let jpg = try picture("IMG_0003.JPEG", .jpeg, 4, 3, orientation: 7, taken: time, place: true)
        #expect(try hasPlace(heic) && hasPlace(png) && hasPlace(jpg))
        let fileTime = Date(timeIntervalSince1970: 1_766_000_000.25)
        let answer = await photos().answer(id: 7, count: 4, cancelled: { false }) { i, folder in
            switch i {
            case 0: return self.staged(heic, as: "IMG_0001.HEIC", into: folder)
            case 1: return .failed
            case 3: return self.staged(jpg, as: "IMG_0003.JPEG", into: folder)
            default:
                let loaded = self.staged(png, as: "red.png", into: folder)
                if case .file(let file, _) = loaded {
                    try? FileManager.default.setAttributes([.modificationDate: fileTime], ofItemAtPath: file.path)
                }
                return loaded
            }
        }
        #expect(answer.picked == 3)
        #expect(manifest(7) == "IMG_0001.jpg\t64\t48\t0\t1798104030000\t90\n"
            + "red.png\t2\t5\t0\t1766000000250\t0\n" + "IMG_0003.jpg\t4\t3\t0\t1798104030000\t270\n")
        #expect(clones() == ["IMG_0001.jpg", "IMG_0003.jpg", "red.png"])
        let jpeg = try Data(contentsOf: data.appending(path: ".minato/photos/IMG_0001.jpg"))
        #expect(jpeg.prefix(2) == Data([0xFF, 0xD8]))
        let scan = { (bytes: Data) in bytes.firstRange(of: Data([0xFF, 0xDA])).map { Data(bytes[$0.lowerBound...]) } }
        let kept = data.appending(path: ".minato/photos/IMG_0003.jpg")
        #expect(try scan(Data(contentsOf: kept)) == scan(Data(contentsOf: jpg)))
        for (name, orientation) in [("IMG_0001.jpg", 6), ("IMG_0003.jpg", 7)] {
            let made = try #require(CGImageSourceCreateWithURL(data.appending(path: ".minato/photos/" + name) as CFURL,
                                                               nil))
            let properties = CGImageSourceCopyPropertiesAtIndex(made, 0, nil) as? [CFString: Any]
            #expect(properties?[kCGImagePropertyOrientation] as? Int == orientation)
        }
        for name in clones() { #expect(try !hasPlace(data.appending(path: ".minato/photos/" + name))) }
        #expect(!FileManager.default.fileExists(atPath: left.path))
    }

    /// A QuickTime movie becomes an MP4 of the same track, with the track's size before its turn, the turn and the
    /// length (the retriever fixture's tagged.mp4: 320 x 180, turned 90 degrees, 1068 ms); it and an MP4 lose their
    /// location.
    @Test func aMovieBecomesAnMp4WithItsFactsAndNoPlace() async throws {
        let fixture = URL(filePath: #filePath).deletingLastPathComponent().appending(
            path: "../../../../fixtures/apps/media-retriever-test/assets/tagged.mp4").standardizedFileURL
        let movie = source.appending(path: "clip.MOV")
        let session = try #require(AVAssetExportSession(asset: AVURLAsset(url: fixture),
                                                        presetName: AVAssetExportPresetPassthrough))
        try await session.export(to: movie, as: .mov)
        #expect(await PhotoClones.videoHasPlace(fixture))
        let answer = await photos().answer(id: 8, count: 2, cancelled: { false }) { i, folder in
            i == 0 ? self.staged(movie, as: "clip.MOV", into: folder)
                : self.staged(fixture, as: "tagged.mp4", into: folder)
        }
        #expect(answer.picked == 2)
        let lines = try #require(manifest(8)).split(separator: "\n")
        #expect(lines.count == 2)
        for (line, name) in zip(lines, ["clip.mp4", "tagged.mp4"]) {
            let fields = line.split(separator: "\t").map(String.init)
            #expect(fields.count == 6)
            #expect(fields[0] == name && fields[1] == "320" && fields[2] == "180" && fields[5] == "90")
            #expect((1000...1100).contains(Int(fields[3]) ?? 0))
            #expect((Int64(fields[4]) ?? 0) > 0)
            let mp4 = data.appending(path: ".minato/photos/" + name)
            #expect(try await AVURLAsset(url: mp4).load(.isReadable))
            #expect(await !PhotoClones.videoHasPlace(mp4))
        }
    }

    /// A cancel, a full disk and a link where ".minato/photos" should be each end as a cancel without a clone or a
    /// manifest, and nothing is written through the link.
    @Test func aCancelAFullDiskAndALinkLeaveNothing() async throws {
        let png = try picture("red.png", .png, 2, 2)
        let cancelled = Cancelled()
        let stopped = await photos().answer(id: 1, count: 2, cancelled: { cancelled.isSet }) { _, folder in
            defer { cancelled.set() }
            return self.staged(png, as: "red.png", into: folder)
        }
        #expect(stopped.picked == nil && manifest(1) == nil && clones().isEmpty)
        let full = await photos(free: 0).answer(id: 2, count: 1, cancelled: { false }) { _, folder in
            self.staged(png, as: "red.png", into: folder)
        }
        #expect(full.picked == nil && manifest(2) == nil && clones().isEmpty)
        let outside = root.appending(path: "outside")
        try FileManager.default.createDirectory(at: outside, withIntermediateDirectories: true)
        try? FileManager.default.removeItem(at: data.appending(path: ".minato/photos"))
        try FileManager.default.createDirectory(at: data.appending(path: ".minato"), withIntermediateDirectories: true)
        try FileManager.default.createSymbolicLink(at: data.appending(path: ".minato/photos"),
                                                   withDestinationURL: outside)
        let linked = await photos().answer(id: 3, count: 1, cancelled: { false }) { _, folder in
            self.staged(png, as: "red.png", into: folder)
        }
        #expect(linked.picked == nil && manifest(3) == nil)
        #expect(try FileManager.default.contentsOfDirectory(atPath: outside.path).isEmpty)
    }

    /// A flag the test's cancel sets from the load.
    final class Cancelled: @unchecked Sendable {
        private let lock = NSLock()
        private var value = false
        var isSet: Bool { lock.withLock { value } }
        func set() { lock.withLock { value = true } }
    }
}

import Foundation
import UIKit

/// Stores scaled JPEG last-session thumbnails for saved connections on disk,
/// backed by an in-memory `NSCache` and excluded from iCloud backups.
final class ThumbnailStore {
    static let maxPixelDimension: CGFloat = 640
    static let jpegQuality: CGFloat = 0.78

    let directory: URL
    private let cache = NSCache<NSString, UIImage>()
    private let ioLock = NSLock()

    init(directory: URL) {
        self.directory = directory
        self.cache.countLimit = 64
        prepareDirectory()
    }

    func fileURL(for connectionID: UUID) -> URL {
        directory.appendingPathComponent("\(connectionID.uuidString).jpg")
    }

    func image(for connectionID: UUID) -> UIImage? {
        ioLock.lock()
        defer { ioLock.unlock() }

        let key = connectionID.uuidString as NSString
        if let cached = cache.object(forKey: key) {
            return cached
        }
        let url = fileURL(for: connectionID)
        guard let data = try? Data(contentsOf: url),
              let decoded = UIImage(data: data)
        else {
            return nil
        }
        cache.setObject(decoded, forKey: key)
        return decoded
    }

    @discardableResult
    func save(_ image: UIImage, for connectionID: UUID) -> Bool {
        let resized = Self.downscale(image)
        guard let jpeg = resized.jpegData(compressionQuality: Self.jpegQuality), !jpeg.isEmpty else {
            return false
        }
        return saveJPEG(jpeg, decodedImage: resized, for: connectionID)
    }

    @discardableResult
    func saveJPEG(_ jpeg: Data, decodedImage: UIImage? = nil, for connectionID: UUID) -> Bool {
        guard !jpeg.isEmpty else { return false }
        ioLock.lock()
        defer { ioLock.unlock() }

        prepareDirectory()
        let url = fileURL(for: connectionID)
        do {
            try jpeg.write(to: url, options: .atomic)
        } catch {
            return false
        }
        let key = connectionID.uuidString as NSString
        if let decodedImage {
            cache.setObject(decodedImage, forKey: key)
        } else if let decoded = UIImage(data: jpeg) {
            cache.setObject(decoded, forKey: key)
        } else {
            cache.removeObject(forKey: key)
        }
        return true
    }

    func delete(for connectionID: UUID) {
        ioLock.lock()
        defer { ioLock.unlock() }

        cache.removeObject(forKey: connectionID.uuidString as NSString)
        try? FileManager.default.removeItem(at: fileURL(for: connectionID))
    }

    static func prepareJPEG(from image: UIImage, maxDimension: CGFloat = maxPixelDimension) -> (data: Data, image: UIImage)? {
        let resized = downscale(image, maxDimension: maxDimension)
        guard let data = resized.jpegData(compressionQuality: jpegQuality), !data.isEmpty else {
            return nil
        }
        return (data, resized)
    }

    static func downscale(_ image: UIImage, maxDimension: CGFloat = maxPixelDimension) -> UIImage {
        let pixelWidth: CGFloat
        let pixelHeight: CGFloat
        if let cg = image.cgImage {
            pixelWidth = CGFloat(cg.width)
            pixelHeight = CGFloat(cg.height)
        } else {
            pixelWidth = image.size.width * image.scale
            pixelHeight = image.size.height * image.scale
        }
        let longest = max(pixelWidth, pixelHeight)
        guard longest > 0, maxDimension > 0 else { return image }

        let scale = min(1.0, maxDimension / longest)
        let targetSize = CGSize(
            width: max(1, floor(pixelWidth * scale)),
            height: max(1, floor(pixelHeight * scale))
        )
        let format = UIGraphicsImageRendererFormat()
        format.scale = 1
        format.opaque = true
        return UIGraphicsImageRenderer(size: targetSize, format: format).image { _ in
            image.draw(in: CGRect(origin: .zero, size: targetSize))
        }
    }

    private func prepareDirectory() {
        var dirURL = directory
        try? FileManager.default.createDirectory(at: dirURL, withIntermediateDirectories: true)
        var values = URLResourceValues()
        values.isExcludedFromBackup = true
        try? dirURL.setResourceValues(values)
    }
}

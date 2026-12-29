import CoreGraphics
import Foundation

enum CoordinateMapper {
    struct AppleHPDisplay: Equatable {
        let width: Int
        let height: Int
        let density: Int
        let maxSide: Int

        var isValid: Bool { width > 0 && height > 0 }
    }

    private static let minLongSide = 800.0
    private static let minShortSide = 525.0
    private static let maxLongSide = 3840
    private static let maxShortSide = 2160

    /// Port of `AppleHpSession::displayFor` from desktop Jemmina.
    static func appleHPDisplayFor(
        pixels: CGSize,
        scale: CGFloat,
        largestScreenSide: Int
    ) -> AppleHPDisplay {
        guard pixels.width > 1, pixels.height > 1 else {
            return AppleHPDisplay(width: 0, height: 0, density: 1, maxSide: 0)
        }
        let density = scale >= 2 ? 2 : 1
        let width = Double(pixels.width) / Double(density)
        let height = Double(pixels.height) / Double(density)
        var grow = 1.0
        if max(width, height) < minLongSide {
            grow = max(grow, minLongSide / max(width, height))
        }
        if min(width, height) < minShortSide {
            grow = max(grow, minShortSide / min(width, height))
        }
        grow = min(
            grow,
            min(
                Double(maxLongSide) / Double(density) / max(width, height),
                Double(maxShortSide) / Double(density) / min(width, height)
            )
        )

        var outW = Int(floor(width * grow + 0.001))
        var outH = Int(floor(height * grow + 0.001))
        let landscape = width >= height
        var minW = Int(landscape ? minLongSide : minShortSide)
        var minH = Int(landscape ? minShortSide : minLongSide)
        let maxW = (landscape ? maxLongSide : maxShortSide) / density
        let maxH = (landscape ? maxShortSide : maxLongSide) / density
        if density == 1 {
            outW &= ~1
            outH &= ~1
            minW = (minW + 1) & ~1
            minH = (minH + 1) & ~1
        }
        outW = min(max(outW, minW), maxW)
        outH = min(max(outH, minH), maxH)
        let maxSide = min(maxLongSide, max(largestScreenSide, max(outW, outH) * density))
        return AppleHPDisplay(width: outW, height: outH, density: density, maxSide: maxSide)
    }

    static func clampNormalized(_ point: CGPoint) -> CGPoint {
        CGPoint(
            x: min(max(point.x, 0), 1),
            y: min(max(point.y, 0), 1)
        )
    }

    /// Returns normalized 0..1 coordinates only when `contentPoint` falls inside `videoRect`,
    /// returning `nil` for taps in letterbox/pillarbox margins.
    static func normalizedPointIfInside(_ contentPoint: CGPoint, in videoRect: CGRect) -> CGPoint? {
        guard videoRect.width > 0, videoRect.height > 0, videoRect.contains(contentPoint) else {
            return nil
        }
        return clampNormalized(
            CGPoint(
                x: (contentPoint.x - videoRect.minX) / videoRect.width,
                y: (contentPoint.y - videoRect.minY) / videoRect.height
            )
        )
    }

    /// Maps normalized 0..1 coordinates to AppleHP framebuffer point coordinates.
    static func appleHPPoint(normalized: CGPoint, framebuffer: CGSize) -> (x: Int32, y: Int32) {
        guard framebuffer.width > 0, framebuffer.height > 0 else { return (0, 0) }
        let n = clampNormalized(normalized)
        let maxX = max(0, Int(framebuffer.width) - 1)
        let maxY = max(0, Int(framebuffer.height) - 1)
        let x = min(max(Int((n.x * framebuffer.width).rounded(.towardZero)), 0), maxX)
        let y = min(max(Int((n.y * framebuffer.height).rounded(.towardZero)), 0), maxY)
        return (Int32(x), Int32(y))
    }

    /// Maps normalized 0..1 coordinates to gliff logical coordinates:
    /// `width / (scale_milli / 1000)` and `height / (scale_milli / 1000)`.
    static func gliffPoint(
        normalized: CGPoint,
        streamWidth: Int,
        streamHeight: Int,
        scaleMilli: Int
    ) -> (x: Double, y: Double) {
        guard streamWidth > 0, streamHeight > 0 else { return (0, 0) }
        let n = clampNormalized(normalized)
        let scale = scaleMilli > 0 ? Double(scaleMilli) / 1000.0 : 1.0
        let logicalW = Double(streamWidth) / scale
        let logicalH = Double(streamHeight) / scale
        return (n.x * logicalW, n.y * logicalH)
    }

    /// Computes aspect-fit video rect inside `container`.
    static func aspectFitRect(videoSize: CGSize, in container: CGRect) -> CGRect {
        guard videoSize.width > 0, videoSize.height > 0,
              container.width > 0, container.height > 0 else {
            return container
        }
        let scale = min(container.width / videoSize.width, container.height / videoSize.height)
        let w = videoSize.width * scale
        let h = videoSize.height * scale
        return CGRect(
            x: container.midX - w / 2,
            y: container.midY - h / 2,
            width: w,
            height: h
        )
    }

    /// Computes contentView pan translation so the normalized cursor stays visible
    /// inside `bounds` when zoomed (`zoom` in 1...4).
    static func followOffset(
        normalizedCursor: CGPoint,
        currentOffset: CGPoint,
        baseVideoRect: CGRect,
        viewportSize: CGSize,
        zoom: CGFloat,
        edgeMargin: CGFloat = 36
    ) -> CGPoint {
        guard zoom > 1.001, baseVideoRect.width > 0, baseVideoRect.height > 0 else {
            return .zero
        }
        let n = clampNormalized(normalizedCursor)
        let center = CGPoint(x: viewportSize.width / 2, y: viewportSize.height / 2)
        // Cursor position in unzoomed contentView space:
        let localX = baseVideoRect.minX + n.x * baseVideoRect.width
        let localY = baseVideoRect.minY + n.y * baseVideoRect.height
        // Screen position with zoom around viewport center + currentOffset:
        let screenX = center.x + (localX - center.x) * zoom + currentOffset.x
        let screenY = center.y + (localY - center.y) * zoom + currentOffset.y

        var offset = currentOffset
        let marginX = min(edgeMargin, viewportSize.width * 0.25)
        let marginY = min(edgeMargin, viewportSize.height * 0.25)

        if screenX < marginX {
            offset.x += (marginX - screenX)
        } else if screenX > viewportSize.width - marginX {
            offset.x -= (screenX - (viewportSize.width - marginX))
        }
        if screenY < marginY {
            offset.y += (marginY - screenY)
        } else if screenY > viewportSize.height - marginY {
            offset.y -= (screenY - (viewportSize.height - marginY))
        }

        // Clamp offset so scaled video rect cannot be panned off-screen.
        let scaledW = baseVideoRect.width * zoom
        let scaledH = baseVideoRect.height * zoom
        let maxOffsetX = max(0, (scaledW - viewportSize.width) / 2)
        let maxOffsetY = max(0, (scaledH - viewportSize.height) / 2)
        offset.x = min(max(offset.x, -maxOffsetX), maxOffsetX)
        offset.y = min(max(offset.y, -maxOffsetY), maxOffsetY)
        return offset
    }
}

/// Counts rapid consecutive clicks for AppleHP (400 ms window, 10 px Manhattan radius, max 3).
struct ClickCounter {
    private var lastButton: Int32 = 0
    private var lastX: Int32 = 0
    private var lastY: Int32 = 0
    private var lastTime: TimeInterval = -1
    private var count: Int32 = 0

    mutating func registerPress(button: Int32, x: Int32, y: Int32, now: TimeInterval) -> Int32 {
        let withinTime = lastTime >= 0 && (now - lastTime) <= 0.4
        let dist = abs(x - lastX) + abs(y - lastY)
        let again = button == lastButton && withinTime && dist <= 10
        count = again && count < 3 ? count + 1 : 1
        lastButton = button
        lastX = x
        lastY = y
        lastTime = now
        return count
    }

    mutating func reset() {
        lastButton = 0
        lastTime = -1
        count = 0
    }
}

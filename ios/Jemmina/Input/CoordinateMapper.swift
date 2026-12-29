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

    /// Port of `RdpSession::desktopSizeFor` from desktop Jemmina:
    /// clamps within 200..8192, rounds width down to even, and scales down proportionally
    /// if the server caps total desktop area.
    static func rdpDesktopSizeFor(pixels: CGSize, maxArea: UInt64 = 0) -> CGSize {
        guard pixels.width >= 2, pixels.height >= 2 else {
            return CGSize(width: 1280, height: 800)
        }
        var width = min(max(Int(pixels.width), 200), 8192) & ~1
        var height = min(max(Int(pixels.height), 200), 8192)
        if maxArea > 0, UInt64(width) * UInt64(height) > maxArea {
            let factor = sqrt(Double(maxArea) / Double(UInt64(width) * UInt64(height)))
            width = min(max(Int(floor(Double(width) * factor)) & ~1, 200), 8192)
            height = min(max(Int(floor(Double(height) * factor)), 200), 8192)
            if UInt64(width) * UInt64(height) > maxArea {
                width = min(max(Int(maxArea / UInt64(height)) & ~1, 200), 8192)
            }
            if UInt64(width) * UInt64(height) > maxArea {
                height = min(max(Int(maxArea / UInt64(width)), 200), 8192)
            }
        }
        return CGSize(width: width, height: height)
    }

    /// Computes the effective Windows RDP `DesktopScaleFactor` (1.0...2.0 in 0.25 steps).
    /// When `override` is `.auto`, @3x iPhones keep a usable logical desktop (150% on standard iPhones)
    /// while large iPads stay at 200%.
    static func rdpScaleFor(
        pixels: CGSize,
        displayScale: CGFloat,
        override: RdpDisplayScale = .auto
    ) -> CGFloat {
        if let fixed = override.scaleFactor {
            return fixed
        }
        let clampedDisplay = max(displayScale, 1.0)
        guard pixels.width >= 2, pixels.height >= 2 else {
            return min(floor(clampedDisplay * 4.0 + 1e-6) / 4.0, 2.0)
        }
        let shortSide = min(pixels.width, pixels.height)
        let longSide = max(pixels.width, pixels.height)
        let raw = min(clampedDisplay, 2.0, shortSide / 720.0, longSide / 1024.0)
        let stepped = floor(raw * 4.0 + 1e-6) / 4.0
        return min(max(stepped, 1.0), 2.0)
    }

    /// Maps normalized 0..1 coordinates to RDP desktop pixel coordinates.
    static func rdpPoint(normalized: CGPoint, desktop: CGSize) -> (x: Int32, y: Int32) {
        appleHPPoint(normalized: normalized, framebuffer: desktop)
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

    /// Aspect-fit rect snapped to the device pixel grid, so a framebuffer whose pixel size matches
    /// `container` is displayed 1:1 instead of being resampled.
    static func pixelAlignedFitRect(videoSize: CGSize, in container: CGRect, displayScale: CGFloat) -> CGRect {
        let fit = aspectFitRect(videoSize: videoSize, in: container)
        let scale = max(displayScale, 1)
        return CGRect(
            x: (fit.minX * scale).rounded() / scale,
            y: (fit.minY * scale).rounded() / scale,
            width: (fit.width * scale).rounded() / scale,
            height: (fit.height * scale).rounded() / scale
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

        return clampedOffset(offset, baseVideoRect: baseVideoRect, viewportSize: viewportSize, zoom: zoom)
    }

    /// Clamps a contentView pan translation so the scaled video rect cannot be panned off-screen.
    static func clampedOffset(
        _ offset: CGPoint,
        baseVideoRect: CGRect,
        viewportSize: CGSize,
        zoom: CGFloat
    ) -> CGPoint {
        guard zoom > 1.001, baseVideoRect.width > 0, baseVideoRect.height > 0 else {
            return .zero
        }
        return CGPoint(
            x: clampPan(
                offset.x, minEdge: baseVideoRect.minX, maxEdge: baseVideoRect.maxX,
                center: viewportSize.width / 2, viewport: viewportSize.width, zoom: zoom
            ),
            y: clampPan(
                offset.y, minEdge: baseVideoRect.minY, maxEdge: baseVideoRect.maxY,
                center: viewportSize.height / 2, viewport: viewportSize.height, zoom: zoom
            )
        )
    }

    /// Pan translation that keeps the content which was under `startCentroid` (at `startZoom` and
    /// `startOffset`) under `centroid` at `zoom`, so a pinch zooms and pans around the fingers.
    /// Points are in view coordinates; the result is not clamped.
    static func pinchOffset(
        startOffset: CGPoint,
        startZoom: CGFloat,
        zoom: CGFloat,
        startCentroid: CGPoint,
        centroid: CGPoint,
        viewportSize: CGSize
    ) -> CGPoint {
        guard startZoom > 0 else { return startOffset }
        let center = CGPoint(x: viewportSize.width / 2, y: viewportSize.height / 2)
        let ratio = zoom / startZoom
        return CGPoint(
            x: centroid.x - center.x - (startCentroid.x - center.x - startOffset.x) * ratio,
            y: centroid.y - center.y - (startCentroid.y - center.y - startOffset.y) * ratio
        )
    }

    /// Clamps a pan offset on one axis against the scaled edges of a video rect that is not
    /// necessarily centered in the viewport: a scaled rect larger than the viewport keeps covering
    /// it, a smaller one stays inside it at the position closest to unpanned.
    private static func clampPan(
        _ offset: CGFloat,
        minEdge: CGFloat,
        maxEdge: CGFloat,
        center: CGFloat,
        viewport: CGFloat,
        zoom: CGFloat
    ) -> CGFloat {
        // Offsets that put the scaled min edge at 0 and the scaled max edge at the viewport end.
        let toMin = -(center + (minEdge - center) * zoom)
        let toMax = viewport - (center + (maxEdge - center) * zoom)
        if toMax <= toMin {
            return min(max(offset, toMax), toMin)
        }
        return min(max(0, toMin), toMax)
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

/// Puts a quick repeat tap on the spot of the tap before it. Two finger taps rarely land on the same pixel,
/// and the remote only counts a double click when its clicks do (400 ms window, 24 pt radius).
struct TapStabilizer {
    private var lastViewPoint: CGPoint = .zero
    private var lastNormalized: CGPoint = .zero
    private var lastTime: TimeInterval = -1

    /// Returns the normalized position to click for a tap at `viewPoint` that maps to `normalized`.
    mutating func register(normalized: CGPoint, viewPoint: CGPoint, now: TimeInterval) -> CGPoint {
        let withinTime = lastTime >= 0 && (now - lastTime) <= 0.4
        let dist = hypot(viewPoint.x - lastViewPoint.x, viewPoint.y - lastViewPoint.y)
        if !(withinTime && dist <= 24) {
            lastViewPoint = viewPoint
            lastNormalized = normalized
        }
        lastTime = now
        return lastNormalized
    }
}

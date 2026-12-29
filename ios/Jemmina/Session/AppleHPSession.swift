import AppleHPBridge
import CoreGraphics
import Foundation
import UIKit

final class AppleHPSession: RemoteSession {
    static let maxClipboardPNGBytes = 16 * 1024 * 1024
    let kind: ConnectionKind = .mac
    weak var delegate: RemoteSessionDelegate?
    let videoPipeline: VideoDisplayPipeline
    private let audioPipeline = AudioPlaybackPipeline()

    var isAudioMuted: Bool {
        get { audioPipeline.isMuted }
        set { audioPipeline.isMuted = newValue }
    }

    private let connection: Connection
    private let password: String
    private let queue = DispatchQueue(label: "org.jemmina.ios.applehp")

    private var handle: UInt64 = 0
    private var retainedSelf: Unmanaged<AppleHPSession>?
    private var stopping = false
    private var ended = false
    private var reachedLogin = false
    private var wasConnected = false

    private var framebufferSize: CGSize = CGSize(width: 1280, height: 800)
    private var lastDisplay = CoordinateMapper.AppleHPDisplay(width: 0, height: 0, density: 2, maxSide: 0)
    private var pendingViewport: (pixels: CGSize, scale: CGFloat, largestScreenSide: Int)?
    private var currentButtons: PointerButtons = []
    private var lastNormalized: CGPoint = CGPoint(x: 0.5, y: 0.5)
    private var clickCounter = ClickCounter()
    private var pressedKeys: Set<UInt32> = []
    private var resizeWorkItem: DispatchWorkItem?
    private var currentCursor = CursorState.defaultArrow

    init(connection: Connection, password: String, videoPipeline: VideoDisplayPipeline) {
        self.connection = connection
        self.password = password
        self.videoPipeline = videoPipeline
        self.videoPipeline.onRequestKeyframe = { [weak self] in
            self?.requestKeyframe()
        }
    }

    deinit {
        disconnect()
    }

    func connect(viewportPixels: CGSize, scale: CGFloat, largestScreenSide: Int) {
        queue.async { [weak self] in
            guard let self, self.handle == 0 else { return }
            self.stopping = false
            self.ended = false
            self.reachedLogin = false
            self.wasConnected = false
            self.pendingViewport = (viewportPixels, scale, largestScreenSide)
            self.currentButtons = []
            self.clickCounter.reset()
            self.pressedKeys.removeAll()
            self.videoPipeline.reset()
            self.audioPipeline.reset()

            self.notifyState(.connecting)

            let display = CoordinateMapper.appleHPDisplayFor(
                pixels: viewportPixels,
                scale: max(scale, 2.0),
                largestScreenSide: largestScreenSide
            )
            self.lastDisplay = display
            if display.isValid {
                self.framebufferSize = CGSize(width: display.width, height: display.height)
            }

            let retained = Unmanaged.passRetained(self)
            self.retainedSelf = retained

            var callbacks = AppleHPCallbacks()
            callbacks.userdata = retained.toOpaque()
            callbacks.on_state = { userdata, state, errorCode, message in
                guard let userdata else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let text = message.map { String(cString: $0) } ?? ""
                session.handleStateCallback(state: state, errorCode: errorCode, message: text)
            }
            callbacks.on_resize = { userdata, width, height in
                guard let userdata else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                session.handleResizeCallback(width: Int(width), height: Int(height))
            }
            callbacks.on_video_format = { userdata, codec, bands, height, chroma, hdr, paramSets, size in
                guard let userdata, let paramSets, size > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let data = Data(bytes: paramSets, count: Int(size))
                let mapped: VideoDisplayPipeline.Codec =
                    (codec == Int32(APPLEHP_CODEC_H264)) ? .h264 : .hevc
                session.videoPipeline.configureAppleHP(codec: mapped, lengthPrefixedParameterSets: data)
            }
            callbacks.on_video_unit = { userdata, data, size, _, _, sync, _, _, _, _, discontinuity in
                guard let userdata, let data, size > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                session.videoPipeline.enqueueAppleHPUnit(
                    bytes: data,
                    length: Int(size),
                    isSync: sync != 0,
                    discontinuity: discontinuity != 0
                )
            }
            callbacks.on_media_stopped = { userdata, errorCode, message in
                guard let userdata else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let text = message.map { String(cString: $0) } ?? ""
                session.handleMediaStopped(errorCode: errorCode, message: text)
            }
            callbacks.on_clipboard_text = { userdata, text, len in
                guard let userdata, let text, len > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let data = Data(bytes: text, count: Int(len))
                if let str = String(data: data, encoding: .utf8) {
                    DispatchQueue.main.async { [weak session] in
                        guard let session else { return }
                        session.delegate?.session(session, didReceiveClipboardText: str)
                    }
                }
            }
            callbacks.on_clipboard_png = { userdata, data, len in
                guard let userdata, let data, len > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let png = Data(bytes: data, count: Int(len))
                DispatchQueue.main.async { [weak session] in
                    guard let session else { return }
                    session.delegate?.session(session, didReceiveClipboardImage: png)
                }
            }
            callbacks.on_audio_format = { userdata, formatID, sampleRate, channels, framesPerPacket, cookie, cookieLen in
                guard let userdata, let cookie, cookieLen > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let cookieData = Data(bytes: cookie, count: Int(cookieLen))
                session.audioPipeline.configure(
                    formatID: formatID,
                    sampleRate: Int(sampleRate),
                    channels: Int(channels),
                    framesPerPacket: Int(framesPerPacket),
                    cookie: cookieData
                )
            }
            callbacks.on_audio_packet = { userdata, data, len in
                guard let userdata, let data, len > 0 else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                session.audioPipeline.enqueuePacket(bytes: data, length: Int(len))
            }
            callbacks.on_file_transfer = nil

            callbacks.on_cursor = { userdata, width, height, hotX, hotY, pixels, pixelsLen in
                guard let userdata else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                var image: CGImage?
                if width > 0, height > 0, let pixels, pixelsLen >= width * height * 4 {
                    let count = Int(width * height * 4)
                    let copied = Data(bytes: pixels, count: count)
                    image = AppleHPSession.makeBGRAImage(data: copied, width: Int(width), height: Int(height))
                }
                let hotspot = CGPoint(x: Int(hotX), y: Int(hotY))
                session.queue.async { [weak session] in
                    guard let session else { return }
                    session.currentCursor.image = image
                    session.currentCursor.hotspot = hotspot
                    let cursor = session.currentCursor
                    DispatchQueue.main.async { [weak session] in
                        guard let session else { return }
                        session.delegate?.session(session, didUpdateCursor: cursor)
                    }
                }
            }
            callbacks.on_cursor_visible = { userdata, visible in
                guard let userdata else { return }
                let session = Unmanaged<AppleHPSession>.fromOpaque(userdata).takeUnretainedValue()
                let isVisible = visible != 0
                session.queue.async { [weak session] in
                    guard let session else { return }
                    session.currentCursor.visible = isVisible
                    let cursor = session.currentCursor
                    DispatchQueue.main.async { [weak session] in
                        guard let session else { return }
                        session.delegate?.session(session, didUpdateCursor: cursor)
                    }
                }
            }

            var errBuf = [CChar](repeating: 0, count: 256)
            let created: UInt64 = self.connection.host.withCString { cHost in
                self.connection.username.withCString { cUser in
                    self.password.withCString { cPass in
                        applehp_session_create(
                            cHost,
                            Int32(self.connection.effectivePort),
                            cUser,
                            cPass,
                            Int32(display.width),
                            Int32(display.height),
                            Double(display.density),
                            Int32(display.maxSide),
                            Int32(display.maxSide),
                            0, // prefer444 = 0
                            callbacks,
                            &errBuf,
                            Int32(errBuf.count)
                        )
                    }
                }
            }

            if created == 0 {
                let errMsg = String(cString: errBuf)
                self.retainedSelf?.release()
                self.retainedSelf = nil
                self.notifyState(.disconnected(error: errMsg.isEmpty ? "Could not start Mac session." : errMsg))
                return
            }

            self.handle = created
        }
    }

    func disconnect() {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopping = true
            self.ended = true
            self.resizeWorkItem?.cancel()
            self.resizeWorkItem = nil
            self.videoPipeline.invalidate()
            self.audioPipeline.invalidate()
            self.releaseAllInputsLocked()
            self.destroyHandleLocked()
            self.notifyState(.disconnected(error: nil))
        }
    }

    func sendPointer(normalized: CGPoint, buttons: PointerButtons) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            self.sendPointerLocked(normalized: normalized, buttons: buttons)
        }
    }

    func sendScroll(normalized: CGPoint, deltaX: Double, deltaY: Double, stopped: Bool) {
        if stopped { return }
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            self.lastNormalized = CoordinateMapper.clampNormalized(normalized)
            let pt = CoordinateMapper.appleHPPoint(normalized: self.lastNormalized, framebuffer: self.framebufferSize)
            // AppleHP positive Y scrolls up.
            applehp_send_scroll(self.handle, pt.x, pt.y, deltaX, deltaY)
        }
    }

    func sendKey(evdev: UInt32, down: Bool, shifted: Bool) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            self.sendKeyLocked(evdev: evdev, down: down, shifted: shifted)
        }
    }

    func sendClipboardText(_ text: String) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let utf8 = Array(text.utf8)
            utf8.withUnsafeBytes { raw in
                let ptr = raw.baseAddress?.assumingMemoryBound(to: CChar.self)
                if let ptr {
                    applehp_send_clipboard_text(self.handle, ptr, Int32(utf8.count))
                } else {
                    var empty: CChar = 0
                    applehp_send_clipboard_text(self.handle, &empty, 0)
                }
            }
        }
    }

    func sendClipboardImage(_ pngData: Data) {
        guard !pngData.isEmpty, pngData.count <= Self.maxClipboardPNGBytes else { return }
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            pngData.withUnsafeBytes { raw in
                guard let ptr = raw.baseAddress?.assumingMemoryBound(to: UInt8.self) else { return }
                applehp_send_clipboard_png(self.handle, ptr, Int32(pngData.count))
            }
        }
    }

    func updateViewport(pixels: CGSize, scale: CGFloat, largestScreenSide: Int) {
        queue.async { [weak self] in
            guard let self, self.handle != 0, !self.ended else { return }
            self.pendingViewport = (pixels, scale, largestScreenSide)
            guard self.wasConnected else { return }
            self.resizeWorkItem?.cancel()
            let item = DispatchWorkItem { [weak self] in
                guard let self, self.handle != 0, !self.ended, self.wasConnected else { return }
                self.applyPendingViewportLocked()
            }
            self.resizeWorkItem = item
            // 300ms debounce on rotation / viewport resize.
            self.queue.asyncAfter(deadline: .now() + .milliseconds(300), execute: item)
        }
    }

    private func applyPendingViewportLocked() {
        guard let pending = pendingViewport else { return }
        let display = CoordinateMapper.appleHPDisplayFor(
            pixels: pending.pixels,
            scale: max(pending.scale, 2.0),
            largestScreenSide: pending.largestScreenSide
        )
        guard display.isValid, display != lastDisplay else { return }
        lastDisplay = display
        applehp_set_virtual_display(
            handle,
            Int32(display.width),
            Int32(display.height),
            Double(display.density),
            Int32(display.maxSide),
            Int32(display.maxSide)
        )
    }

    func releaseAllInputs() {
        queue.async { [weak self] in
            self?.releaseAllInputsLocked()
        }
    }

    // MARK: - Private (queue-isolated)

    private func requestKeyframe() {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            applehp_request_keyframe(self.handle)
        }
    }

    private func sendPointerLocked(normalized: CGPoint, buttons: PointerButtons) {
        lastNormalized = CoordinateMapper.clampNormalized(normalized)
        let pt = CoordinateMapper.appleHPPoint(normalized: lastNormalized, framebuffer: framebufferSize)
        var mask: Int32 = 0
        if buttons.contains(.left) { mask |= Int32(APPLEHP_BUTTON_LEFT) }
        if buttons.contains(.middle) { mask |= Int32(APPLEHP_BUTTON_MIDDLE) }
        if buttons.contains(.right) { mask |= Int32(APPLEHP_BUTTON_RIGHT) }

        let prevMask = buttonMask(currentButtons)
        let newlyPressed = mask & ~prevMask
        var clicks: Int32 = 0
        if newlyPressed != 0 {
            clicks = clickCounter.registerPress(
                button: newlyPressed,
                x: pt.x,
                y: pt.y,
                now: CFAbsoluteTimeGetCurrent()
            )
        }
        currentButtons = buttons
        applehp_send_pointer(handle, pt.x, pt.y, mask, clicks)
    }

    private func buttonMask(_ buttons: PointerButtons) -> Int32 {
        var mask: Int32 = 0
        if buttons.contains(.left) { mask |= Int32(APPLEHP_BUTTON_LEFT) }
        if buttons.contains(.middle) { mask |= Int32(APPLEHP_BUTTON_MIDDLE) }
        if buttons.contains(.right) { mask |= Int32(APPLEHP_BUTTON_RIGHT) }
        return mask
    }

    private func sendKeyLocked(evdev: UInt32, down: Bool, shifted: Bool) {
        if down {
            pressedKeys.insert(evdev)
        } else {
            pressedKeys.remove(evdev)
        }
        let keysym = KeyMap.evdevToX11Keysym(evdev, shifted: shifted)
        if let macCode = KeyMap.evdevToMacKeycode(evdev) {
            applehp_send_keycode(handle, macCode, Int32(APPLEHP_KEYBOARD_ANSI), keysym, down ? 1 : 0)
        } else if keysym != 0 {
            applehp_send_key(handle, keysym, down ? 1 : 0)
        }
    }

    private func releaseAllInputsLocked() {
        guard handle != 0 else {
            pressedKeys.removeAll()
            currentButtons = []
            return
        }
        for key in pressedKeys {
            let keysym = KeyMap.evdevToX11Keysym(key, shifted: false)
            if let macCode = KeyMap.evdevToMacKeycode(key) {
                applehp_send_keycode(handle, macCode, Int32(APPLEHP_KEYBOARD_ANSI), keysym, 0)
            } else if keysym != 0 {
                applehp_send_key(handle, keysym, 0)
            }
        }
        pressedKeys.removeAll()
        if !currentButtons.isEmpty {
            sendPointerLocked(normalized: lastNormalized, buttons: [])
        }
    }

    private func destroyHandleLocked() {
        let h = handle
        handle = 0
        if h != 0 {
            applehp_session_destroy(h)
        }
        // Only release retainedSelf AFTER applehp_session_destroy returns so callbacks cannot fire on freed memory.
        retainedSelf?.release()
        retainedSelf = nil
    }

    private func handleStateCallback(state: Int32, errorCode: Int32, message: String) {
        // Dispatch to serial queue so we never destroy inside a bridge callback.
        queue.async { [weak self] in
            guard let self, !self.stopping, !self.ended else { return }
            if state == Int32(APPLEHP_STATE_AUTHENTICATING) {
                self.reachedLogin = true
            } else if state == Int32(APPLEHP_STATE_CONNECTED) {
                self.wasConnected = true
                self.applyPendingViewportLocked()
                self.notifyState(.connected)
            } else if state == Int32(APPLEHP_STATE_DISCONNECTED) {
                self.ended = true
                let err: String?
                if errorCode != 0 {
                    if !message.isEmpty {
                        err = message
                    } else if self.reachedLogin && !self.wasConnected {
                        err = "Authentication failed. Check username and password."
                    } else {
                        err = "Connection closed (error \(errorCode))."
                    }
                } else {
                    err = nil
                }
                self.videoPipeline.invalidate()
                self.audioPipeline.invalidate()
                self.destroyHandleLocked()
                self.notifyState(.disconnected(error: err))
            }
        }
    }

    private func handleMediaStopped(errorCode: Int32, message: String) {
        queue.async { [weak self] in
            guard let self, !self.stopping, !self.ended else { return }
            self.ended = true
            let err = message.isEmpty
                ? "High Performance stream stopped (code \(errorCode))."
                : "High Performance stream stopped: \(message)"
            self.videoPipeline.invalidate()
            self.audioPipeline.invalidate()
            self.destroyHandleLocked()
            self.notifyState(.disconnected(error: err))
        }
    }

    private func handleResizeCallback(width: Int, height: Int) {
        guard width > 0, height > 0 else { return }
        let size = CGSize(width: width, height: height)
        queue.async { [weak self] in
            guard let self else { return }
            self.framebufferSize = size
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.delegate?.session(self, didUpdateVideoSize: size)
            }
        }
    }

    private func notifyState(_ state: SessionState) {
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.delegate?.session(self, didChangeState: state)
        }
    }

    private static func makeBGRAImage(data: Data, width: Int, height: Int) -> CGImage? {
        guard let provider = CGDataProvider(data: data as CFData) else { return nil }
        let bitmapInfo = CGBitmapInfo(
            rawValue: CGImageAlphaInfo.premultipliedFirst.rawValue | CGBitmapInfo.byteOrder32Little.rawValue
        )
        return CGImage(
            width: width,
            height: height,
            bitsPerComponent: 8,
            bitsPerPixel: 32,
            bytesPerRow: width * 4,
            space: CGColorSpaceCreateDeviceRGB(),
            bitmapInfo: bitmapInfo,
            provider: provider,
            decode: nil,
            shouldInterpolate: true,
            intent: .defaultIntent
        )
    }
}

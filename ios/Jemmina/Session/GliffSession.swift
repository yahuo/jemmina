import CoreGraphics
import Foundation
import GliffBridge

final class GliffSession: RemoteSession {
    let kind: ConnectionKind = .omarchy
    weak var delegate: RemoteSessionDelegate?
    let videoPipeline: VideoDisplayPipeline

    private let connection: Connection
    private let privateKeyPEM: String
    private let passphrase: String
    private let password: String
    private let queue = DispatchQueue(label: "org.jemmina.ios.gliff")

    private var handle: UInt64 = 0
    private var retainedSelf: Unmanaged<GliffSession>?
    private var stopping = false
    private var isConnected = false

    private var streamWidth: Int = 1920
    private var streamHeight: Int = 1080
    private var scaleMilli: Int = 1000
    private var currentButtons: PointerButtons = []
    private var lastNormalized: CGPoint = CGPoint(x: 0.5, y: 0.5)
    private var pressedKeys: Set<UInt32> = []
    private var pendingHostKeyPrompt: HostKeyPrompt?
    private let hostKeyLock = NSLock()

    // Linux evdev button codes
    private static let btnLeft: UInt32 = 0x110
    private static let btnRight: UInt32 = 0x111
    private static let btnMiddle: UInt32 = 0x112

    init(
        connection: Connection,
        privateKeyPEM: String,
        passphrase: String,
        password: String,
        videoPipeline: VideoDisplayPipeline
    ) {
        self.connection = connection
        self.privateKeyPEM = privateKeyPEM
        self.passphrase = passphrase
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
            self.isConnected = false
            self.currentButtons = []
            self.pressedKeys.removeAll()
            self.hostKeyLock.lock()
            self.pendingHostKeyPrompt = nil
            self.hostKeyLock.unlock()
            self.videoPipeline.reset()

            self.notifyState(.connecting)

            let retained = Unmanaged.passRetained(self)
            self.retainedSelf = retained

            var callbacks = GliffCallbacks()
            callbacks.userdata = retained.toOpaque()
            callbacks.on_state = { userdata, state, errorCode, message in
                guard let userdata else { return }
                let session = Unmanaged<GliffSession>.fromOpaque(userdata).takeUnretainedValue()
                let text = message.map { String(cString: $0) } ?? ""
                session.handleStateCallback(state: state, errorCode: errorCode, message: text)
            }
            callbacks.on_stream_config = { userdata, _, _, width, height, scaleMilli, _, _, extradata, extradataLen, _, _ in
                guard let userdata else { return }
                let session = Unmanaged<GliffSession>.fromOpaque(userdata).takeUnretainedValue()
                if let extradata, extradataLen > 0 {
                    // Configure synchronously on the reader thread so it completes before the first video frame.
                    let data = Data(bytes: extradata, count: Int(extradataLen))
                    session.videoPipeline.configureGliffH264(extradata: data)
                }
                session.handleStreamConfig(width: Int(width), height: Int(height), scaleMilli: Int(scaleMilli))
            }
            callbacks.on_video_frame = { userdata, _, keyframe, mainData, mainLen, _, _ in
                guard let userdata, let mainData, mainLen > 0 else { return }
                let session = Unmanaged<GliffSession>.fromOpaque(userdata).takeUnretainedValue()
                session.videoPipeline.enqueueGliffH264Frame(
                    bytes: mainData,
                    length: Int(mainLen),
                    isKeyframe: keyframe != 0
                )
            }
            callbacks.on_clipboard_text = { userdata, text, len in
                guard let userdata, let text, len > 0 else { return }
                let session = Unmanaged<GliffSession>.fromOpaque(userdata).takeUnretainedValue()
                let data = Data(bytes: text, count: Int(len))
                if let str = String(data: data, encoding: .utf8) {
                    DispatchQueue.main.async { [weak session] in
                        guard let session else { return }
                        session.delegate?.session(session, didReceiveClipboardText: str)
                    }
                }
            }

            let hostKeyCb: gliff_host_key_cb = { userdata, cHost, port, cType, cFp in
                guard let userdata, let cHost, let cType, let cFp else { return 0 }
                let session = Unmanaged<GliffSession>.fromOpaque(userdata).takeUnretainedValue()
                return session.verifyHostKeyNonBlocking(
                    host: String(cString: cHost),
                    port: port,
                    keyType: String(cString: cType),
                    fingerprint: String(cString: cFp)
                )
            }

            var errBuf = [CChar](repeating: 0, count: 256)
            let created: UInt64 = withOptionalCString(self.connection.host) { cHost in
                withOptionalCString(self.connection.username) { cUser in
                    withOptionalCString(self.privateKeyPEM) { cPriv in
                        withOptionalCString(self.passphrase) { cPassphrase in
                            withOptionalCString(self.password) { cPassword in
                                withOptionalCString(self.connection.serverBin) { cServerBin in
                                    var cfg = GliffEmbeddedSshConfig()
                                    cfg.host = cHost
                                    cfg.port = UInt16(clamping: self.connection.effectivePort)
                                    cfg.username = cUser
                                    cfg.private_key_pem = cPriv
                                    cfg.passphrase = cPassphrase
                                    cfg.password = cPassword
                                    cfg.server_bin = cServerBin
                                    cfg.keymap = nil // empty keymap per design
                                    cfg.single_420_only = 1
                                    cfg.on_host_key = hostKeyCb
                                    return gliff_session_create_embedded_ssh(
                                        &cfg,
                                        callbacks,
                                        &errBuf,
                                        Int32(errBuf.count)
                                    )
                                }
                            }
                        }
                    }
                }
            }

            if created == 0 {
                let errMsg = String(cString: errBuf)
                self.retainedSelf?.release()
                self.retainedSelf = nil
                self.notifyState(.disconnected(error: errMsg.isEmpty ? "Could not start Omarchy session." : errMsg))
                return
            }

            self.handle = created
            // Record initial resize hint for headless fallback once connected.
            if viewportPixels.width >= 64, viewportPixels.height >= 64 {
                self.pendingResize = (viewportPixels, scale)
            }
        }
    }

    private var pendingResize: (pixels: CGSize, scale: CGFloat)?

    func disconnect() {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopping = true
            self.isConnected = false
            self.videoPipeline.invalidate()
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
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            self.lastNormalized = CoordinateMapper.clampNormalized(normalized)
            let pt = CoordinateMapper.gliffPoint(
                normalized: self.lastNormalized,
                streamWidth: self.streamWidth,
                streamHeight: self.streamHeight,
                scaleMilli: self.scaleMilli
            )
            gliff_send_pointer_motion(self.handle, pt.x, pt.y)
            // gliff positive vertical axis scrolls down (opposite of AppleHP).
            if deltaY != 0 || stopped {
                gliff_send_pointer_axis(self.handle, Int32(GLIFF_AXIS_VERTICAL), -deltaY, 0, 0, stopped ? 1 : 0)
            }
            if deltaX != 0 || stopped {
                gliff_send_pointer_axis(self.handle, Int32(GLIFF_AXIS_HORIZONTAL), -deltaX, 0, 0, stopped ? 1 : 0)
            }
        }
    }

    func sendKey(evdev: UInt32, down: Bool, shifted: Bool) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            if down {
                if self.pressedKeys.contains(evdev) { return }
                self.pressedKeys.insert(evdev)
                gliff_send_key(self.handle, evdev, 1)
            } else {
                guard self.pressedKeys.remove(evdev) != nil else { return }
                gliff_send_key(self.handle, evdev, 0)
            }
        }
    }

    func sendClipboardText(_ text: String) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let utf8 = Array(text.utf8)
            utf8.withUnsafeBytes { raw in
                if let ptr = raw.baseAddress?.assumingMemoryBound(to: CChar.self) {
                    gliff_send_clipboard_text(self.handle, ptr, Int32(utf8.count))
                } else {
                    gliff_send_clipboard_text(self.handle, nil, 0)
                }
            }
        }
    }

    func updateViewport(pixels: CGSize, scale: CGFloat, largestScreenSide: Int) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            self.pendingResize = (pixels, scale)
            if self.isConnected {
                self.sendResizeLocked(pixels: pixels, scale: scale)
            }
        }
    }

    func releaseAllInputs() {
        queue.async { [weak self] in
            self?.releaseAllInputsLocked()
        }
    }

    // MARK: - Private

    private func verifyHostKeyNonBlocking(
        host: String,
        port: UInt16,
        keyType: String,
        fingerprint: String
    ) -> Int32 {
        if let pinned = connection.trustedHostKeyFingerprint, !pinned.isEmpty {
            if pinned == fingerprint {
                return 1
            }
            hostKeyLock.lock()
            pendingHostKeyPrompt = .mismatch(
                host: host,
                port: port,
                keyType: keyType,
                expected: pinned,
                actual: fingerprint
            )
            hostKeyLock.unlock()
            return 0
        }
        hostKeyLock.lock()
        pendingHostKeyPrompt = .unknown(
            host: host,
            port: port,
            keyType: keyType,
            fingerprint: fingerprint
        )
        hostKeyLock.unlock()
        return 0
    }

    private func requestKeyframe() {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            gliff_request_keyframe(self.handle)
        }
    }

    private func sendPointerLocked(normalized: CGPoint, buttons: PointerButtons) {
        lastNormalized = CoordinateMapper.clampNormalized(normalized)
        let pt = CoordinateMapper.gliffPoint(
            normalized: lastNormalized,
            streamWidth: streamWidth,
            streamHeight: streamHeight,
            scaleMilli: scaleMilli
        )
        gliff_send_pointer_motion(handle, pt.x, pt.y)

        let changed = PointerButtons(rawValue: currentButtons.rawValue ^ buttons.rawValue)
        if changed.contains(.left) {
            gliff_send_pointer_button(handle, Self.btnLeft, buttons.contains(.left) ? 1 : 0)
        }
        if changed.contains(.right) {
            gliff_send_pointer_button(handle, Self.btnRight, buttons.contains(.right) ? 1 : 0)
        }
        if changed.contains(.middle) {
            gliff_send_pointer_button(handle, Self.btnMiddle, buttons.contains(.middle) ? 1 : 0)
        }
        currentButtons = buttons
    }

    private func sendResizeLocked(pixels: CGSize, scale: CGFloat) {
        let clampedW = min(max(Int(pixels.width), 320), 3840) & ~1
        let clampedH = min(max(Int(pixels.height), 240), 2160) & ~1
        let s = Float(max(scale, 1.0))
        gliff_send_resize(handle, UInt32(clampedW), UInt32(clampedH), s)
    }

    private func releaseAllInputsLocked() {
        guard handle != 0 else {
            pressedKeys.removeAll()
            currentButtons = []
            return
        }
        for key in pressedKeys {
            gliff_send_key(handle, key, 0)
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
            gliff_session_destroy(h)
        }
        retainedSelf?.release()
        retainedSelf = nil
    }

    private func handleStreamConfig(width: Int, height: Int, scaleMilli: Int) {
        guard width > 0, height > 0 else { return }
        queue.async { [weak self] in
            guard let self else { return }
            self.streamWidth = width
            self.streamHeight = height
            self.scaleMilli = scaleMilli > 0 ? scaleMilli : 1000
            let size = CGSize(width: width, height: height)
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.delegate?.session(self, didUpdateVideoSize: size)
                // gliff video does not include the cursor; render a local arrow.
                self.delegate?.session(self, didUpdateCursor: .defaultArrow)
            }
        }
    }

    private func handleStateCallback(state: Int32, errorCode: Int32, message: String) {
        queue.async { [weak self] in
            guard let self, !self.stopping else { return }
            if state == Int32(GLIFF_STATE_CONNECTED) {
                self.isConnected = true
                if let latest = self.pendingResize {
                    self.sendResizeLocked(pixels: latest.pixels, scale: latest.scale)
                }
                self.notifyState(.connected)
            } else if state == Int32(GLIFF_STATE_DISCONNECTED) {
                self.isConnected = false
                self.videoPipeline.invalidate()
                self.hostKeyLock.lock()
                let prompt = self.pendingHostKeyPrompt
                self.pendingHostKeyPrompt = nil
                self.hostKeyLock.unlock()

                self.destroyHandleLocked()

                if let prompt {
                    DispatchQueue.main.async { [weak self] in
                        guard let self else { return }
                        self.delegate?.session(self, didEncounterHostKey: prompt)
                    }
                    self.notifyState(.disconnected(error: nil))
                    return
                }

                let err: String?
                if errorCode != 0 {
                    err = message.isEmpty ? "Disconnected (error \(errorCode))." : message
                } else {
                    err = nil
                }
                self.notifyState(.disconnected(error: err))
            }
        }
    }

    private func notifyState(_ state: SessionState) {
        DispatchQueue.main.async { [weak self] in
            guard let self else { return }
            self.delegate?.session(self, didChangeState: state)
        }
    }
}

private func withOptionalCString<R>(_ string: String, body: (UnsafePointer<CChar>?) -> R) -> R {
    if string.isEmpty {
        return body(nil)
    }
    return string.withCString { body($0) }
}

import CoreGraphics
import Foundation
import os
import RdpBridge

final class RdpSession: RemoteSession {
    let kind: ConnectionKind = .windows
    weak var delegate: RemoteSessionDelegate?
    let videoPipeline: VideoDisplayPipeline
    private let audioPipeline = AudioPlaybackPipeline()

    var isAudioMuted: Bool {
        get { audioPipeline.isMuted }
        set { audioPipeline.isMuted = newValue }
    }

    private let connection: Connection
    private let password: String
    private let queue = DispatchQueue(label: "org.jemmina.ios.rdp")

    private var handle: UInt64 = 0
    /// Copy of `handle` for `supportsNativeTouch`, which the canvas reads on the main thread.
    private let touchHandle = OSAllocatedUnfairLock(initialState: UInt64(0))
    private var retainedSelf: Unmanaged<RdpSession>?
    private var stopping = false
    private var ended = false
    private var isConnected = false
    private(set) var remoteRunsLinux = false

    private var desktopSize: CGSize = CGSize(width: 1280, height: 800)
    private var displayScaleOverride: RdpDisplayScale
    private var pendingViewport: (pixels: CGSize, scale: CGFloat)?
    private var lastSentViewport: (width: Int32, height: Int32, scale: Float)?
    private var resizeWorkItem: DispatchWorkItem?

    private var currentButtons: PointerButtons = []
    private var lastNormalized: CGPoint = CGPoint(x: 0.5, y: 0.5)
    private var pressedKeys: Set<UInt32> = []
    private var wheelRestX: Double = 0
    private var wheelRestY: Double = 0

    private var pendingCertPrompt: HostKeyPrompt?
    private let certLock = NSLock()

    init(connection: Connection, password: String, videoPipeline: VideoDisplayPipeline) {
        self.connection = connection
        self.password = password
        self.videoPipeline = videoPipeline
        self.displayScaleOverride = connection.rdpDisplayScale
    }

    deinit {
        disconnect()
    }

    func connect(viewportPixels: CGSize, scale: CGFloat, largestScreenSide: Int) {
        _ = largestScreenSide
        queue.async { [weak self] in
            guard let self, self.handle == 0 else { return }
            self.stopping = false
            self.ended = false
            self.isConnected = false
            self.currentButtons = []
            self.pressedKeys.removeAll()
            self.wheelRestX = 0
            self.wheelRestY = 0
            self.lastSentViewport = nil
            self.pendingViewport = (viewportPixels, scale)
            self.certLock.lock()
            self.pendingCertPrompt = nil
            self.certLock.unlock()
            self.videoPipeline.reset()
            self.audioPipeline.reset()

            self.notifyState(.connecting)

            let initialSize = CoordinateMapper.rdpDesktopSizeFor(pixels: viewportPixels)
            self.desktopSize = initialSize
            let effectiveScale = Float(
                CoordinateMapper.rdpScaleFor(
                    pixels: initialSize,
                    displayScale: scale,
                    override: self.displayScaleOverride
                )
            )

            let retained = Unmanaged.passRetained(self)
            self.retainedSelf = retained

            var callbacks = RdpCallbacks()
            callbacks.userdata = retained.toOpaque()
            callbacks.on_state = { userdata, state, errorCode, message in
                guard let userdata else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                let text = message.map { String(cString: $0) } ?? ""
                session.handleStateCallback(state: state, errorCode: errorCode, message: text)
            }
            callbacks.on_remote_system = { userdata, runsLinux in
                guard let userdata else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                session.queue.async { [weak session] in
                    session?.remoteRunsLinux = runsLinux != 0
                }
            }
            callbacks.on_resize = { userdata, width, height in
                guard let userdata else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                session.handleResizeCallback(width: Int(width), height: Int(height))
            }
            callbacks.on_frame = { userdata, pixels, width, height, stride in
                guard let userdata, let pixels, width > 0, height > 0, stride > 0 else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                session.videoPipeline.enqueueBGRAFrame(
                    bytes: pixels,
                    width: Int(width),
                    height: Int(height),
                    stride: Int(stride)
                )
            }
            callbacks.on_clipboard_text = { userdata, text, len in
                guard let userdata, let text, len > 0 else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                let data = Data(bytes: text, count: Int(len))
                if let str = String(data: data, encoding: .utf8) {
                    DispatchQueue.main.async { [weak session] in
                        guard let session else { return }
                        session.delegate?.session(session, didReceiveClipboardText: str)
                    }
                }
            }
            callbacks.on_audio_format = { userdata, sampleRate, channels, bitsPerSample in
                guard let userdata else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                session.audioPipeline.configurePCM(
                    sampleRate: Int(sampleRate),
                    channels: Int(channels),
                    bitsPerSample: Int(bitsPerSample)
                )
            }
            callbacks.on_audio_pcm = { userdata, data, len in
                guard let userdata, let data, len > 0 else { return }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                session.audioPipeline.enqueuePCM16(bytes: data, length: Int(len))
            }
            callbacks.on_verify_cert = { userdata, cHost, port, cFingerprint, _, _ in
                guard let userdata, let cHost, let cFingerprint else { return 0 }
                let session = Unmanaged<RdpSession>.fromOpaque(userdata).takeUnretainedValue()
                return session.verifyCertificateNonBlocking(
                    host: String(cString: cHost),
                    port: port,
                    fingerprint: String(cString: cFingerprint)
                )
            }

            var errBuf = [CChar](repeating: 0, count: 256)
            let domain = (self.connection.domain ?? "").trimmingCharacters(in: .whitespacesAndNewlines)
            let created: UInt64 = self.connection.host.withCString { cHost in
                self.connection.username.withCString { cUser in
                    domain.withCString { cDomain in
                        self.password.withCString { cPass in
                            var cfg = RdpConfig()
                            cfg.host = cHost
                            cfg.port = UInt16(clamping: self.connection.effectivePort)
                            cfg.username = cUser
                            cfg.domain = cDomain
                            cfg.password = cPass
                            cfg.desktop_width = Int32(initialSize.width)
                            cfg.desktop_height = Int32(initialSize.height)
                            cfg.scale = effectiveScale
                            cfg.enable_audio = 1
                            return rdp_session_create(&cfg, callbacks, &errBuf, Int32(errBuf.count))
                        }
                    }
                }
            }

            if created == 0 {
                let errMsg = String(cString: errBuf)
                self.retainedSelf?.release()
                self.retainedSelf = nil
                self.notifyState(.disconnected(error: errMsg.isEmpty ? "Could not start RDP session." : errMsg))
                return
            }

            self.handle = created
            self.touchHandle.withLock { $0 = created }
        }
    }

    func disconnect() {
        queue.async { [weak self] in
            guard let self else { return }
            self.stopping = true
            self.ended = true
            self.isConnected = false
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
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            if stopped {
                self.wheelRestX = 0
                self.wheelRestY = 0
                return
            }
            self.lastNormalized = CoordinateMapper.clampNormalized(normalized)
            let pt = CoordinateMapper.rdpPoint(normalized: self.lastNormalized, desktop: self.desktopSize)

            // Scale gesture points to RDP wheel units (120 units per standard notch) with residual tracking.
            self.wheelRestX += deltaX * 6.0
            self.wheelRestY += deltaY * 6.0
            let stepX = Int32(self.wheelRestX.rounded(.towardZero))
            let stepY = Int32(self.wheelRestY.rounded(.towardZero))
            self.wheelRestX -= Double(stepX)
            self.wheelRestY -= Double(stepY)
            if stepX != 0 || stepY != 0 {
                rdp_send_wheel(self.handle, pt.x, pt.y, stepX, stepY)
            }
        }
    }

    var supportsNativeTouch: Bool {
        let handle = touchHandle.withLock { $0 }
        return handle != 0 && rdp_touch_supported(handle) != 0
    }

    func sendTouch(id: Int32, phase: TouchPhase, normalized: CGPoint) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let pt = CoordinateMapper.rdpPoint(normalized: normalized, desktop: self.desktopSize)
            let code: Int32
            switch phase {
            case .down: code = Int32(RDP_TOUCH_DOWN)
            case .move: code = Int32(RDP_TOUCH_MOVE)
            case .up: code = Int32(RDP_TOUCH_UP)
            case .cancel: code = Int32(RDP_TOUCH_CANCEL)
            }
            rdp_send_touch(self.handle, id, code, pt.x, pt.y)
        }
    }

    func sendKey(evdev: UInt32, down: Bool, shifted: Bool) {
        _ = shifted
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let scancode = KeyMap.evdevToRdpScancode(evdev)
            guard scancode != 0 else { return }
            if down {
                self.pressedKeys.insert(evdev)
            } else {
                self.pressedKeys.remove(evdev)
            }
            rdp_send_key(self.handle, scancode, down ? 1 : 0)
        }
    }

    func sendCtrlAltDel() {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let ctrl = KeyMap.evdevToRdpScancode(KeyMap.evdevLeftCtrl)
            let alt = KeyMap.evdevToRdpScancode(KeyMap.evdevLeftAlt)
            let del = KeyMap.evdevToRdpScancode(KeyMap.evdevDelete)
            let ctrlAlreadyDown = self.pressedKeys.contains(KeyMap.evdevLeftCtrl)
            let altAlreadyDown = self.pressedKeys.contains(KeyMap.evdevLeftAlt)
            if !ctrlAlreadyDown {
                rdp_send_key(self.handle, ctrl, 1)
            }
            if !altAlreadyDown {
                rdp_send_key(self.handle, alt, 1)
            }
            rdp_send_key(self.handle, del, 1)
            rdp_send_key(self.handle, del, 0)
            if !altAlreadyDown {
                rdp_send_key(self.handle, alt, 0)
            }
            if !ctrlAlreadyDown {
                rdp_send_key(self.handle, ctrl, 0)
            }
        }
    }

    func sendClipboardText(_ text: String) {
        queue.async { [weak self] in
            guard let self, self.handle != 0 else { return }
            let utf8 = Array(text.utf8)
            utf8.withUnsafeBytes { raw in
                if let ptr = raw.baseAddress?.assumingMemoryBound(to: CChar.self) {
                    rdp_send_clipboard_text(self.handle, ptr, Int32(utf8.count))
                } else {
                    rdp_send_clipboard_text(self.handle, nil, 0)
                }
            }
        }
    }

    func setRdpDisplayScale(_ scale: RdpDisplayScale) {
        queue.async { [weak self] in
            guard let self else { return }
            self.displayScaleOverride = scale
            guard self.handle != 0, !self.ended, self.isConnected else { return }
            self.resizeWorkItem?.cancel()
            self.resizeWorkItem = nil
            self.applyPendingViewportLocked()
        }
    }

    func updateViewport(pixels: CGSize, scale: CGFloat, largestScreenSide: Int) {
        _ = largestScreenSide
        queue.async { [weak self] in
            guard let self, self.handle != 0, !self.ended else { return }
            self.pendingViewport = (pixels, scale)
            guard self.isConnected else { return }
            self.resizeWorkItem?.cancel()
            let item = DispatchWorkItem { [weak self] in
                guard let self, self.handle != 0, !self.ended, self.isConnected else { return }
                self.applyPendingViewportLocked()
            }
            self.resizeWorkItem = item
            self.queue.asyncAfter(deadline: .now() + .milliseconds(300), execute: item)
        }
    }

    func releaseAllInputs() {
        queue.async { [weak self] in
            self?.releaseAllInputsLocked()
        }
    }

    // MARK: - Private

    private func verifyCertificateNonBlocking(
        host: String,
        port: UInt16,
        fingerprint: String
    ) -> Int32 {
        if let pinned = connection.trustedHostKeyFingerprint, !pinned.isEmpty {
            if pinned.caseInsensitiveCompare(fingerprint) == .orderedSame {
                return 1
            }
            certLock.lock()
            pendingCertPrompt = .mismatch(
                host: host,
                port: port,
                keyType: "TLS",
                expected: pinned,
                actual: fingerprint
            )
            certLock.unlock()
            return 0
        }
        certLock.lock()
        pendingCertPrompt = .unknown(
            host: host,
            port: port,
            keyType: "TLS",
            fingerprint: fingerprint
        )
        certLock.unlock()
        return 0
    }

    private func sendPointerLocked(normalized: CGPoint, buttons: PointerButtons) {
        lastNormalized = CoordinateMapper.clampNormalized(normalized)
        let pt = CoordinateMapper.rdpPoint(normalized: lastNormalized, desktop: desktopSize)
        var mask: Int32 = 0
        if buttons.contains(.left) { mask |= Int32(RDP_BUTTON_LEFT) }
        if buttons.contains(.middle) { mask |= Int32(RDP_BUTTON_MIDDLE) }
        if buttons.contains(.right) { mask |= Int32(RDP_BUTTON_RIGHT) }
        currentButtons = buttons
        rdp_send_pointer(handle, pt.x, pt.y, mask)
    }

    private func applyPendingViewportLocked() {
        guard let pending = pendingViewport else { return }
        let size = CoordinateMapper.rdpDesktopSizeFor(pixels: pending.pixels)
        let w = Int32(size.width)
        let h = Int32(size.height)
        let s = Float(
            CoordinateMapper.rdpScaleFor(
                pixels: size,
                displayScale: pending.scale,
                override: displayScaleOverride
            )
        )
        if let last = lastSentViewport, last.width == w, last.height == h, abs(last.scale - s) < 0.01 {
            return
        }
        lastSentViewport = (w, h, s)
        rdp_update_viewport(handle, w, h, s)
    }

    private func releaseAllInputsLocked() {
        guard handle != 0 else {
            pressedKeys.removeAll()
            currentButtons = []
            return
        }
        for key in pressedKeys {
            let scancode = KeyMap.evdevToRdpScancode(key)
            if scancode != 0 {
                rdp_send_key(handle, scancode, 0)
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
        touchHandle.withLock { $0 = 0 }
        if h != 0 {
            rdp_session_destroy(h)
        }
        retainedSelf?.release()
        retainedSelf = nil
    }

    private func handleStateCallback(state: Int32, errorCode: Int32, message: String) {
        queue.async { [weak self] in
            guard let self, !self.stopping, !self.ended else { return }
            if state == Int32(RDP_STATE_CONNECTED) {
                self.isConnected = true
                self.applyPendingViewportLocked()
                self.notifyState(.connected)
            } else if state == Int32(RDP_STATE_DISCONNECTED) {
                self.ended = true
                self.isConnected = false
                self.videoPipeline.invalidate()
                self.audioPipeline.invalidate()

                self.certLock.lock()
                let prompt = self.pendingCertPrompt
                self.pendingCertPrompt = nil
                self.certLock.unlock()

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
                    err = message.isEmpty ? nil : message
                }
                self.notifyState(.disconnected(error: err))
            }
        }
    }

    private func handleResizeCallback(width: Int, height: Int) {
        guard width > 0, height > 0 else { return }
        let size = CGSize(width: width, height: height)
        queue.async { [weak self] in
            guard let self else { return }
            self.desktopSize = size
            DispatchQueue.main.async { [weak self] in
                guard let self else { return }
                self.delegate?.session(self, didUpdateVideoSize: size)
                self.delegate?.session(self, didUpdateCursor: .defaultArrow)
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

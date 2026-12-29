import SwiftUI
import UIKit
import UniformTypeIdentifiers

final class SessionController: ObservableObject, RemoteSessionDelegate {
    @Published private(set) var state: SessionState = .idle
    @Published var hostKeyPrompt: HostKeyPrompt?
    @Published private(set) var title: String
    @Published private(set) var sessionGeneration: Int = 0
    @Published private(set) var zoomScale: CGFloat = 1.0
    @Published private(set) var isAudioMuted: Bool = false
    @Published private(set) var rdpDisplayScale: RdpDisplayScale = .auto
    @Published private(set) var transientNotice: String?

    private static let thumbnailQueue = DispatchQueue(label: "com.jemmina.thumbnail", qos: .utility)

    var onToggleToolbar: (() -> Void)?
    private var noticeTask: Task<Void, Never>?
    private var initialThumbnailTask: Task<Void, Never>?
    /// The remote had time to draw its desktop. Before that, closing keeps the
    /// thumbnail of the previous session.
    private var hasSettledPicture = false
    private var targetFingerprint: (kind: ConnectionKind, host: String, port: Int)?

    let store: ConnectionStore
    let connectionID: UUID
    private(set) var session: (any RemoteSession)!
    weak var canvasView: RemoteCanvasView?

    private var lastViewportPixels: CGSize = .zero
    private var lastScale: CGFloat = UIScreen.main.scale
    private var shouldAutoReconnectOnForeground = false
    private var closedByUser = false

    init(store: ConnectionStore, connectionID: UUID) {
        self.store = store
        self.connectionID = connectionID
        let initialConn = store.connection(for: connectionID)
        self.title = initialConn?.title ?? "Session"
        self.rdpDisplayScale = initialConn?.rdpDisplayScale ?? .auto
        self.session = makeSession()
        self.session.delegate = self
    }

    private func makeSession() -> any RemoteSession {
        let pipeline = VideoDisplayPipeline()
        guard let conn = store.connection(for: connectionID) else {
            let fallback = Connection(name: "", kind: .mac, host: "", port: 0, username: "")
            return AppleHPSession(connection: fallback, password: "", videoPipeline: pipeline)
        }
        title = conn.title
        targetFingerprint = (conn.kind, conn.host, conn.effectivePort)
        var effectiveConn = conn
        effectiveConn.username = store.resolvedUsername(for: conn)
        switch conn.kind {
        case .mac:
            let session = AppleHPSession(
                connection: effectiveConn,
                password: store.password(for: conn),
                videoPipeline: pipeline
            )
            session.isAudioMuted = isAudioMuted
            return session
        case .windows:
            let session = RdpSession(
                connection: effectiveConn,
                password: store.password(for: conn),
                videoPipeline: pipeline
            )
            session.isAudioMuted = isAudioMuted
            return session
        case .omarchy:
            return GliffSession(
                connection: effectiveConn,
                privateKeyPEM: store.privateKeyPEM(for: conn),
                passphrase: store.passphrase(for: conn),
                password: store.password(for: conn),
                videoPipeline: pipeline
            )
        }
    }

    func startIfNeeded(viewportPixels: CGSize, scale: CGFloat) {
        lastViewportPixels = viewportPixels
        lastScale = scale
        if case .idle = state {
            connectCurrent()
        }
    }

    func reconnect() {
        initialThumbnailTask?.cancel()
        captureThumbnailAsync(clearAfterCapture: true)
        hasSettledPicture = false
        session.disconnect()
        session = makeSession()
        session.delegate = self
        sessionGeneration += 1
        canvasView?.updateSession(session)
        connectCurrent()
    }

    func connectCurrent() {
        closedByUser = false
        hostKeyPrompt = nil
        let screen = UIScreen.main.bounds
        let maxSide = Int(max(screen.width, screen.height) * max(UIScreen.main.scale, 1))
        let pixels = lastViewportPixels.width > 1 ? lastViewportPixels : CGSize(
            width: screen.width * UIScreen.main.scale,
            height: screen.height * UIScreen.main.scale
        )
        session.connect(viewportPixels: pixels, scale: lastScale, largestScreenSide: maxSide)
    }

    func disconnectByUser() {
        closedByUser = true
        shouldAutoReconnectOnForeground = false
        initialThumbnailTask?.cancel()
        captureThumbnailAsync(clearAfterCapture: true)
        hasSettledPicture = false
        canvasView?.releaseAllInputs()
        session.disconnect()
    }

    func handleScenePhase(_ phase: ScenePhase) {
        switch phase {
        case .background:
            canvasView?.releaseAllInputs()
            if !closedByUser {
                switch state {
                case .connected, .connecting:
                    initialThumbnailTask?.cancel()
                    captureThumbnailAsync(clearAfterCapture: true)
                    hasSettledPicture = false
                    shouldAutoReconnectOnForeground = true
                    session.disconnect()
                default:
                    break
                }
            }
        case .active:
            if shouldAutoReconnectOnForeground && !closedByUser {
                shouldAutoReconnectOnForeground = false
                reconnect()
            }
        case .inactive:
            canvasView?.releaseAllInputs()
        @unknown default:
            break
        }
    }

    func updateViewport(size: CGSize, scale: CGFloat) {
        let pixels = CGSize(width: size.width * scale, height: size.height * scale)
        guard pixels != lastViewportPixels || scale != lastScale else { return }
        lastViewportPixels = pixels
        lastScale = scale
        let screen = UIScreen.main.bounds
        let maxSide = Int(max(screen.width, screen.height) * max(UIScreen.main.scale, 1))
        session.updateViewport(pixels: pixels, scale: scale, largestScreenSide: maxSide)
    }

    func acceptUnknownHostKey(keyType: String, fingerprint: String) {
        store.trustHostKey(for: connectionID, keyType: keyType, fingerprint: fingerprint)
        hostKeyPrompt = nil
        reconnect()
    }

    func sendClipboardText(_ text: String) {
        session.sendClipboardText(text)
    }

    func sendClipboardFromPasteboard() {
        let pb = UIPasteboard.general
        if session.kind == .mac, pb.hasImages {
            let rawPNG = pb.data(forPasteboardType: UTType.png.identifier)
            let image = pb.image ?? rawPNG.flatMap(UIImage.init(data:))
            if let png = Self.prepareClipboardPNG(
                rawPNG: rawPNG,
                image: image,
                maxBytes: AppleHPSession.maxClipboardPNGBytes
            ) {
                session.sendClipboardImage(png)
            } else {
                showTransientNotice("Image exceeds 16 MB limit")
            }
            return
        }
        if let text = pb.string, !text.isEmpty {
            session.sendClipboardText(text)
        }
    }

    static func prepareClipboardPNG(
        rawPNG: Data?,
        image: UIImage?,
        maxBytes: Int = AppleHPSession.maxClipboardPNGBytes
    ) -> Data? {
        guard maxBytes > 0 else { return nil }
        if let rawPNG, !rawPNG.isEmpty, rawPNG.count <= maxBytes {
            return rawPNG
        }
        guard let image else { return nil }
        guard let initialEncoded = image.pngData(), !initialEncoded.isEmpty else { return nil }
        if initialEncoded.count <= maxBytes {
            return initialEncoded
        }
        // Downscale oversized images proportionally so high-res iPhone photos fit AppleHP's 16 MiB cap.
        var current = image
        var currentBytes = initialEncoded.count
        for _ in 0..<4 {
            let currentSize = current.size
            guard currentSize.width > 64, currentSize.height > 64 else { break }
            let ratio = min(0.75, sqrt(Double(maxBytes) / Double(max(currentBytes, 1))) * 0.9)
            let targetSize = CGSize(
                width: max(64, floor(currentSize.width * ratio)),
                height: max(64, floor(currentSize.height * ratio))
            )
            let format = UIGraphicsImageRendererFormat()
            format.scale = 1
            let renderer = UIGraphicsImageRenderer(size: targetSize, format: format)
            current = renderer.image { _ in
                current.draw(in: CGRect(origin: .zero, size: targetSize))
            }
            guard let resizedPNG = current.pngData(), !resizedPNG.isEmpty else { break }
            if resizedPNG.count <= maxBytes {
                return resizedPNG
            }
            currentBytes = resizedPNG.count
        }
        return nil
    }

    private func showTransientNotice(_ message: String) {
        noticeTask?.cancel()
        transientNotice = message
        noticeTask = Task { @MainActor [weak self] in
            try? await Task.sleep(for: .seconds(2.2))
            guard !Task.isCancelled else { return }
            self?.transientNotice = nil
        }
    }

    func toggleAudioMute() {
        isAudioMuted.toggle()
        session.isAudioMuted = isAudioMuted
    }

    func setRdpDisplayScale(_ scale: RdpDisplayScale) {
        guard rdpDisplayScale != scale else { return }
        rdpDisplayScale = scale
        store.setRdpDisplayScale(scale, for: connectionID)
        session.setRdpDisplayScale(scale)
    }

    func updateZoomScale(_ scale: CGFloat) {
        if abs(zoomScale - scale) > 0.005 {
            zoomScale = scale
        }
    }

    func attachCanvas(_ view: RemoteCanvasView) {
        canvasView = view
        view.onZoomScaleChanged = { [weak self] scale in
            DispatchQueue.main.async {
                self?.updateZoomScale(scale)
            }
        }
        view.onToggleToolbar = { [weak self] in
            DispatchQueue.main.async {
                self?.onToggleToolbar?()
            }
        }
        view.onSendClipboard = { [weak self] in
            DispatchQueue.main.async {
                self?.sendClipboardFromPasteboard()
            }
        }
    }

    // MARK: - RemoteSessionDelegate

    func session(_ session: any RemoteSession, didChangeState state: SessionState) {
        guard session === self.session else { return }
        self.state = state
        if case .connected = state {
            store.markConnected(connectionID, runsLinux: session.remoteRunsLinux)
            scheduleInitialThumbnailCapture()
        } else if case .disconnected = state {
            initialThumbnailTask?.cancel()
            captureThumbnailAsync(clearAfterCapture: true)
            hasSettledPicture = false
            canvasView?.releaseAllInputs()
        }
    }

    private func scheduleInitialThumbnailCapture() {
        initialThumbnailTask?.cancel()
        initialThumbnailTask = Task { @MainActor [weak self] in
            try? await Task.sleep(for: .seconds(2.0))
            guard !Task.isCancelled, let self else { return }
            self.hasSettledPicture = true
            self.captureThumbnailAsync(clearAfterCapture: false)
        }
    }

    private func captureThumbnailAsync(clearAfterCapture: Bool) {
        let pipeline = session.videoPipeline
        let source = hasSettledPicture ? pipeline.snapshotSource() : nil
        if clearAfterCapture {
            pipeline.clearSnapshot()
        }
        guard let source, let fingerprint = targetFingerprint else {
            return
        }
        let store = self.store
        let connectionID = self.connectionID
        Self.thumbnailQueue.async {
            guard let image = VideoDisplayPipeline.renderThumbnail(from: source),
                  let prepared = ThumbnailStore.prepareJPEG(from: image)
            else {
                return
            }
            DispatchQueue.main.async {
                guard let current = store.connection(for: connectionID),
                      current.kind == fingerprint.kind,
                      current.host == fingerprint.host,
                      current.effectivePort == fingerprint.port
                else {
                    return
                }
                store.saveThumbnailJPEG(prepared.data, decodedImage: prepared.image, for: connectionID)
            }
        }
    }

    func session(_ session: any RemoteSession, didUpdateVideoSize size: CGSize) {
        guard session === self.session else { return }
        canvasView?.updateVideoSize(size)
    }

    func session(_ session: any RemoteSession, didUpdateCursor cursor: CursorState) {
        guard session === self.session else { return }
        canvasView?.updateCursor(cursor)
    }

    func session(_ session: any RemoteSession, didReceiveClipboardText text: String) {
        guard session === self.session else { return }
        // Only write to system pasteboard when foregrounded.
        if UIApplication.shared.applicationState == .active {
            UIPasteboard.general.string = text
        }
    }

    func session(_ session: any RemoteSession, didReceiveClipboardImage pngData: Data) {
        guard session === self.session, !pngData.isEmpty else { return }
        if UIApplication.shared.applicationState == .active, UIImage(data: pngData) != nil {
            UIPasteboard.general.setData(pngData, forPasteboardType: UTType.png.identifier)
        }
    }

    func session(_ session: any RemoteSession, didEncounterHostKey prompt: HostKeyPrompt) {
        guard session === self.session else { return }
        self.hostKeyPrompt = prompt
    }
}

struct SessionView: View {
    @StateObject private var controller: SessionController
    @Environment(\.scenePhase) private var scenePhase
    @Environment(\.displayScale) private var displayScale
    let onClose: () -> Void

    @AppStorage("hasSeenThreeFingerToolbarHint") private var hasSeenToolbarHint = false
    @AppStorage("pointerInputMode") private var pointerInputModeRaw: String = PointerInputMode.directTouch.rawValue
    @State private var showToolbar = true
    @State private var showingToolbarHint = false
    @State private var autoHideTask: Task<Void, Never>?

    private var pointerInputMode: PointerInputMode {
        PointerInputMode(rawValue: pointerInputModeRaw) ?? .directTouch
    }

    init(store: ConnectionStore, connectionID: UUID, onClose: @escaping () -> Void) {
        _controller = StateObject(wrappedValue: SessionController(store: store, connectionID: connectionID))
        self.onClose = onClose
    }

    var body: some View {
        GeometryReader { geo in
            ZStack(alignment: .top) {
                RemoteCanvasRepresentable(
                    controller: controller,
                    pointerInputMode: pointerInputMode,
                    // The RDP desktop is sized to `geo.size`; show it 1:1 in that same rect.
                    pixelAlignedVideoFrame: controller.session.kind == .windows
                        ? CGRect(
                            origin: CGPoint(x: geo.safeAreaInsets.leading, y: geo.safeAreaInsets.top),
                            size: geo.size
                        )
                        : nil
                )
                    .ignoresSafeArea()
                    .onAppear {
                        controller.onToggleToolbar = {
                            toggleToolbar()
                        }
                        let scale = max(displayScale, 1)
                        controller.startIfNeeded(
                            viewportPixels: CGSize(width: geo.size.width * scale, height: geo.size.height * scale),
                            scale: scale
                        )
                    }
                    .onChange(of: geo.size) { _, newSize in
                        controller.updateViewport(size: newSize, scale: max(displayScale, 1))
                    }
                    .onChange(of: controller.state) { _, newState in
                        handleStateChange(newState)
                    }

                overlayStatus

                if showToolbar {
                    topControlBar
                        .transition(.move(edge: .top).combined(with: .opacity))
                }

                if showingToolbarHint {
                    toolbarHintOverlay
                        .transition(.opacity.combined(with: .scale(scale: 0.96)))
                }

                if let notice = controller.transientNotice {
                    Text(notice)
                        .font(.caption.weight(.medium))
                        .foregroundStyle(.white)
                        .padding(.horizontal, 14)
                        .padding(.vertical, 8)
                        .background(.black.opacity(0.78), in: Capsule())
                        .padding(.top, showToolbar ? 56 : 16)
                        .transition(.opacity)
                }
            }
            .background(Color.black)
        }
        // Keyboard appearance does not alter the remote display geometry.
        .ignoresSafeArea(.keyboard)
        .statusBarHidden(true)
        .onChange(of: scenePhase) { _, phase in
            controller.handleScenePhase(phase)
        }
        .onDisappear {
            autoHideTask?.cancel()
            controller.disconnectByUser()
        }
        .alert(item: $controller.hostKeyPrompt) { prompt in
            switch prompt {
            case .unknown(let host, let port, let keyType, let fingerprint):
                let title = prompt.isTLSCertificate ? "Trust Server Certificate?" : "Trust SSH Host Key?"
                let detail = prompt.isTLSCertificate
                    ? "\(host):\(port)\nSHA-256 Fingerprint:\n\(fingerprint)"
                    : "\(host):\(port)\n\(keyType)\n\(fingerprint)"
                return Alert(
                    title: Text(title),
                    message: Text(detail),
                    primaryButton: .default(Text("Trust & Connect")) {
                        controller.acceptUnknownHostKey(keyType: keyType, fingerprint: fingerprint)
                    },
                    secondaryButton: .cancel(Text("Cancel")) {
                        onClose()
                    }
                )
            case .mismatch(let host, let port, let keyType, let expected, let actual):
                let title = prompt.isTLSCertificate ? "Server Certificate Changed!" : "SSH Host Key Changed!"
                let detail = prompt.isTLSCertificate
                    ? "Connection to \(host):\(port) was refused because the server certificate changed.\n\nExpected: \(expected)\nReceived: \(actual)\n\nIf this change is expected, forget the saved certificate in the connection editor."
                    : "Connection to \(host):\(port) was refused because the host key changed.\n\nExpected: \(expected)\nReceived (\(keyType)): \(actual)\n\nIf this change is expected, forget the saved host key in the connection editor."
                return Alert(
                    title: Text(title),
                    message: Text(detail),
                    dismissButton: .cancel(Text("Close")) {
                        onClose()
                    }
                )
            }
        }
    }

    @ViewBuilder
    private var overlayStatus: some View {
        switch controller.state {
        case .idle, .connecting:
            VStack(spacing: 12) {
                ProgressView()
                    .tint(.white)
                Text("Connecting to \(controller.title)…")
                    .font(.subheadline)
                    .foregroundStyle(.white)
            }
            .padding(20)
            .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 14))
            .frame(maxWidth: .infinity, maxHeight: .infinity)
        case .disconnected(let error):
            if controller.hostKeyPrompt == nil {
                VStack(spacing: 14) {
                    Image(systemName: "bolt.horizontal.circle")
                        .font(.largeTitle)
                        .foregroundStyle(.orange)
                    Text(error ?? "Disconnected")
                        .font(.subheadline)
                        .multilineTextAlignment(.center)
                        .foregroundStyle(.white)
                    HStack(spacing: 12) {
                        Button("Close") {
                            onClose()
                        }
                        .buttonStyle(.bordered)
                        Button("Retry") {
                            controller.reconnect()
                        }
                        .buttonStyle(.borderedProminent)
                    }
                }
                .padding(22)
                .frame(maxWidth: 340)
                .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 16))
                .frame(maxWidth: .infinity, maxHeight: .infinity)
            }
        case .connected:
            EmptyView()
        }
    }

    private var topControlBar: some View {
        HStack(spacing: 10) {
            Button {
                controller.disconnectByUser()
                onClose()
            } label: {
                Image(systemName: "xmark")
                    .frame(width: 28, height: 28)
            }
            .accessibilityLabel("Close")

            Text(controller.title)
                .font(.caption.weight(.semibold))
                .lineLimit(1)

            Button {
                // Only this button hides the keyboard, so it must not slide away.
                autoHideTask?.cancel()
                controller.canvasView?.toggleKeyboard()
            } label: {
                Image(systemName: "keyboard")
                    .frame(width: 28, height: 28)
            }
            .accessibilityLabel("Keyboard")

            Button {
                controller.sendClipboardFromPasteboard()
            } label: {
                Image(systemName: "doc.on.clipboard")
                    .frame(width: 28, height: 28)
            }
            .accessibilityLabel("Send Clipboard")

            Button {
                let next: PointerInputMode = (pointerInputMode == .trackpad) ? .directTouch : .trackpad
                pointerInputModeRaw = next.rawValue
            } label: {
                Image(systemName: pointerInputMode == .directTouch ? "hand.point.up.left.fill" : "computermouse")
                    .foregroundStyle(pointerInputMode == .directTouch ? Color.accentColor : .white)
                    .frame(width: 28, height: 28)
            }
            .accessibilityLabel(pointerInputMode == .directTouch ? "Direct Touch Mode" : "Trackpad Mode")

            if controller.session.kind == .windows {
                Menu {
                    ForEach(RdpDisplayScale.allCases) { option in
                        Button {
                            controller.setRdpDisplayScale(option)
                        } label: {
                            if controller.rdpDisplayScale == option {
                                Label(option.displayName, systemImage: "checkmark")
                            } else {
                                Text(option.displayName)
                            }
                        }
                    }
                } label: {
                    Text(controller.rdpDisplayScale.displayName)
                        .font(.caption.monospacedDigit().weight(.semibold))
                        .padding(.horizontal, 8)
                        .padding(.vertical, 4)
                        .background(.white.opacity(0.18), in: Capsule())
                }
                .accessibilityLabel("Display Scale \(controller.rdpDisplayScale.displayName)")
            }

            if controller.session.kind == .mac || controller.session.kind == .windows {
                Button {
                    controller.toggleAudioMute()
                } label: {
                    Image(systemName: controller.isAudioMuted ? "speaker.slash" : "speaker.wave.2")
                        .foregroundStyle(controller.isAudioMuted ? .white.opacity(0.55) : .white)
                        .frame(width: 28, height: 28)
                }
                .accessibilityLabel(controller.isAudioMuted ? "Unmute Audio" : "Mute Audio")
            }

            if controller.zoomScale > 1.01 {
                Button {
                    controller.canvasView?.resetZoom()
                } label: {
                    Text(String(format: "%.1f×", controller.zoomScale))
                        .font(.caption.monospacedDigit().weight(.semibold))
                        .padding(.horizontal, 8)
                        .padding(.vertical, 4)
                        .background(.white.opacity(0.18), in: Capsule())
                }
                .accessibilityLabel("Reset Zoom")
            }

            Button {
                setToolbarVisible(false)
            } label: {
                Image(systemName: "chevron.up")
                    .frame(width: 26, height: 26)
            }
            .accessibilityLabel("Hide Toolbar")
        }
        .font(.subheadline)
        .foregroundStyle(.white)
        .padding(.horizontal, 12)
        .padding(.vertical, 6)
        .background(.black.opacity(0.72), in: Capsule())
        .overlay(Capsule().strokeBorder(.white.opacity(0.14), lineWidth: 0.5))
        .padding(.top, 8)
    }

    private var toolbarHintOverlay: some View {
        VStack(spacing: 12) {
            HStack(spacing: 8) {
                ForEach(0..<3, id: \.self) { _ in
                    Circle()
                        .fill(.white.opacity(0.9))
                        .frame(width: 9, height: 9)
                }
            }
            .padding(.top, 2)

            Text("Three-Finger Tap")
                .font(.headline)
                .foregroundStyle(.white)

            Text("Tap anywhere with three fingers to show or hide the toolbar.")
                .font(.subheadline)
                .multilineTextAlignment(.center)
                .foregroundStyle(.white.opacity(0.8))

            Button("Got It") {
                dismissToolbarHint(hideToolbar: true)
            }
            .buttonStyle(.borderedProminent)
            .controlSize(.small)
            .padding(.top, 2)
        }
        .padding(.horizontal, 22)
        .padding(.vertical, 18)
        .frame(maxWidth: 300)
        .background(.ultraThinMaterial, in: RoundedRectangle(cornerRadius: 18, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: 18, style: .continuous)
                .strokeBorder(.white.opacity(0.14), lineWidth: 0.5)
        )
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }

    private func dismissToolbarHint(hideToolbar: Bool) {
        autoHideTask?.cancel()
        hasSeenToolbarHint = true
        withAnimation(.spring(response: 0.25, dampingFraction: 0.85)) {
            showingToolbarHint = false
            if hideToolbar {
                showToolbar = false
            }
        }
    }

    private func toggleToolbar() {
        if showingToolbarHint {
            dismissToolbarHint(hideToolbar: true)
            return
        }
        setToolbarVisible(!showToolbar)
    }

    private func setToolbarVisible(_ visible: Bool) {
        autoHideTask?.cancel()
        withAnimation(.spring(response: 0.25, dampingFraction: 0.85)) {
            showToolbar = visible
        }
    }

    private func handleStateChange(_ state: SessionState) {
        autoHideTask?.cancel()
        switch state {
        case .connected:
            if !hasSeenToolbarHint {
                withAnimation(.easeInOut(duration: 0.22)) {
                    showToolbar = true
                    showingToolbarHint = true
                }
            } else {
                autoHideTask = Task { @MainActor in
                    try? await Task.sleep(for: .seconds(2.0))
                    guard !Task.isCancelled else { return }
                    withAnimation(.easeInOut(duration: 0.25)) {
                        showToolbar = false
                    }
                }
            }
        case .idle, .connecting, .disconnected:
            withAnimation(.easeInOut(duration: 0.2)) {
                showingToolbarHint = false
                showToolbar = true
            }
        }
    }
}

private struct RemoteCanvasRepresentable: UIViewRepresentable {
    @ObservedObject var controller: SessionController
    let pointerInputMode: PointerInputMode
    let pixelAlignedVideoFrame: CGRect?

    func makeUIView(context: Context) -> RemoteCanvasView {
        let view = RemoteCanvasView(session: controller.session)
        view.pointerInputMode = pointerInputMode
        view.pixelAlignedVideoFrame = pixelAlignedVideoFrame
        controller.attachCanvas(view)
        return view
    }

    func updateUIView(_ uiView: RemoteCanvasView, context: Context) {
        _ = controller.sessionGeneration
        uiView.updateSession(controller.session)
        // Known once connected; the state change brings us here.
        uiView.remoteSystem = controller.session.remoteSystem
        uiView.pointerInputMode = pointerInputMode
        uiView.pixelAlignedVideoFrame = pixelAlignedVideoFrame
        controller.attachCanvas(uiView)
    }
}

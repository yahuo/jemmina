import AVFoundation
import QuartzCore
import UIKit

/// UIKit remote desktop surface implementing:
/// - `contentView { videoLayer, cursorLayer }` with 1x..4x zoom and cursor-follow pan
/// - Direct-touch finger input (default): the finger acts where it lands. A remote that takes touch
///   contacts (`supportsNativeTouch`) gets the fingers themselves; any other gets tap=left,
///   tap-and-hold=right, drag=left drag, 2-finger tap=right, 2-finger scroll vs pinch zoom around the fingers
/// - Trackpad-mode finger input (1-finger move, tap=left, 2-finger tap=right,
///   tap-and-hold drag=left drag, 2-finger scroll vs pinch zoom mutually exclusive)
/// - iPad indirect pointer / mouse absolute positioning (left/right/middle + scroll)
/// - Hardware keyboard passthrough (`pressesBegan` / `pressesEnded`)
/// - ASCII software keyboard (`UIKeyInput`) + sticky modifier accessory bar
final class RemoteCanvasView: UIView, UIKeyInput, UIGestureRecognizerDelegate {
    private var session: any RemoteSession
    private let contentView = UIView()
    private var videoLayer: AVSampleBufferDisplayLayer
    private let cursorLayer = CALayer()
    private let defaultArrowImage: CGImage?
    private let accessoryBar: InputAccessoryBar
    private let shortcutKeyboard: ShortcutKeyboardView
    private var showsShortcutKeyboard = true

    var onZoomScaleChanged: ((CGFloat) -> Void)?
    var onToggleToolbar: (() -> Void)?
    var onSendClipboard: (() -> Void)?

    var remoteSystem: RemoteSystem {
        get { shortcutKeyboard.system }
        set { shortcutKeyboard.system = newValue }
    }

    var pointerInputMode: PointerInputMode = .directTouch {
        didSet {
            guard pointerInputMode != oldValue else { return }
            cancelTapDragIfNeeded()
            cancelNativeTouches()
            cancelHoldRightClick()
            isPendingTapDrag = false
            pendingTapDragStart = nil
            lastSingleTouchPoint = nil
            directTouchStartPoint = nil
            directTouchStartNorm = nil
            // Trackpad mode keeps the cursor on screen; a pinch in direct touch may have left it outside.
            applyZoomTransform()
            refreshCursorVisibility()
        }
    }

    private var remoteVideoSize = CGSize(width: 1920, height: 1080)

    /// Safe-area rect of the session layout in view coordinates. When set (Windows RDP), the framebuffer
    /// is laid out inside it on the device pixel grid, so a desktop sized to that area is shown 1:1.
    var pixelAlignedVideoFrame: CGRect? {
        didSet {
            if pixelAlignedVideoFrame != oldValue {
                setNeedsLayout()
            }
        }
    }
    private var normalizedCursor = CGPoint(x: 0.5, y: 0.5)
    private var cursorState = CursorState.defaultArrow

    private var zoomScale: CGFloat = 1.0
    private var panOffset: CGPoint = .zero
    private let minZoom: CGFloat = 1.0
    private let maxZoom: CGFloat = 4.0

    // Touch gesture state
    private var lastSingleTouchPoint: CGPoint?
    private var directTouchStartPoint: CGPoint?
    private var directTouchStartNorm: CGPoint?
    private var pendingTapDragStart: CGPoint?
    private var isPendingTapDrag = false
    private var lastTapTime: CFAbsoluteTime = 0
    private var isTapDragging = false
    private var touchButtons: PointerButtons = []
    private var tapStabilizer = TapStabilizer()
    private var holdRightClick: DispatchWorkItem?
    private var holdRightClickFired = false

    /// Where the fingers of the current touch sequence go. Decided when its first finger lands and kept
    /// until the next sequence starts, so one sequence never mixes real touches and mouse emulation.
    private enum TouchRoute {
        case emulated
        case native
        /// Fingers that are down do nothing more (a third finger landed, or the contacts were lifted for them).
        case ignored
    }
    private var touchRoute: TouchRoute = .emulated
    private var nativeTouchIDs: [UITouch: Int32] = [:]

    /// A mouse or trackpad was the last thing to move the pointer. Direct touch shows the arrow only then.
    private var usingPointerDevice = false {
        didSet {
            if usingPointerDevice != oldValue {
                refreshCursorVisibility()
            }
        }
    }
    private var fingersDriveView: Bool { pointerInputMode == .directTouch && !usingPointerDevice }

    // Two-finger mutual exclusion (scroll vs pinch)
    private enum TwoFingerMode {
        case undecided
        case scrolling
        case pinching
    }
    private var twoFingerMode: TwoFingerMode = .undecided
    /// The two fingers of this touch sequence already scrolled or pinched, so lifting them is not a tap.
    /// The two-finger tap recognizer still fires after a short scroll or pinch.
    private var twoFingerMoved = false
    private var twoFingerStartCenter: CGPoint = .zero
    private var twoFingerLastCenter: CGPoint = .zero
    private var twoFingerStartDistance: CGFloat = 1
    private var twoFingerStartZoom: CGFloat = 1
    private var twoFingerStartOffset: CGPoint = .zero

    // Hardware & sticky keyboard state
    private var stickyModifiers = StickyModifierStateMachine()
    private var activeHardwareKeys: Set<UInt32> = []
    private var activeHardwareOneShots: (ownerEvdev: UInt32, modifiers: [UInt32])?
    private var activeHardwareButtons: PointerButtons = []

    // Indirect pointer scroll gesture
    private lazy var indirectScrollPan: UIPanGestureRecognizer = {
        let pan = UIPanGestureRecognizer(target: self, action: #selector(handleIndirectScroll(_:)))
        pan.allowedTouchTypes = []
        pan.allowedScrollTypesMask = .all
        pan.minimumNumberOfTouches = 0
        pan.maximumNumberOfTouches = 0
        pan.delegate = self
        return pan
    }()

    private lazy var indirectHover: UIHoverGestureRecognizer = {
        let hover = UIHoverGestureRecognizer(target: self, action: #selector(handleIndirectHover(_:)))
        return hover
    }()

    init(session: any RemoteSession) {
        self.session = session
        self.videoLayer = session.videoPipeline.displayLayer
        self.defaultArrowImage = Self.makeDefaultArrowImage()
        let superLabel: String
        switch session.kind {
        case .mac: superLabel = "Cmd"
        case .windows: superLabel = "Win"
        case .omarchy: superLabel = "Super"
        }
        self.accessoryBar = InputAccessoryBar(superLabel: superLabel)
        self.shortcutKeyboard = ShortcutKeyboardView(system: session.remoteSystem)
        super.init(frame: .zero)
        backgroundColor = .black
        isMultipleTouchEnabled = true
        clipsToBounds = true

        contentView.backgroundColor = .black
        contentView.isUserInteractionEnabled = false
        addSubview(contentView)

        videoLayer.videoGravity = .resizeAspect
        contentView.layer.addSublayer(videoLayer)

        cursorLayer.contentsScale = UIScreen.main.scale
        cursorLayer.zPosition = 10
        contentView.layer.addSublayer(cursorLayer)
        applyCursorAppearance()

        setupAccessoryCallbacks()
        setupTouchGestures()
        addGestureRecognizer(indirectScrollPan)
        addGestureRecognizer(indirectHover)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    // MARK: - Layout & Viewport

    override func layoutSubviews() {
        super.layoutSubviews()
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        contentView.transform = .identity
        contentView.frame = bounds
        layoutVideoLayer()
        applyZoomTransform()
        updateCursorLayerPosition()
        CATransaction.commit()
    }

    func updateSession(_ newSession: any RemoteSession) {
        guard newSession !== session else { return }
        session = newSession
        let newLayer = newSession.videoPipeline.displayLayer
        if newLayer !== videoLayer {
            CATransaction.begin()
            CATransaction.setDisableActions(true)
            videoLayer.removeFromSuperlayer()
            videoLayer = newLayer
            videoLayer.videoGravity = .resizeAspect
            layoutVideoLayer()
            contentView.layer.insertSublayer(videoLayer, below: cursorLayer)
            CATransaction.commit()
        }
    }

    func updateVideoSize(_ size: CGSize) {
        guard size.width > 0, size.height > 0 else { return }
        remoteVideoSize = size
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        layoutVideoLayer()
        applyZoomTransform()
        updateCursorLayerPosition()
        CATransaction.commit()
    }

    func updateCursor(_ cursor: CursorState) {
        cursorState = cursor
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        applyCursorAppearance()
        updateCursorLayerPosition()
        CATransaction.commit()
    }

    func resetZoom() {
        zoomScale = 1.0
        panOffset = .zero
        onZoomScaleChanged?(zoomScale)
        UIView.animate(withDuration: 0.18) {
            self.applyZoomTransform()
        }
    }

    /// Always opens on the shortcut keyboard; a key on each keyboard switches to the other.
    func toggleKeyboard() {
        if isFirstResponder {
            resignFirstResponder()
        } else {
            showsShortcutKeyboard = true
            becomeFirstResponder()
        }
    }

    private func switchKeyboard(toShortcuts: Bool) {
        showsShortcutKeyboard = toShortcuts
        reloadInputViews()
    }

    private func resetStickyModifiers() {
        let lockedToRelease = stickyModifiers.resetAll()
        accessoryBar.updateStickyStates(stickyModifiers)
        for evdev in lockedToRelease where !activeHardwareKeys.contains(evdev) {
            session.sendKey(evdev: evdev, down: false, shifted: false)
        }
    }

    func releaseAllInputs() {
        resetStickyModifiers()
        for evdev in activeHardwareKeys {
            session.sendKey(evdev: evdev, down: false, shifted: false)
        }
        activeHardwareKeys.removeAll()
        releasePendingHardwareOneShots()
        activeHardwareButtons = []
        touchButtons = []
        isTapDragging = false
        isPendingTapDrag = false
        pendingTapDragStart = nil
        cancelNativeTouches()
        cancelHoldRightClick()
        session.releaseAllInputs()
    }

    private var baseVideoRect: CGRect {
        guard let frame = pixelAlignedVideoFrame else {
            return CoordinateMapper.aspectFitRect(videoSize: remoteVideoSize, in: bounds)
        }
        return CoordinateMapper.pixelAlignedFitRect(
            videoSize: remoteVideoSize,
            in: frame,
            displayScale: window?.screen.scale ?? UIScreen.main.scale
        )
    }

    private func layoutVideoLayer() {
        videoLayer.frame = pixelAlignedVideoFrame == nil ? contentView.bounds : baseVideoRect
    }

    private func applyZoomTransform() {
        if fingersDriveView && !isTapDragging {
            // Fingers place the view themselves by pinching; only a drag pushed against an edge scrolls it.
            panOffset = CoordinateMapper.clampedOffset(
                panOffset,
                baseVideoRect: baseVideoRect,
                viewportSize: bounds.size,
                zoom: zoomScale
            )
        } else {
            panOffset = CoordinateMapper.followOffset(
                normalizedCursor: normalizedCursor,
                currentOffset: panOffset,
                baseVideoRect: baseVideoRect,
                viewportSize: bounds.size,
                zoom: zoomScale
            )
        }
        let translate = CGAffineTransform(translationX: panOffset.x, y: panOffset.y)
        let scale = CGAffineTransform(scaleX: zoomScale, y: zoomScale)
        contentView.transform = scale.concatenating(translate)
    }

    private func refreshCursorVisibility() {
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        cursorLayer.isHidden = !cursorState.visible || fingersDriveView
        CATransaction.commit()
    }

    private func applyCursorAppearance() {
        refreshCursorVisibility()
        if let custom = cursorState.image {
            cursorLayer.contents = custom
            let scale = max(UIScreen.main.scale, 1)
            let w = CGFloat(custom.width) / scale
            let h = CGFloat(custom.height) / scale
            cursorLayer.bounds = CGRect(x: 0, y: 0, width: max(w, 12), height: max(h, 12))
            cursorLayer.anchorPoint = CGPoint(
                x: custom.width > 0 ? cursorState.hotspot.x / CGFloat(custom.width) : 0,
                y: custom.height > 0 ? cursorState.hotspot.y / CGFloat(custom.height) : 0
            )
        } else {
            cursorLayer.contents = defaultArrowImage
            cursorLayer.bounds = CGRect(x: 0, y: 0, width: 18, height: 24)
            cursorLayer.anchorPoint = CGPoint(x: 0.1, y: 0.08)
        }
    }

    private func updateCursorLayerPosition() {
        let rect = baseVideoRect
        let x = rect.minX + normalizedCursor.x * rect.width
        let y = rect.minY + normalizedCursor.y * rect.height
        cursorLayer.position = CGPoint(x: x, y: y)
    }

    private func moveCursor(to normalized: CGPoint, buttons: PointerButtons) {
        normalizedCursor = CoordinateMapper.clampNormalized(normalized)
        CATransaction.begin()
        CATransaction.setDisableActions(true)
        updateCursorLayerPosition()
        if zoomScale > 1.001 {
            applyZoomTransform()
        }
        CATransaction.commit()
        session.sendPointer(normalized: normalizedCursor, buttons: buttons)
    }

    private func moveCursorBy(screenDelta: CGPoint, buttons: PointerButtons) {
        let rect = baseVideoRect
        guard rect.width > 0, rect.height > 0 else { return }
        // Trackpad sensitivity scales down gently when zoomed in for fine precision.
        let divisorX = rect.width * zoomScale
        let divisorY = rect.height * zoomScale
        let next = CGPoint(
            x: normalizedCursor.x + screenDelta.x / divisorX,
            y: normalizedCursor.y + screenDelta.y / divisorY
        )
        moveCursor(to: next, buttons: buttons)
    }

    // MARK: - Gestures (Trackpad + Indirect Pointer)

    private func setupTouchGestures() {
        let singleTap = UITapGestureRecognizer(target: self, action: #selector(handleSingleTap(_:)))
        singleTap.numberOfTouchesRequired = 1
        singleTap.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
        singleTap.cancelsTouchesInView = false
        addGestureRecognizer(singleTap)

        let twoFingerTap = UITapGestureRecognizer(target: self, action: #selector(handleTwoFingerTap(_:)))
        twoFingerTap.numberOfTouchesRequired = 2
        twoFingerTap.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
        twoFingerTap.cancelsTouchesInView = false
        addGestureRecognizer(twoFingerTap)

        let threeFingerTap = UITapGestureRecognizer(target: self, action: #selector(handleThreeFingerTap(_:)))
        threeFingerTap.numberOfTouchesRequired = 3
        threeFingerTap.allowedTouchTypes = [NSNumber(value: UITouch.TouchType.direct.rawValue)]
        threeFingerTap.cancelsTouchesInView = false
        addGestureRecognizer(threeFingerTap)
    }

    @objc private func handleSingleTap(_ gr: UITapGestureRecognizer) {
        // A natively forwarded tap already reached the remote as a touch.
        guard gr.state == .ended, touchRoute == .emulated else { return }
        if pointerInputMode == .directTouch {
            let norm = directTouchStartNorm ?? normalizedVideoPointIfInside(from: gr.location(in: contentView))
            directTouchStartPoint = nil
            directTouchStartNorm = nil
            guard !holdRightClickFired, let norm else { return }
            let target = tapStabilizer.register(
                normalized: norm,
                viewPoint: gr.location(in: self),
                now: CACurrentMediaTime()
            )
            moveCursor(to: target, buttons: .left)
            moveCursor(to: target, buttons: [])
        } else {
            lastTapTime = CFAbsoluteTimeGetCurrent()
            session.sendPointer(normalized: normalizedCursor, buttons: .left)
            session.sendPointer(normalized: normalizedCursor, buttons: [])
        }
    }

    @objc private func handleTwoFingerTap(_ gr: UITapGestureRecognizer) {
        guard gr.state == .ended, touchRoute == .emulated, !twoFingerMoved else { return }
        if pointerInputMode == .directTouch {
            guard let norm = normalizedVideoPointIfInside(from: gr.location(in: contentView)) else { return }
            moveCursor(to: norm, buttons: .right)
            moveCursor(to: norm, buttons: [])
        } else {
            session.sendPointer(normalized: normalizedCursor, buttons: .right)
            session.sendPointer(normalized: normalizedCursor, buttons: [])
        }
    }

    @objc private func handleThreeFingerTap(_ gr: UITapGestureRecognizer) {
        guard gr.state == .ended else { return }
        onToggleToolbar?()
    }

    override func touchesBegan(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let all = event?.allTouches else { return }

        // Handle iPad indirect mouse/trackpad button presses with absolute coordinates.
        let indirect = all.filter { $0.type == .indirectPointer }
        if !indirect.isEmpty {
            usingPointerDevice = true
            if let touch = indirect.first {
                let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
                activeHardwareButtons = pointerButtons(from: event?.buttonMask)
                if activeHardwareButtons.isEmpty {
                    activeHardwareButtons = .left
                }
                moveCursor(to: norm, buttons: activeHardwareButtons)
            }
            return
        }

        let direct = all.filter { $0.type == .direct && $0.phase != .ended && $0.phase != .cancelled }
        if !direct.isEmpty, direct.allSatisfy({ touches.contains($0) }) {
            beginTouchSequence()
        }
        if touchRoute != .emulated {
            nativeTouchesBegan(touches, fingerCount: direct.count)
            return
        }
        if direct.count == 1, let touch = direct.first {
            let pt = touch.location(in: self)
            if pointerInputMode == .directTouch {
                // Capture start position without panning contentView yet so zoomed taps stay exact
                // and taps on black letterbox margins do not produce remote clicks.
                directTouchStartNorm = normalizedVideoPointIfInside(from: touch.location(in: contentView))
                directTouchStartPoint = directTouchStartNorm != nil ? pt : nil
                lastSingleTouchPoint = pt
                isTapDragging = false
                if directTouchStartNorm != nil {
                    scheduleHoldRightClick()
                }
            } else {
                lastSingleTouchPoint = pt
                let now = CFAbsoluteTimeGetCurrent()
                if now - lastTapTime <= 0.30 {
                    // Defer sending left-button-down until the finger actually moves so a 2- or
                    // 3-finger gesture right after a tap cannot emit a stray double-click.
                    isPendingTapDrag = true
                    pendingTapDragStart = pt
                } else {
                    isPendingTapDrag = false
                    pendingTapDragStart = nil
                }
            }
        } else if direct.count == 2 {
            isPendingTapDrag = false
            pendingTapDragStart = nil
            cancelTapDragIfNeeded()
            cancelHoldRightClick()
            let pts = direct.map { $0.location(in: self) }
            twoFingerMode = .undecided
            twoFingerStartCenter = midpoint(pts[0], pts[1])
            twoFingerLastCenter = twoFingerStartCenter
            twoFingerStartDistance = max(distance(pts[0], pts[1]), 1)
            twoFingerStartZoom = zoomScale
            lastSingleTouchPoint = nil
            directTouchStartPoint = nil
            directTouchStartNorm = nil
        } else if direct.count >= 3 {
            isPendingTapDrag = false
            pendingTapDragStart = nil
            cancelTapDragIfNeeded()
            cancelHoldRightClick()
            if twoFingerMode == .scrolling {
                session.sendScroll(normalized: normalizedCursor, deltaX: 0, deltaY: 0, stopped: true)
            }
            twoFingerMode = .undecided
            lastSingleTouchPoint = nil
            directTouchStartPoint = nil
            directTouchStartNorm = nil
        }
    }

    override func touchesMoved(_ touches: Set<UITouch>, with event: UIEvent?) {
        guard let all = event?.allTouches else { return }

        let indirect = all.filter { $0.type == .indirectPointer }
        if !indirect.isEmpty, let touch = indirect.first {
            let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
            let maskButtons = pointerButtons(from: event?.buttonMask)
            let effective = maskButtons.isEmpty ? activeHardwareButtons : maskButtons
            moveCursor(to: norm, buttons: effective)
            return
        }

        if touchRoute != .emulated {
            for touch in touches {
                guard let id = nativeTouchIDs[touch] else { continue }
                let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
                session.sendTouch(id: id, phase: .move, normalized: norm)
            }
            return
        }

        let direct = all.filter { $0.type == .direct && $0.phase != .ended && $0.phase != .cancelled }
        if direct.count == 1, let touch = direct.first {
            let pt = touch.location(in: self)
            if pointerInputMode == .directTouch {
                if !isTapDragging,
                   let start = directTouchStartPoint,
                   let startNorm = directTouchStartNorm,
                   distance(pt, start) > 6 {
                    cancelHoldRightClick()
                    isTapDragging = true
                    touchButtons = .left
                    moveCursor(to: startNorm, buttons: .left)
                }
                if isTapDragging {
                    let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
                    moveCursor(to: norm, buttons: .left)
                }
            } else {
                if isPendingTapDrag, let start = pendingTapDragStart {
                    if distance(pt, start) >= 10 {
                        isPendingTapDrag = false
                        pendingTapDragStart = nil
                        isTapDragging = true
                        touchButtons = .left
                        session.sendPointer(normalized: normalizedCursor, buttons: touchButtons)
                        let delta = CGPoint(x: pt.x - start.x, y: pt.y - start.y)
                        moveCursorBy(screenDelta: delta, buttons: touchButtons)
                    }
                    // Hold cursor steady until drag threshold is crossed so left-down
                    // lands on the exact target and a 3-finger tap (<10pt) cannot click.
                } else if let prev = lastSingleTouchPoint {
                    let delta = CGPoint(x: pt.x - prev.x, y: pt.y - prev.y)
                    moveCursorBy(screenDelta: delta, buttons: touchButtons)
                }
            }
            lastSingleTouchPoint = pt
        } else if direct.count == 2 {
            let pts = direct.map { $0.location(in: self) }
            let center = midpoint(pts[0], pts[1])
            let dist = max(distance(pts[0], pts[1]), 1)

            if twoFingerMode == .undecided {
                let distChange = abs(dist - twoFingerStartDistance)
                let panChange = distance(center, twoFingerStartCenter)
                if distChange > 18 && distChange >= panChange * 0.9 {
                    twoFingerMoved = true
                    twoFingerMode = .pinching
                    if fingersDriveView {
                        // Measure from here on, so the view does not jump by the travel spent deciding.
                        twoFingerStartCenter = center
                        twoFingerStartDistance = dist
                        twoFingerStartOffset = panOffset
                    }
                } else if panChange > 10 {
                    twoFingerMoved = true
                    if pointerInputMode == .directTouch {
                        let contentPts = direct.map { $0.location(in: contentView) }
                        let contentMid = midpoint(contentPts[0], contentPts[1])
                        guard let norm = normalizedVideoPointIfInside(from: contentMid) else {
                            twoFingerLastCenter = center
                            return
                        }
                        moveCursor(to: norm, buttons: [])
                    }
                    twoFingerMode = .scrolling
                }
            }

            switch twoFingerMode {
            case .pinching:
                let ratio = dist / twoFingerStartDistance
                zoomScale = min(max(twoFingerStartZoom * ratio, minZoom), maxZoom)
                if fingersDriveView {
                    panOffset = CoordinateMapper.pinchOffset(
                        startOffset: twoFingerStartOffset,
                        startZoom: twoFingerStartZoom,
                        zoom: zoomScale,
                        startCentroid: twoFingerStartCenter,
                        centroid: center,
                        viewportSize: bounds.size
                    )
                }
                onZoomScaleChanged?(zoomScale)
                CATransaction.begin()
                CATransaction.setDisableActions(true)
                applyZoomTransform()
                CATransaction.commit()
            case .scrolling:
                let dx = Double(center.x - twoFingerLastCenter.x) * 0.6
                let dy = Double(center.y - twoFingerLastCenter.y) * 0.6
                if dx != 0 || dy != 0 {
                    session.sendScroll(normalized: normalizedCursor, deltaX: dx, deltaY: dy, stopped: false)
                }
            case .undecided:
                break
            }
            twoFingerLastCenter = center
        }
    }

    override func touchesEnded(_ touches: Set<UITouch>, with event: UIEvent?) {
        handleTouchesFinished(touches, with: event, isCancel: false)
    }

    override func touchesCancelled(_ touches: Set<UITouch>, with event: UIEvent?) {
        handleTouchesFinished(touches, with: event, isCancel: true)
    }

    private func handleTouchesFinished(_ touches: Set<UITouch>, with event: UIEvent?, isCancel: Bool) {
        if touches.contains(where: { $0.type == .indirectPointer }) {
            let remainingButtons = pointerButtons(from: event?.buttonMask)
            activeHardwareButtons = remainingButtons
            if let touch = touches.first(where: { $0.type == .indirectPointer }) {
                let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
                moveCursor(to: norm, buttons: remainingButtons)
            } else {
                session.sendPointer(normalized: normalizedCursor, buttons: remainingButtons)
            }
            return
        }

        if touchRoute != .emulated {
            for touch in touches {
                guard let id = nativeTouchIDs.removeValue(forKey: touch) else { continue }
                let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
                session.sendTouch(id: id, phase: isCancel ? .cancel : .up, normalized: norm)
            }
            return
        }

        cancelHoldRightClick()
        let remainingDirect = (event?.allTouches ?? []).filter {
            $0.type == .direct && $0.phase != .ended && $0.phase != .cancelled
        }
        if remainingDirect.count < 2 && twoFingerMode == .scrolling {
            session.sendScroll(normalized: normalizedCursor, deltaX: 0, deltaY: 0, stopped: true)
            twoFingerMode = .undecided
        } else if remainingDirect.count < 2 && twoFingerMode == .pinching {
            twoFingerMode = .undecided
        }

        if remainingDirect.isEmpty {
            lastSingleTouchPoint = nil
            isPendingTapDrag = false
            pendingTapDragStart = nil
            if isCancel || isTapDragging {
                directTouchStartPoint = nil
                directTouchStartNorm = nil
            }
            cancelTapDragIfNeeded()
        } else if remainingDirect.count == 1, let touch = remainingDirect.first {
            lastSingleTouchPoint = touch.location(in: self)
            isPendingTapDrag = false
            pendingTapDragStart = nil
            directTouchStartPoint = nil
            directTouchStartNorm = nil
        }
    }

    private func cancelTapDragIfNeeded() {
        if isTapDragging {
            isTapDragging = false
            touchButtons = []
            session.sendPointer(normalized: normalizedCursor, buttons: [])
        }
    }

    // MARK: - Direct Touch

    private func beginTouchSequence() {
        cancelNativeTouches()
        cancelHoldRightClick()
        holdRightClickFired = false
        twoFingerMoved = false
        usingPointerDevice = false
        touchRoute = pointerInputMode == .directTouch && session.supportsNativeTouch ? .native : .emulated
    }

    private func nativeTouchesBegan(_ touches: Set<UITouch>, fingerCount: Int) {
        guard touchRoute == .native else { return }
        if fingerCount >= 3 {
            // Three fingers are the local toolbar gesture, not a remote one.
            cancelNativeTouches()
            return
        }
        for touch in touches where touch.type == .direct {
            guard let norm = normalizedVideoPointIfInside(from: touch.location(in: contentView)),
                  let id = (Int32(1)...10).first(where: { !nativeTouchIDs.values.contains($0) })
            else { continue }
            nativeTouchIDs[touch] = id
            session.sendTouch(id: id, phase: .down, normalized: norm)
        }
    }

    /// Lifts every finger the remote still sees as down, and leaves the fingers that are on the glass idle
    /// until they lift. A contact left down would keep pressing on the remote.
    private func cancelNativeTouches() {
        for (touch, id) in nativeTouchIDs {
            let norm = absoluteNormalizedPoint(from: touch.location(in: contentView))
            session.sendTouch(id: id, phase: .cancel, normalized: norm)
        }
        nativeTouchIDs.removeAll()
        if touchRoute == .native {
            touchRoute = .ignored
        }
    }

    private func scheduleHoldRightClick() {
        cancelHoldRightClick()
        let work = DispatchWorkItem { [weak self] in
            self?.fireHoldRightClick()
        }
        holdRightClick = work
        DispatchQueue.main.asyncAfter(deadline: .now() + 0.5, execute: work)
    }

    private func cancelHoldRightClick() {
        holdRightClick?.cancel()
        holdRightClick = nil
    }

    private func fireHoldRightClick() {
        holdRightClick = nil
        guard let norm = directTouchStartNorm else { return }
        // The finger is spent: lifting or moving it must not left click or drag as well.
        directTouchStartPoint = nil
        directTouchStartNorm = nil
        holdRightClickFired = true
        moveCursor(to: norm, buttons: .right)
        moveCursor(to: norm, buttons: [])
    }

    @objc private func handleIndirectHover(_ gr: UIHoverGestureRecognizer) {
        switch gr.state {
        case .began, .changed:
            usingPointerDevice = true
            let norm = absoluteNormalizedPoint(from: gr.location(in: contentView))
            moveCursor(to: norm, buttons: activeHardwareButtons)
        default:
            break
        }
    }

    @objc private func handleIndirectScroll(_ gr: UIPanGestureRecognizer) {
        switch gr.state {
        case .changed:
            let translation = gr.translation(in: self)
            gr.setTranslation(.zero, in: self)
            if translation.x != 0 || translation.y != 0 {
                session.sendScroll(
                    normalized: normalizedCursor,
                    deltaX: Double(translation.x) * 0.8,
                    deltaY: Double(translation.y) * 0.8,
                    stopped: false
                )
            }
        case .ended, .cancelled:
            session.sendScroll(normalized: normalizedCursor, deltaX: 0, deltaY: 0, stopped: true)
        default:
            break
        }
    }

    private func normalizedVideoPointIfInside(from contentPoint: CGPoint) -> CGPoint? {
        CoordinateMapper.normalizedPointIfInside(contentPoint, in: baseVideoRect)
    }

    private func absoluteNormalizedPoint(from contentPoint: CGPoint) -> CGPoint {
        let rect = baseVideoRect
        guard rect.width > 0, rect.height > 0 else { return normalizedCursor }
        return CoordinateMapper.clampNormalized(
            CGPoint(
                x: (contentPoint.x - rect.minX) / rect.width,
                y: (contentPoint.y - rect.minY) / rect.height
            )
        )
    }

    private func pointerButtons(from mask: UIEvent.ButtonMask?) -> PointerButtons {
        guard let mask else { return [] }
        var buttons: PointerButtons = []
        if mask.contains(.primary) { buttons.insert(.left) }
        if mask.contains(.secondary) { buttons.insert(.right) }
        if mask.rawValue & (1 << 2) != 0 { buttons.insert(.middle) }
        return buttons
    }

    func gestureRecognizer(
        _ gestureRecognizer: UIGestureRecognizer,
        shouldRecognizeSimultaneouslyWith otherGestureRecognizer: UIGestureRecognizer
    ) -> Bool {
        true
    }

    // MARK: - Software Keyboard (`UIKeyInput`) & Accessory Bar

    override var canBecomeFirstResponder: Bool { true }
    override var inputAccessoryView: UIView? { showsShortcutKeyboard ? nil : accessoryBar }
    /// nil shows the system keyboard.
    override var inputView: UIView? { showsShortcutKeyboard ? shortcutKeyboard : nil }

    var hasText: Bool { true }
    var keyboardType: UIKeyboardType {
        get { .asciiCapable }
        set {}
    }
    var autocorrectionType: UITextAutocorrectionType {
        get { .no }
        set {}
    }
    var autocapitalizationType: UITextAutocapitalizationType {
        get { .none }
        set {}
    }
    var spellCheckingType: UITextSpellCheckingType {
        get { .no }
        set {}
    }
    var smartQuotesType: UITextSmartQuotesType {
        get { .no }
        set {}
    }
    var smartDashesType: UITextSmartDashesType {
        get { .no }
        set {}
    }
    var smartInsertDeleteType: UITextSmartInsertDeleteType {
        get { .no }
        set {}
    }

    func insertText(_ text: String) {
        for scalar in text.unicodeScalars {
            guard let stroke = KeyMap.asciiToUSKeyStroke(scalar) else { continue }
            sendSynthesizedKey(evdev: stroke.evdev, needsShift: stroke.shift)
        }
    }

    func deleteBackward() {
        sendSynthesizedKey(evdev: KeyMap.evdevBackspace, needsShift: false)
    }

    private func releasePendingHardwareOneShots() {
        guard let pending = activeHardwareOneShots else { return }
        activeHardwareOneShots = nil
        for mod in pending.modifiers.reversed()
        where !activeHardwareKeys.contains(mod) && !stickyModifiers.isLocked(evdev: mod) {
            session.sendKey(evdev: mod, down: false, shifted: false)
        }
    }

    private func sendSynthesizedKey(evdev: UInt32, needsShift: Bool) {
        sendChord(modifiers: needsShift ? [KeyMap.evdevLeftShift] : [], key: evdev)
    }

    private func sendChord(modifiers: [UInt32], key: UInt32?) {
        releasePendingHardwareOneShots()
        let oneShots = stickyModifiers.consumeOneShots()
        let locked = StickyModifier.allCases.map(\.evdevKeycode).filter(stickyModifiers.isLocked)
        let transitions = KeyTransition.chord(
            modifiers: oneShots + modifiers,
            key: key,
            held: activeHardwareKeys.union(locked)
        )
        for transition in transitions {
            session.sendKey(evdev: transition.evdev, down: transition.down, shifted: transition.shifted)
        }
        accessoryBar.updateStickyStates(stickyModifiers)
    }

    private func setupAccessoryCallbacks() {
        accessoryBar.onSpecialKey = { [weak self] evdev in
            self?.sendSynthesizedKey(evdev: evdev, needsShift: false)
        }
        accessoryBar.onModifierTap = { [weak self] mod in
            guard let self else { return }
            self.releasePendingHardwareOneShots()
            let effect = self.stickyModifiers.tap(mod)
            for transition in effect.remoteTransitions where !self.activeHardwareKeys.contains(transition.evdev) {
                self.session.sendKey(evdev: transition.evdev, down: transition.down, shifted: false)
            }
            self.accessoryBar.updateStickyStates(self.stickyModifiers)
        }
        shortcutKeyboard.onShortcut = { [weak self] shortcut in
            guard let self else { return }
            // Modifiers left on in the accessory bar are not visible here and would change the shortcut.
            self.resetStickyModifiers()
            switch shortcut.action {
            case let .chord(modifiers, key): self.sendChord(modifiers: modifiers, key: key)
            case .ctrlAltDel: self.session.sendCtrlAltDel()
            }
        }
        accessoryBar.onSendClipboard = { [weak self] in
            self?.onSendClipboard?()
        }
        shortcutKeyboard.onShowSystemKeyboard = { [weak self] in
            self?.switchKeyboard(toShortcuts: false)
        }
        accessoryBar.onShowShortcutKeyboard = { [weak self] in
            self?.switchKeyboard(toShortcuts: true)
        }
    }

    // MARK: - Hardware Keyboard Passthrough

    private static func isModifierEvdev(_ evdev: UInt32) -> Bool {
        switch evdev {
        case KeyMap.evdevLeftCtrl, KeyMap.evdevRightCtrl,
             KeyMap.evdevLeftAlt, KeyMap.evdevRightAlt,
             KeyMap.evdevLeftMeta, KeyMap.evdevRightMeta,
             KeyMap.evdevLeftShift, KeyMap.evdevRightShift:
            return true
        default:
            return false
        }
    }

    override func pressesBegan(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        var handled = false
        for press in presses {
            guard let key = press.key, let evdev = KeyMap.hidUsageToEvdev(key.keyCode) else {
                continue
            }
            handled = true
            releasePendingHardwareOneShots()
            let oneShots: [UInt32]
            if !Self.isModifierEvdev(evdev) {
                oneShots = stickyModifiers.consumeOneShots()
                if !oneShots.isEmpty {
                    let toPress = oneShots.filter { !activeHardwareKeys.contains($0) }
                    if !toPress.isEmpty {
                        for mod in toPress {
                            session.sendKey(evdev: mod, down: true, shifted: false)
                        }
                        activeHardwareOneShots = (ownerEvdev: evdev, modifiers: toPress)
                    }
                    accessoryBar.updateStickyStates(stickyModifiers)
                }
            } else {
                oneShots = []
            }
            let shifted = key.modifierFlags.contains(.shift)
                || stickyModifiers.hasActiveShift
                || oneShots.contains(KeyMap.evdevLeftShift)
            let alreadyLocked = stickyModifiers.isLocked(evdev: evdev)
            activeHardwareKeys.insert(evdev)
            if !alreadyLocked {
                session.sendKey(evdev: evdev, down: true, shifted: shifted)
            }
        }
        if !handled {
            super.pressesBegan(presses, with: event)
        }
    }

    override func pressesEnded(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        handleHardwareRelease(presses, with: event, isCancel: false)
    }

    override func pressesCancelled(_ presses: Set<UIPress>, with event: UIPressesEvent?) {
        handleHardwareRelease(presses, with: event, isCancel: true)
    }

    private func handleHardwareRelease(_ presses: Set<UIPress>, with event: UIPressesEvent?, isCancel: Bool) {
        var handled = false
        for press in presses {
            guard let key = press.key, let evdev = KeyMap.hidUsageToEvdev(key.keyCode) else {
                continue
            }
            handled = true
            activeHardwareKeys.remove(evdev)
            let ownedOneShots = activeHardwareOneShots?.ownerEvdev == evdev ? activeHardwareOneShots?.modifiers : nil
            let shifted = key.modifierFlags.contains(.shift)
                || stickyModifiers.hasActiveShift
                || (ownedOneShots?.contains(KeyMap.evdevLeftShift) ?? false)
            if !stickyModifiers.isLocked(evdev: evdev) {
                session.sendKey(evdev: evdev, down: false, shifted: shifted)
            }
            if ownedOneShots != nil {
                releasePendingHardwareOneShots()
            }
        }
        if !handled {
            if isCancel {
                super.pressesCancelled(presses, with: event)
            } else {
                super.pressesEnded(presses, with: event)
            }
        }
    }

    // MARK: - Helpers

    private func midpoint(_ a: CGPoint, _ b: CGPoint) -> CGPoint {
        CGPoint(x: (a.x + b.x) / 2, y: (a.y + b.y) / 2)
    }

    private func distance(_ a: CGPoint, _ b: CGPoint) -> CGFloat {
        hypot(a.x - b.x, a.y - b.y)
    }

    private static func makeDefaultArrowImage() -> CGImage? {
        let size = CGSize(width: 36, height: 48)
        let renderer = UIGraphicsImageRenderer(size: size)
        let img = renderer.image { ctx in
            let path = UIBezierPath()
            path.move(to: CGPoint(x: 4, y: 4))
            path.addLine(to: CGPoint(x: 4, y: 40))
            path.addLine(to: CGPoint(x: 13, y: 31))
            path.addLine(to: CGPoint(x: 20, y: 44))
            path.addLine(to: CGPoint(x: 25, y: 41))
            path.addLine(to: CGPoint(x: 18, y: 28))
            path.addLine(to: CGPoint(x: 31, y: 28))
            path.close()
            ctx.cgContext.setFillColor(UIColor.black.cgColor)
            ctx.cgContext.setStrokeColor(UIColor.white.cgColor)
            ctx.cgContext.setLineWidth(2.4)
            ctx.cgContext.addPath(path.cgPath)
            ctx.cgContext.drawPath(using: .fillStroke)
        }
        return img.cgImage
    }
}

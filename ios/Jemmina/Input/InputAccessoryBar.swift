import UIKit

/// Keyboard accessory bar providing Esc, Tab, sticky modifiers (Ctrl/Alt/Cmd/Shift),
/// arrow keys, clipboard send, and keyboard dismiss.
final class InputAccessoryBar: UIInputView {
    var onSpecialKey: ((UInt32) -> Void)?
    var onModifierTap: ((StickyModifier) -> Void)?
    var onSendCtrlAltDel: (() -> Void)?
    var onSendClipboard: (() -> Void)?
    var onDismissKeyboard: (() -> Void)?

    private var modifierButtons: [StickyModifier: UIButton] = [:]

    init(superLabel: String, showCtrlAltDel: Bool = false) {
        super.init(frame: CGRect(x: 0, y: 0, width: 320, height: 46), inputViewStyle: .keyboard)
        allowsSelfSizing = true
        setupViews(superLabel: superLabel, showCtrlAltDel: showCtrlAltDel)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var intrinsicContentSize: CGSize {
        CGSize(width: UIView.noIntrinsicMetric, height: 46)
    }

    func updateStickyStates(_ machine: StickyModifierStateMachine) {
        for (mod, button) in modifierButtons {
            let state = machine.state(of: mod)
            var cfg = button.configuration ?? UIButton.Configuration.filled()
            switch state {
            case .off:
                cfg.baseBackgroundColor = UIColor.secondarySystemFill
                cfg.baseForegroundColor = UIColor.label
            case .oneShot:
                cfg.baseBackgroundColor = UIColor.systemBlue.withAlphaComponent(0.75)
                cfg.baseForegroundColor = UIColor.white
            case .locked:
                cfg.baseBackgroundColor = UIColor.systemOrange
                cfg.baseForegroundColor = UIColor.white
            }
            button.configuration = cfg
        }
    }

    private func setupViews(superLabel: String, showCtrlAltDel: Bool) {
        let scroll = UIScrollView()
        scroll.showsHorizontalScrollIndicator = false
        scroll.contentInsetAdjustmentBehavior = .never
        scroll.translatesAutoresizingMaskIntoConstraints = false
        addSubview(scroll)

        let container = UIView()
        container.translatesAutoresizingMaskIntoConstraints = false
        scroll.addSubview(container)

        let stack = UIStackView()
        stack.axis = .horizontal
        stack.spacing = 6
        stack.alignment = .center
        stack.translatesAutoresizingMaskIntoConstraints = false
        container.addSubview(stack)

        let preferredContainerWidth = container.widthAnchor.constraint(
            equalTo: scroll.frameLayoutGuide.widthAnchor
        )
        preferredContainerWidth.priority = .defaultLow

        NSLayoutConstraint.activate([
            scroll.leadingAnchor.constraint(equalTo: safeAreaLayoutGuide.leadingAnchor),
            scroll.trailingAnchor.constraint(equalTo: safeAreaLayoutGuide.trailingAnchor),
            scroll.topAnchor.constraint(equalTo: topAnchor),
            scroll.bottomAnchor.constraint(equalTo: bottomAnchor),

            container.leadingAnchor.constraint(equalTo: scroll.contentLayoutGuide.leadingAnchor),
            container.trailingAnchor.constraint(equalTo: scroll.contentLayoutGuide.trailingAnchor),
            container.topAnchor.constraint(equalTo: scroll.contentLayoutGuide.topAnchor),
            container.bottomAnchor.constraint(equalTo: scroll.contentLayoutGuide.bottomAnchor),
            container.heightAnchor.constraint(equalTo: scroll.frameLayoutGuide.heightAnchor),
            container.widthAnchor.constraint(greaterThanOrEqualTo: scroll.frameLayoutGuide.widthAnchor),
            preferredContainerWidth,

            stack.centerXAnchor.constraint(equalTo: container.centerXAnchor),
            stack.centerYAnchor.constraint(equalTo: container.centerYAnchor),
            stack.leadingAnchor.constraint(greaterThanOrEqualTo: container.leadingAnchor, constant: 8),
            stack.trailingAnchor.constraint(lessThanOrEqualTo: container.trailingAnchor, constant: -8),
            stack.heightAnchor.constraint(equalToConstant: 36),
        ])

        stack.addArrangedSubview(makeKeyButton(title: "Esc", evdev: KeyMap.evdevEsc))
        stack.addArrangedSubview(makeKeyButton(title: "Tab", evdev: KeyMap.evdevTab))

        for mod in StickyModifier.allCases {
            let title = (mod == .superKey) ? superLabel : mod.shortLabel
            let btn = makeButton(title: title) { [weak self] in
                self?.onModifierTap?(mod)
            }
            modifierButtons[mod] = btn
            stack.addArrangedSubview(btn)
        }

        stack.addArrangedSubview(makeKeyButton(systemImage: "arrow.left", accessibilityLabel: "Left", evdev: KeyMap.evdevLeft))
        stack.addArrangedSubview(makeKeyButton(systemImage: "arrow.up", accessibilityLabel: "Up", evdev: KeyMap.evdevUp))
        stack.addArrangedSubview(makeKeyButton(systemImage: "arrow.down", accessibilityLabel: "Down", evdev: KeyMap.evdevDown))
        stack.addArrangedSubview(makeKeyButton(systemImage: "arrow.right", accessibilityLabel: "Right", evdev: KeyMap.evdevRight))

        if showCtrlAltDel {
            let cadBtn = makeButton(title: "Ctrl+Alt+Del") { [weak self] in
                self?.onSendCtrlAltDel?()
            }
            stack.addArrangedSubview(cadBtn)
        }

        let pasteBtn = makeButton(systemImage: "doc.on.clipboard", width: 38, accessibilityLabel: "Send Clipboard") { [weak self] in
            self?.onSendClipboard?()
        }
        stack.addArrangedSubview(pasteBtn)

        let dismissBtn = makeButton(
            systemImage: "keyboard.chevron.compact.down",
            width: 40,
            accessibilityLabel: "Dismiss Keyboard"
        ) { [weak self] in
            self?.onDismissKeyboard?()
        }
        stack.addArrangedSubview(dismissBtn)
    }

    private func makeKeyButton(title: String, evdev: UInt32) -> UIButton {
        makeButton(title: title) { [weak self] in
            self?.onSpecialKey?(evdev)
        }
    }

    private func makeKeyButton(systemImage: String, accessibilityLabel: String, evdev: UInt32) -> UIButton {
        makeButton(systemImage: systemImage, width: 36, accessibilityLabel: accessibilityLabel) { [weak self] in
            self?.onSpecialKey?(evdev)
        }
    }

    private func makeButton(
        title: String? = nil,
        systemImage: String? = nil,
        width: CGFloat? = nil,
        accessibilityLabel: String? = nil,
        action: @escaping () -> Void
    ) -> UIButton {
        var cfg = UIButton.Configuration.filled()
        cfg.baseBackgroundColor = .secondarySystemFill
        cfg.baseForegroundColor = .label
        cfg.cornerStyle = .medium
        cfg.contentInsets = NSDirectionalEdgeInsets(
            top: 6,
            leading: title != nil ? 10 : 6,
            bottom: 6,
            trailing: title != nil ? 10 : 6
        )
        if let title {
            cfg.title = title
            cfg.titleTextAttributesTransformer = UIConfigurationTextAttributesTransformer { incoming in
                var out = incoming
                out.font = UIFont.systemFont(ofSize: 13, weight: .medium)
                return out
            }
        }
        if let systemImage {
            let symbolConfig = UIImage.SymbolConfiguration(pointSize: 13, weight: .medium)
            cfg.image = UIImage(systemName: systemImage, withConfiguration: symbolConfig)
        }
        let btn = UIButton(configuration: cfg, primaryAction: UIAction { _ in action() })
        btn.translatesAutoresizingMaskIntoConstraints = false
        btn.heightAnchor.constraint(equalToConstant: 34).isActive = true
        if let width {
            btn.widthAnchor.constraint(equalToConstant: width).isActive = true
        }
        if let accessibilityLabel {
            btn.accessibilityLabel = accessibilityLabel
        }
        return btn
    }
}

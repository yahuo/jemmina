import UIKit

/// Keyboard accessory bar providing Esc, Tab, sticky modifiers (Ctrl/Alt/Cmd/Shift),
/// arrow keys, clipboard send, and the switch to the shortcut keyboard.
final class InputAccessoryBar: KeyboardBar {
    var onSpecialKey: ((UInt32) -> Void)?
    var onModifierTap: ((StickyModifier) -> Void)?
    var onSendClipboard: (() -> Void)?

    private var modifierButtons: [StickyModifier: UIButton] = [:]

    init(superLabel: String) {
        super.init(switchImage: "command", switchLabel: "Shortcut Keyboard")
        setupViews(superLabel: superLabel)
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override var intrinsicContentSize: CGSize {
        CGSize(width: UIView.noIntrinsicMetric, height: Self.height)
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

    private func setupViews(superLabel: String) {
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

        let pasteBtn = makeButton(systemImage: "doc.on.clipboard", width: 38, accessibilityLabel: "Send Clipboard") { [weak self] in
            self?.onSendClipboard?()
        }
        stack.addArrangedSubview(pasteBtn)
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
}

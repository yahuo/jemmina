import UIKit

/// Replaces the system keyboard with the common shortcuts of the remote system.
final class ShortcutKeyboardView: KeyboardBar {
    var onShortcut: ((RemoteShortcut) -> Void)?

    var system: RemoteSystem {
        didSet {
            if system != oldValue { rebuild() }
        }
    }

    init(system: RemoteSystem) {
        self.system = system
        super.init(switchImage: "keyboard", switchLabel: "System Keyboard")
        translatesAutoresizingMaskIntoConstraints = false
        let bottom = safeAreaLayoutGuide.bottomAnchor.constraint(equalTo: topAnchor, constant: Self.height)
        bottom.priority = .defaultHigh
        bottom.isActive = true
        rebuild()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    private func rebuild() {
        stack.arrangedSubviews.forEach { $0.removeFromSuperview() }

        let (main, trailing) = RemoteShortcut.shortcuts(for: system)
        let buttons = main.map(makeShortcutButton)
        buttons.forEach(stack.addArrangedSubview)
        if let last = buttons.last { stack.setCustomSpacing(18, after: last) }
        stack.addArrangedSubview(makeShortcutButton(trailing))
    }

    private func makeShortcutButton(_ shortcut: RemoteShortcut) -> UIButton {
        makeButton(systemImage: shortcut.systemImage, width: 44, accessibilityLabel: shortcut.title) { [weak self] in
            self?.onShortcut?(shortcut)
        }
    }
}

import UIKit

/// Replaces the system keyboard with the common shortcuts of the remote system.
/// It stays short because the remote picture does not shrink to make room for it.
final class ShortcutKeyboardView: UIInputView {
    var onShortcut: ((RemoteShortcut) -> Void)?
    var onShowSystemKeyboard: (() -> Void)?

    var system: RemoteSystem {
        didSet {
            if system != oldValue { rebuild() }
        }
    }

    private static let buttonHeight: CGFloat = 44
    private static let spacing: CGFloat = 6

    private let content = UIStackView()

    init(system: RemoteSystem) {
        self.system = system
        super.init(frame: CGRect(x: 0, y: 0, width: 320, height: 110), inputViewStyle: .keyboard)
        allowsSelfSizing = true
        translatesAutoresizingMaskIntoConstraints = false

        content.spacing = 18
        content.translatesAutoresizingMaskIntoConstraints = false
        addSubview(content)
        let bottom = content.bottomAnchor.constraint(equalTo: safeAreaLayoutGuide.bottomAnchor, constant: -8)
        bottom.priority = .defaultHigh
        NSLayoutConstraint.activate([
            content.leadingAnchor.constraint(equalTo: safeAreaLayoutGuide.leadingAnchor, constant: 8),
            content.trailingAnchor.constraint(equalTo: safeAreaLayoutGuide.trailingAnchor, constant: -8),
            content.topAnchor.constraint(equalTo: topAnchor, constant: 4),
            bottom,
        ])
        rebuild()
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    override func traitCollectionDidChange(_ previousTraitCollection: UITraitCollection?) {
        super.traitCollectionDidChange(previousTraitCollection)
        if traitCollection.verticalSizeClass != previousTraitCollection?.verticalSizeClass {
            rebuild()
        }
    }

    private func rebuild() {
        content.arrangedSubviews.forEach { $0.removeFromSuperview() }

        let switchButton = makeButton(systemImage: "keyboard", title: "System Keyboard") { [weak self] in
            self?.onShowSystemKeyboard?()
        }
        switchButton.widthAnchor.constraint(equalToConstant: 48).isActive = true
        content.addArrangedSubview(switchButton)

        let (main, trailing) = RemoteShortcut.shortcuts(for: system)
        let rowCount = traitCollection.verticalSizeClass == .compact ? 1 : 2
        let columns = (main.count + rowCount - 1) / rowCount
        let grid = UIStackView()
        grid.axis = .vertical
        grid.spacing = Self.spacing
        grid.distribution = .fillEqually
        for start in stride(from: 0, to: main.count, by: columns) {
            let row = UIStackView(arrangedSubviews: main[start..<min(start + columns, main.count)].map(makeShortcutButton))
            row.spacing = Self.spacing
            row.distribution = .fillEqually
            row.heightAnchor.constraint(equalToConstant: Self.buttonHeight).isActive = true
            grid.addArrangedSubview(row)
        }
        content.addArrangedSubview(grid)

        let trailingButton = makeShortcutButton(trailing)
        trailingButton.widthAnchor.constraint(equalToConstant: 66).isActive = true
        content.addArrangedSubview(trailingButton)
    }

    private func makeShortcutButton(_ shortcut: RemoteShortcut) -> UIButton {
        makeButton(systemImage: shortcut.systemImage, title: shortcut.title) { [weak self] in
            self?.onShortcut?(shortcut)
        }
    }

    private func makeButton(systemImage: String, title: String, action: @escaping () -> Void) -> UIButton {
        var cfg = UIButton.Configuration.filled()
        cfg.baseBackgroundColor = .secondarySystemFill
        cfg.baseForegroundColor = .label
        cfg.cornerStyle = .medium
        cfg.image = UIImage(
            systemName: systemImage,
            withConfiguration: UIImage.SymbolConfiguration(pointSize: 18, weight: .medium)
        )
        let button = UIButton(configuration: cfg, primaryAction: UIAction { _ in action() })
        button.accessibilityLabel = title
        return button
    }
}

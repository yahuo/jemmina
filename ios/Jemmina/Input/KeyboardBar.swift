import UIKit

/// A row of keys that scrolls sideways, with the key that switches keyboards pinned on the right.
class KeyboardBar: UIInputView {
    static let height: CGFloat = 46

    var onSwitchKeyboard: (() -> Void)?

    let stack = UIStackView()

    init(switchImage: String, switchLabel: String) {
        super.init(frame: CGRect(x: 0, y: 0, width: 320, height: Self.height), inputViewStyle: .keyboard)
        allowsSelfSizing = true

        // Outside the scroll view, so it stays visible in portrait.
        let switchButton = makeButton(systemImage: switchImage, width: 40, accessibilityLabel: switchLabel) { [weak self] in
            self?.onSwitchKeyboard?()
        }
        addSubview(switchButton)

        let scroll = UIScrollView()
        scroll.showsHorizontalScrollIndicator = false
        scroll.contentInsetAdjustmentBehavior = .never
        scroll.translatesAutoresizingMaskIntoConstraints = false
        addSubview(scroll)

        stack.axis = .horizontal
        stack.spacing = 6
        stack.alignment = .center
        stack.translatesAutoresizingMaskIntoConstraints = false
        scroll.addSubview(stack)

        // All keys sit together in the middle when they fit; otherwise the row fills the width and scrolls.
        let row = UILayoutGuide()
        addLayoutGuide(row)
        let fitsKeys = scroll.widthAnchor.constraint(equalTo: stack.widthAnchor, constant: 8)
        // Below the compression resistance of the titles, or they are squeezed instead of scrolling.
        fitsKeys.priority = UILayoutPriority(500)
        let centered = row.centerXAnchor.constraint(equalTo: safeAreaLayoutGuide.centerXAnchor)
        centered.priority = .defaultLow

        NSLayoutConstraint.activate([
            row.leadingAnchor.constraint(greaterThanOrEqualTo: safeAreaLayoutGuide.leadingAnchor),
            row.trailingAnchor.constraint(lessThanOrEqualTo: safeAreaLayoutGuide.trailingAnchor, constant: -8),
            fitsKeys,
            centered,

            scroll.leadingAnchor.constraint(equalTo: row.leadingAnchor),
            scroll.trailingAnchor.constraint(equalTo: switchButton.leadingAnchor, constant: -stack.spacing),
            scroll.topAnchor.constraint(equalTo: topAnchor),
            scroll.heightAnchor.constraint(equalToConstant: Self.height),
            switchButton.trailingAnchor.constraint(equalTo: row.trailingAnchor),
            switchButton.centerYAnchor.constraint(equalTo: scroll.centerYAnchor),

            stack.leadingAnchor.constraint(equalTo: scroll.contentLayoutGuide.leadingAnchor, constant: 8),
            stack.trailingAnchor.constraint(equalTo: scroll.contentLayoutGuide.trailingAnchor),
            stack.topAnchor.constraint(equalTo: scroll.contentLayoutGuide.topAnchor),
            stack.bottomAnchor.constraint(equalTo: scroll.contentLayoutGuide.bottomAnchor),
            stack.heightAnchor.constraint(equalTo: scroll.frameLayoutGuide.heightAnchor),
        ])
    }

    required init?(coder: NSCoder) {
        fatalError("init(coder:) has not been implemented")
    }

    func makeButton(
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

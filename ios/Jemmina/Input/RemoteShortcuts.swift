import Foundation

/// The desktop on the other end, which decides the keys of the shortcut keyboard.
enum RemoteSystem: CaseIterable {
    case omarchy
    case mac
    case windows
    case linux
}

extension RemoteSession {
    /// RDP learns that the remote runs Linux while connecting, so this can change until `.connected`.
    var remoteSystem: RemoteSystem {
        switch kind {
        case .omarchy: return .omarchy
        case .mac: return .mac
        case .windows: return remoteRunsLinux ? .linux : .windows
        }
    }
}

struct RemoteShortcut: Equatable {
    enum Action: Equatable {
        /// `key` is nil when the modifier alone is the shortcut (Start menu).
        case chord(modifiers: [UInt32], key: UInt32?)
        case ctrlAltDel
    }

    /// Read by VoiceOver; the button shows only the image.
    let title: String
    let systemImage: String
    let action: Action

    private init(_ title: String, _ systemImage: String, _ action: Action) {
        self.title = title
        self.systemImage = systemImage
        self.action = action
    }

    private init(_ title: String, _ systemImage: String, _ modifiers: [UInt32], _ key: UInt32?) {
        self.init(title, systemImage, .chord(modifiers: modifiers, key: key))
    }

    /// `trailing` sits apart from the others because a mistaken tap on it is costly.
    static func shortcuts(for system: RemoteSystem) -> (main: [RemoteShortcut], trailing: RemoteShortcut) {
        let ctrl = KeyMap.evdevLeftCtrl
        let alt = KeyMap.evdevLeftAlt
        let meta = KeyMap.evdevLeftMeta
        let shift = KeyMap.evdevLeftShift
        switch system {
        case .omarchy:
            return ([
                .init("Menu", "square.grid.2x2", [meta], KeyMap.evdevSpace),
                .init("Apps", "square.grid.3x3", [meta, alt], KeyMap.evdevSpace),
                .init("Terminal", "terminal", [meta], KeyMap.evdevEnter),
                .init("Full Screen", "arrow.up.left.and.arrow.down.right", [meta], KeyMap.evdevF),
                .init("Previous Workspace", "chevron.left.2", [meta, shift], KeyMap.evdevTab),
                .init("Next Workspace", "chevron.right.2", [meta], KeyMap.evdevTab),
                .init("Copy", "doc.on.doc", [meta], KeyMap.evdevC),
                .init("Paste", "doc.on.clipboard", [meta], KeyMap.evdevV),
            ], .init("Close Window", "xmark.circle", [meta], KeyMap.evdevW))
        case .mac:
            return ([
                .init("Spotlight", "magnifyingglass", [meta], KeyMap.evdevSpace),
                .init("Switch App", "arrow.left.arrow.right", [meta], KeyMap.evdevTab),
                .init("Mission Control", "rectangle.3.group", [ctrl], KeyMap.evdevUp),
                .init("Copy", "doc.on.doc", [meta], KeyMap.evdevC),
                .init("Paste", "doc.on.clipboard", [meta], KeyMap.evdevV),
                .init("Undo", "arrow.uturn.backward", [meta], KeyMap.evdevZ),
            ], .init("Close Window", "xmark.circle", [meta], KeyMap.evdevW))
        case .windows:
            return ([
                .init("Start", "square.grid.2x2", [meta], nil),
                .init("Switch Window", "arrow.left.arrow.right", [alt], KeyMap.evdevTab),
                .init("Task View", "rectangle.3.group", [meta], KeyMap.evdevTab),
                .init("Show Desktop", "desktopcomputer", [meta], KeyMap.evdevD),
                .init("File Explorer", "folder", [meta], KeyMap.evdevE),
                .init("Copy", "doc.on.doc", [ctrl], KeyMap.evdevC),
                .init("Paste", "doc.on.clipboard", [ctrl], KeyMap.evdevV),
                .init("Undo", "arrow.uturn.backward", [ctrl], KeyMap.evdevZ),
            ], .init("Ctrl+Alt+Del", "lock", .ctrlAltDel))
        case .linux:
            return ([
                .init("Overview", "square.grid.2x2", [meta], nil),
                .init("Switch Window", "arrow.left.arrow.right", [alt], KeyMap.evdevTab),
                .init("Terminal", "terminal", [ctrl, alt], KeyMap.evdevT),
                .init("Copy", "doc.on.doc", [ctrl], KeyMap.evdevC),
                .init("Paste", "doc.on.clipboard", [ctrl], KeyMap.evdevV),
                .init("Undo", "arrow.uturn.backward", [ctrl], KeyMap.evdevZ),
            ], .init("Close Window", "xmark.circle", [alt], KeyMap.evdevF4))
        }
    }
}

struct KeyTransition: Equatable {
    let evdev: UInt32
    let down: Bool
    let shifted: Bool

    /// Presses `modifiers`, taps `key`, then releases the modifiers in reverse order.
    /// Modifiers in `held` are already down remotely and stay down.
    static func chord(modifiers: [UInt32], key: UInt32?, held: Set<UInt32>) -> [KeyTransition] {
        var held = held
        if held.contains(KeyMap.evdevRightShift) {
            held.insert(KeyMap.evdevLeftShift)
        }
        let shifted = held.contains(KeyMap.evdevLeftShift) || modifiers.contains(KeyMap.evdevLeftShift)
        var pressed: [UInt32] = []
        for mod in modifiers where !held.contains(mod) && !pressed.contains(mod) {
            pressed.append(mod)
        }
        var result = pressed.map { KeyTransition(evdev: $0, down: true, shifted: false) }
        if let key {
            result.append(KeyTransition(evdev: key, down: true, shifted: shifted))
            result.append(KeyTransition(evdev: key, down: false, shifted: shifted))
        }
        result += pressed.reversed().map { KeyTransition(evdev: $0, down: false, shifted: false) }
        return result
    }
}

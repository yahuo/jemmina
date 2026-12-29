import Foundation

enum StickyModifier: CaseIterable, Hashable {
    case ctrl
    case alt
    case superKey
    case shift

    var evdevKeycode: UInt32 {
        switch self {
        case .ctrl: return KeyMap.evdevLeftCtrl
        case .alt: return KeyMap.evdevLeftAlt
        case .superKey: return KeyMap.evdevLeftMeta
        case .shift: return KeyMap.evdevLeftShift
        }
    }

    var shortLabel: String {
        switch self {
        case .ctrl: return "Ctrl"
        case .alt: return "Alt"
        case .superKey: return "Cmd"
        case .shift: return "Shift"
        }
    }
}

enum StickyState: Equatable {
    case off
    case oneShot
    case locked
}

/// Pure state machine for mobile sticky modifiers:
/// - Single tap -> `oneShot` (does NOT press remotely until the next key is sent,
///   so tapping Cmd/Super alone never triggers desktop launchers).
/// - Tap while `oneShot` -> `locked` (immediately sends modifier down remotely).
/// - Tap while `locked` -> `off` (sends modifier up remotely).
struct StickyModifierStateMachine: Equatable {
    private(set) var states: [StickyModifier: StickyState] = Dictionary(
        uniqueKeysWithValues: StickyModifier.allCases.map { ($0, .off) }
    )

    func state(of mod: StickyModifier) -> StickyState {
        states[mod] ?? .off
    }

    var hasActiveShift: Bool {
        state(of: .shift) != .off
    }

    func isLocked(evdev: UInt32) -> Bool {
        for mod in StickyModifier.allCases where mod.evdevKeycode == evdev {
            return states[mod] == .locked
        }
        return false
    }

    struct TapEffect: Equatable {
        let newState: StickyState
        /// Remote key transitions to emit immediately upon tapping the modifier button.
        let remoteTransitions: [(evdev: UInt32, down: Bool)]

        static func == (lhs: TapEffect, rhs: TapEffect) -> Bool {
            lhs.newState == rhs.newState
                && lhs.remoteTransitions.count == rhs.remoteTransitions.count
                && zip(lhs.remoteTransitions, rhs.remoteTransitions).allSatisfy {
                    $0.evdev == $1.evdev && $0.down == $1.down
                }
        }
    }

    mutating func tap(_ mod: StickyModifier) -> TapEffect {
        switch state(of: mod) {
        case .off:
            states[mod] = .oneShot
            return TapEffect(newState: .oneShot, remoteTransitions: [])
        case .oneShot:
            states[mod] = .locked
            return TapEffect(newState: .locked, remoteTransitions: [(mod.evdevKeycode, true)])
        case .locked:
            states[mod] = .off
            return TapEffect(newState: .off, remoteTransitions: [(mod.evdevKeycode, false)])
        }
    }

    /// Consumes all `oneShot` modifiers for wrapping a key stroke. Returns their
    /// evdev keycodes in deterministic order so the caller presses them before
    /// the key and releases them after the key.
    mutating func consumeOneShots() -> [UInt32] {
        var consumed: [UInt32] = []
        for mod in StickyModifier.allCases {
            if states[mod] == .oneShot {
                states[mod] = .off
                consumed.append(mod.evdevKeycode)
            }
        }
        return consumed
    }

    /// Releases all locked modifiers and clears one-shots (called on background / focus loss / disconnect).
    mutating func resetAll() -> [UInt32] {
        var toRelease: [UInt32] = []
        for mod in StickyModifier.allCases {
            if states[mod] == .locked {
                toRelease.append(mod.evdevKeycode)
            }
            states[mod] = .off
        }
        return toRelease
    }
}

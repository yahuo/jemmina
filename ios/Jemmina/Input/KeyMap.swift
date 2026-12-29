import UIKit

/// Single source of truth for keyboard mapping:
/// - `UIKeyboardHIDUsage` -> Linux evdev keycode (used directly by gliff)
/// - Linux evdev keycode -> macOS virtual keycode (ported from remmina-plugin-applehp/src/keymap.c)
/// - Linux evdev keycode -> X11 keysym (passed alongside Mac keycode to AppleHP)
/// - US ASCII scalar -> (evdev keycode, shift) for the iOS software keyboard
enum KeyMap {
    // MARK: - Linux evdev constants

    static let evdevEsc: UInt32 = 1
    static let evdev1: UInt32 = 2
    static let evdev2: UInt32 = 3
    static let evdev3: UInt32 = 4
    static let evdev4: UInt32 = 5
    static let evdev5: UInt32 = 6
    static let evdev6: UInt32 = 7
    static let evdev7: UInt32 = 8
    static let evdev8: UInt32 = 9
    static let evdev9: UInt32 = 10
    static let evdev0: UInt32 = 11
    static let evdevMinus: UInt32 = 12
    static let evdevEqual: UInt32 = 13
    static let evdevBackspace: UInt32 = 14
    static let evdevTab: UInt32 = 15
    static let evdevQ: UInt32 = 16
    static let evdevW: UInt32 = 17
    static let evdevE: UInt32 = 18
    static let evdevR: UInt32 = 19
    static let evdevT: UInt32 = 20
    static let evdevY: UInt32 = 21
    static let evdevU: UInt32 = 22
    static let evdevI: UInt32 = 23
    static let evdevO: UInt32 = 24
    static let evdevP: UInt32 = 25
    static let evdevLeftBrace: UInt32 = 26
    static let evdevRightBrace: UInt32 = 27
    static let evdevEnter: UInt32 = 28
    static let evdevLeftCtrl: UInt32 = 29
    static let evdevA: UInt32 = 30
    static let evdevS: UInt32 = 31
    static let evdevD: UInt32 = 32
    static let evdevF: UInt32 = 33
    static let evdevG: UInt32 = 34
    static let evdevH: UInt32 = 35
    static let evdevJ: UInt32 = 36
    static let evdevK: UInt32 = 37
    static let evdevL: UInt32 = 38
    static let evdevSemicolon: UInt32 = 39
    static let evdevApostrophe: UInt32 = 40
    static let evdevGrave: UInt32 = 41
    static let evdevLeftShift: UInt32 = 42
    static let evdevBackslash: UInt32 = 43
    static let evdevZ: UInt32 = 44
    static let evdevX: UInt32 = 45
    static let evdevC: UInt32 = 46
    static let evdevV: UInt32 = 47
    static let evdevB: UInt32 = 48
    static let evdevN: UInt32 = 49
    static let evdevM: UInt32 = 50
    static let evdevComma: UInt32 = 51
    static let evdevDot: UInt32 = 52
    static let evdevSlash: UInt32 = 53
    static let evdevRightShift: UInt32 = 54
    static let evdevKPAsterisk: UInt32 = 55
    static let evdevLeftAlt: UInt32 = 56
    static let evdevSpace: UInt32 = 57
    static let evdevCapsLock: UInt32 = 58
    static let evdevF1: UInt32 = 59
    static let evdevF2: UInt32 = 60
    static let evdevF3: UInt32 = 61
    static let evdevF4: UInt32 = 62
    static let evdevF5: UInt32 = 63
    static let evdevF6: UInt32 = 64
    static let evdevF7: UInt32 = 65
    static let evdevF8: UInt32 = 66
    static let evdevF9: UInt32 = 67
    static let evdevF10: UInt32 = 68
    static let evdevNumLock: UInt32 = 69
    static let evdevKP7: UInt32 = 71
    static let evdevKP8: UInt32 = 72
    static let evdevKP9: UInt32 = 73
    static let evdevKPMinus: UInt32 = 74
    static let evdevKP4: UInt32 = 75
    static let evdevKP5: UInt32 = 76
    static let evdevKP6: UInt32 = 77
    static let evdevKPPlus: UInt32 = 78
    static let evdevKP1: UInt32 = 79
    static let evdevKP2: UInt32 = 80
    static let evdevKP3: UInt32 = 81
    static let evdevKP0: UInt32 = 82
    static let evdevKPDot: UInt32 = 83
    static let evdev102nd: UInt32 = 86
    static let evdevF11: UInt32 = 87
    static let evdevF12: UInt32 = 88
    static let evdevKPEnter: UInt32 = 96
    static let evdevRightCtrl: UInt32 = 97
    static let evdevKPSlash: UInt32 = 98
    static let evdevRightAlt: UInt32 = 100
    static let evdevHome: UInt32 = 102
    static let evdevUp: UInt32 = 103
    static let evdevPageUp: UInt32 = 104
    static let evdevLeft: UInt32 = 105
    static let evdevRight: UInt32 = 106
    static let evdevEnd: UInt32 = 107
    static let evdevDown: UInt32 = 108
    static let evdevPageDown: UInt32 = 109
    static let evdevDelete: UInt32 = 111
    static let evdevKPEqual: UInt32 = 117
    static let evdevLeftMeta: UInt32 = 125
    static let evdevRightMeta: UInt32 = 126

    // MARK: - UIKeyboardHIDUsage -> Linux evdev

    static func hidUsageToEvdev(_ usage: UIKeyboardHIDUsage) -> UInt32? {
        switch usage {
        case .keyboardA: return evdevA
        case .keyboardB: return evdevB
        case .keyboardC: return evdevC
        case .keyboardD: return evdevD
        case .keyboardE: return evdevE
        case .keyboardF: return evdevF
        case .keyboardG: return evdevG
        case .keyboardH: return evdevH
        case .keyboardI: return evdevI
        case .keyboardJ: return evdevJ
        case .keyboardK: return evdevK
        case .keyboardL: return evdevL
        case .keyboardM: return evdevM
        case .keyboardN: return evdevN
        case .keyboardO: return evdevO
        case .keyboardP: return evdevP
        case .keyboardQ: return evdevQ
        case .keyboardR: return evdevR
        case .keyboardS: return evdevS
        case .keyboardT: return evdevT
        case .keyboardU: return evdevU
        case .keyboardV: return evdevV
        case .keyboardW: return evdevW
        case .keyboardX: return evdevX
        case .keyboardY: return evdevY
        case .keyboardZ: return evdevZ

        case .keyboard1: return evdev1
        case .keyboard2: return evdev2
        case .keyboard3: return evdev3
        case .keyboard4: return evdev4
        case .keyboard5: return evdev5
        case .keyboard6: return evdev6
        case .keyboard7: return evdev7
        case .keyboard8: return evdev8
        case .keyboard9: return evdev9
        case .keyboard0: return evdev0

        case .keyboardReturnOrEnter: return evdevEnter
        case .keyboardEscape: return evdevEsc
        case .keyboardDeleteOrBackspace: return evdevBackspace
        case .keyboardTab: return evdevTab
        case .keyboardSpacebar: return evdevSpace
        case .keyboardHyphen: return evdevMinus
        case .keyboardEqualSign: return evdevEqual
        case .keyboardOpenBracket: return evdevLeftBrace
        case .keyboardCloseBracket: return evdevRightBrace
        case .keyboardBackslash: return evdevBackslash
        case .keyboardSemicolon: return evdevSemicolon
        case .keyboardQuote: return evdevApostrophe
        case .keyboardGraveAccentAndTilde: return evdevGrave
        case .keyboardComma: return evdevComma
        case .keyboardPeriod: return evdevDot
        case .keyboardSlash: return evdevSlash
        case .keyboardNonUSBackslash: return evdev102nd
        case .keyboardCapsLock: return evdevCapsLock

        case .keyboardF1: return evdevF1
        case .keyboardF2: return evdevF2
        case .keyboardF3: return evdevF3
        case .keyboardF4: return evdevF4
        case .keyboardF5: return evdevF5
        case .keyboardF6: return evdevF6
        case .keyboardF7: return evdevF7
        case .keyboardF8: return evdevF8
        case .keyboardF9: return evdevF9
        case .keyboardF10: return evdevF10
        case .keyboardF11: return evdevF11
        case .keyboardF12: return evdevF12

        case .keyboardHome: return evdevHome
        case .keyboardPageUp: return evdevPageUp
        case .keyboardDeleteForward: return evdevDelete
        case .keyboardEnd: return evdevEnd
        case .keyboardPageDown: return evdevPageDown
        case .keyboardRightArrow: return evdevRight
        case .keyboardLeftArrow: return evdevLeft
        case .keyboardDownArrow: return evdevDown
        case .keyboardUpArrow: return evdevUp

        case .keypadNumLock: return evdevNumLock
        case .keypadSlash: return evdevKPSlash
        case .keypadAsterisk: return evdevKPAsterisk
        case .keypadHyphen: return evdevKPMinus
        case .keypadPlus: return evdevKPPlus
        case .keypadEnter: return evdevKPEnter
        case .keypad1: return evdevKP1
        case .keypad2: return evdevKP2
        case .keypad3: return evdevKP3
        case .keypad4: return evdevKP4
        case .keypad5: return evdevKP5
        case .keypad6: return evdevKP6
        case .keypad7: return evdevKP7
        case .keypad8: return evdevKP8
        case .keypad9: return evdevKP9
        case .keypad0: return evdevKP0
        case .keypadPeriod: return evdevKPDot
        case .keypadEqualSign: return evdevKPEqual

        case .keyboardLeftControl: return evdevLeftCtrl
        case .keyboardLeftShift: return evdevLeftShift
        case .keyboardLeftAlt: return evdevLeftAlt
        case .keyboardLeftGUI: return evdevLeftMeta
        case .keyboardRightControl: return evdevRightCtrl
        case .keyboardRightShift: return evdevRightShift
        case .keyboardRightAlt: return evdevRightAlt
        case .keyboardRightGUI: return evdevRightMeta

        default: return nil
        }
    }

    // MARK: - Linux evdev -> macOS virtual keycode (from remmina-plugin-applehp/src/keymap.c)

    static func evdevToMacKeycode(_ evdev: UInt32) -> Int32? {
        switch evdev {
        case evdevA: return 0x00
        case evdevS: return 0x01
        case evdevD: return 0x02
        case evdevF: return 0x03
        case evdevH: return 0x04
        case evdevG: return 0x05
        case evdevZ: return 0x06
        case evdevX: return 0x07
        case evdevC: return 0x08
        case evdevV: return 0x09
        case evdev102nd: return 0x0A
        case evdevB: return 0x0B
        case evdevQ: return 0x0C
        case evdevW: return 0x0D
        case evdevE: return 0x0E
        case evdevR: return 0x0F
        case evdevY: return 0x10
        case evdevT: return 0x11
        case evdev1: return 0x12
        case evdev2: return 0x13
        case evdev3: return 0x14
        case evdev4: return 0x15
        case evdev6: return 0x16
        case evdev5: return 0x17
        case evdevEqual: return 0x18
        case evdev9: return 0x19
        case evdev7: return 0x1A
        case evdevMinus: return 0x1B
        case evdev8: return 0x1C
        case evdev0: return 0x1D
        case evdevRightBrace: return 0x1E
        case evdevO: return 0x1F
        case evdevU: return 0x20
        case evdevLeftBrace: return 0x21
        case evdevI: return 0x22
        case evdevP: return 0x23
        case evdevEnter: return 0x24
        case evdevL: return 0x25
        case evdevJ: return 0x26
        case evdevApostrophe: return 0x27
        case evdevK: return 0x28
        case evdevSemicolon: return 0x29
        case evdevBackslash: return 0x2A
        case evdevComma: return 0x2B
        case evdevSlash: return 0x2C
        case evdevN: return 0x2D
        case evdevM: return 0x2E
        case evdevDot: return 0x2F
        case evdevTab: return 0x30
        case evdevSpace: return 0x31
        case evdevGrave: return 0x32
        case evdevBackspace: return 0x33
        case evdevEsc: return 0x35

        case evdevRightMeta: return 0x36
        case evdevLeftMeta: return 0x37
        case evdevLeftShift: return 0x38
        case evdevCapsLock: return 0x39
        case evdevLeftAlt: return 0x3A
        case evdevLeftCtrl: return 0x3B
        case evdevRightShift: return 0x3C
        case evdevRightAlt: return 0x3D
        case evdevRightCtrl: return 0x3E

        case evdevKPDot: return 0x41
        case evdevKPAsterisk: return 0x43
        case evdevKPPlus: return 0x45
        case evdevNumLock: return 0x47
        case evdevKPSlash: return 0x4B
        case evdevKPEnter: return 0x4C
        case evdevKPMinus: return 0x4E
        case evdevKPEqual: return 0x51
        case evdevKP0: return 0x52
        case evdevKP1: return 0x53
        case evdevKP2: return 0x54
        case evdevKP3: return 0x55
        case evdevKP4: return 0x56
        case evdevKP5: return 0x57
        case evdevKP6: return 0x58
        case evdevKP7: return 0x59
        case evdevKP8: return 0x5B
        case evdevKP9: return 0x5C

        case evdevF5: return 0x60
        case evdevF6: return 0x61
        case evdevF7: return 0x62
        case evdevF3: return 0x63
        case evdevF8: return 0x64
        case evdevF9: return 0x65
        case evdevF11: return 0x67
        case evdevF10: return 0x6D
        case evdevF12: return 0x6F

        case evdevHome: return 0x73
        case evdevPageUp: return 0x74
        case evdevDelete: return 0x75
        case evdevF4: return 0x76
        case evdevEnd: return 0x77
        case evdevF2: return 0x78
        case evdevPageDown: return 0x79
        case evdevF1: return 0x7A
        case evdevLeft: return 0x7B
        case evdevRight: return 0x7C
        case evdevDown: return 0x7D
        case evdevUp: return 0x7E

        default: return nil
        }
    }

    // MARK: - Linux evdev -> X11 keysym (for AppleHP)

    static func evdevToX11Keysym(_ evdev: UInt32, shifted: Bool = false) -> Int32 {
        switch evdev {
        case evdevBackspace: return 0xff08
        case evdevTab: return 0xff09
        case evdevEnter: return 0xff0d
        case evdevEsc: return 0xff1b
        case evdevDelete: return 0xffff
        case evdevHome: return 0xff50
        case evdevLeft: return 0xff51
        case evdevUp: return 0xff52
        case evdevRight: return 0xff53
        case evdevDown: return 0xff54
        case evdevPageUp: return 0xff55
        case evdevPageDown: return 0xff56
        case evdevEnd: return 0xff57
        case evdevF1: return 0xffbe
        case evdevF2: return 0xffbf
        case evdevF3: return 0xffc0
        case evdevF4: return 0xffc1
        case evdevF5: return 0xffc2
        case evdevF6: return 0xffc3
        case evdevF7: return 0xffc4
        case evdevF8: return 0xffc5
        case evdevF9: return 0xffc6
        case evdevF10: return 0xffc7
        case evdevF11: return 0xffc8
        case evdevF12: return 0xffc9
        case evdevLeftShift: return 0xffe1
        case evdevRightShift: return 0xffe2
        case evdevLeftCtrl: return 0xffe3
        case evdevRightCtrl: return 0xffe4
        case evdevCapsLock: return 0xffe5
        case evdevLeftAlt: return 0xffe9
        case evdevRightAlt: return 0xffea
        case evdevLeftMeta: return 0xffeb
        case evdevRightMeta: return 0xffec
        case evdevSpace: return 0x0020
        case evdevKPEnter: return 0xff8d
        default:
            if let pair = evdevUSASCII[evdev] {
                return Int32((shifted ? pair.shifted : pair.normal).value)
            }
            return 0
        }
    }

    // MARK: - Linux evdev -> RDP scancode (0x100 bit marks extended keys)

    static func evdevToRdpScancode(_ evdev: UInt32) -> UInt32 {
        switch evdev {
        case evdevEsc...evdevKPDot:
            // Evdev 1..83 match IBM Enhanced AT Set 1 scancodes 0x01..0x53.
            return evdev
        case evdev102nd: return 0x56
        case evdevF11: return 0x57
        case evdevF12: return 0x58
        case evdevKPEqual: return 0x59

        // Extended keys (0x100 flag for freerdp_input_send_keyboard_event_ex)
        case evdevKPEnter: return 0x11C
        case evdevRightCtrl: return 0x11D
        case evdevKPSlash: return 0x135
        case evdevRightAlt: return 0x138
        case evdevHome: return 0x147
        case evdevUp: return 0x148
        case evdevPageUp: return 0x149
        case evdevLeft: return 0x14B
        case evdevRight: return 0x14D
        case evdevEnd: return 0x14F
        case evdevDown: return 0x150
        case evdevPageDown: return 0x151
        case evdevDelete: return 0x153
        case evdevLeftMeta: return 0x15B
        case evdevRightMeta: return 0x15C
        default: return 0
        }
    }

    // MARK: - US ASCII -> (evdev, needsShift)

    struct KeyStroke: Equatable {
        let evdev: UInt32
        let shift: Bool
    }

    private static let evdevUSASCII: [UInt32: (normal: UnicodeScalar, shifted: UnicodeScalar)] = [
        evdevA: ("a", "A"), evdevB: ("b", "B"), evdevC: ("c", "C"), evdevD: ("d", "D"),
        evdevE: ("e", "E"), evdevF: ("f", "F"), evdevG: ("g", "G"), evdevH: ("h", "H"),
        evdevI: ("i", "I"), evdevJ: ("j", "J"), evdevK: ("k", "K"), evdevL: ("l", "L"),
        evdevM: ("m", "M"), evdevN: ("n", "N"), evdevO: ("o", "O"), evdevP: ("p", "P"),
        evdevQ: ("q", "Q"), evdevR: ("r", "R"), evdevS: ("s", "S"), evdevT: ("t", "T"),
        evdevU: ("u", "U"), evdevV: ("v", "V"), evdevW: ("w", "W"), evdevX: ("x", "X"),
        evdevY: ("y", "Y"), evdevZ: ("z", "Z"),
        evdev1: ("1", "!"), evdev2: ("2", "@"), evdev3: ("3", "#"), evdev4: ("4", "$"),
        evdev5: ("5", "%"), evdev6: ("6", "^"), evdev7: ("7", "&"), evdev8: ("8", "*"),
        evdev9: ("9", "("), evdev0: ("0", ")"),
        evdevMinus: ("-", "_"), evdevEqual: ("=", "+"),
        evdevLeftBrace: ("[", "{"), evdevRightBrace: ("]", "}"),
        evdevBackslash: ("\\", "|"), evdevSemicolon: (";", ":"),
        evdevApostrophe: ("'", "\""), evdevGrave: ("`", "~"),
        evdevComma: (",", "<"), evdevDot: (".", ">"), evdevSlash: ("/", "?"),
    ]

    private static let asciiToStrokeTable: [UnicodeScalar: KeyStroke] = {
        var table: [UnicodeScalar: KeyStroke] = [
            " ": KeyStroke(evdev: evdevSpace, shift: false),
            "\n": KeyStroke(evdev: evdevEnter, shift: false),
            "\r": KeyStroke(evdev: evdevEnter, shift: false),
            "\t": KeyStroke(evdev: evdevTab, shift: false),
        ]
        for (evdev, pair) in evdevUSASCII {
            table[pair.normal] = KeyStroke(evdev: evdev, shift: false)
            table[pair.shifted] = KeyStroke(evdev: evdev, shift: true)
        }
        return table
    }()

    /// Maps an ASCII character to its US keyboard evdev stroke, or returns nil for non-ASCII.
    static func asciiToUSKeyStroke(_ scalar: UnicodeScalar) -> KeyStroke? {
        asciiToStrokeTable[scalar]
    }
}

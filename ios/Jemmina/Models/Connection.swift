import Foundation

enum RdpDisplayScale: Int, Codable, CaseIterable, Identifiable, Hashable {
    case auto = 0
    case p100 = 100
    case p125 = 125
    case p150 = 150
    case p175 = 175
    case p200 = 200

    var id: Int { rawValue }

    var displayName: String {
        switch self {
        case .auto: return "Auto"
        default: return "\(rawValue)%"
        }
    }

    var scaleFactor: CGFloat? {
        self == .auto ? nil : CGFloat(rawValue) / 100.0
    }
}

enum ConnectionKind: String, Codable, CaseIterable, Identifiable {
    case mac
    case windows
    case omarchy

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .mac: return "Mac"
        case .windows: return "RDP"
        case .omarchy: return "Omarchy"
        }
    }

    var defaultPort: Int {
        switch self {
        case .mac: return 5900
        case .windows: return 3389
        case .omarchy: return 22
        }
    }
}

struct SavedCredential: Identifiable, Codable, Equatable, Hashable {
    var id: UUID = UUID()
    var name: String
    var username: String
    /// OpenSSH public key line when the private key was generated in-app.
    var sshPublicKey: String?
    /// Copy-on-write Keychain slot revision so username and secret updates flip atomically.
    var secretRevision: UUID?

    var title: String {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? username : trimmed
    }
}

struct Connection: Identifiable, Codable, Equatable, Hashable {
    var id: UUID = UUID()
    var name: String
    var kind: ConnectionKind
    var host: String
    var port: Int
    var username: String
    /// Optional reference to a reusable SavedCredential in ConnectionStore.credentials.
    var credentialID: UUID?
    /// Optional Windows/RDP domain (if omitted, `DOMAIN\user` in `username` is also supported).
    var domain: String?
    /// Optional Windows/RDP display scale percent (nil or 0 = Auto; otherwise 100/125/150/175/200).
    var rdpScalePercent: Int?
    /// Whether the RDP server last reached named a Unix as its system; picks the machine's icon.
    var runsLinux: Bool?
    /// Only used by Omarchy (gliff); empty means remote default `"gliff-server"`.
    var serverBin: String = ""
    /// Legacy fallback flag preserved for decoding older saved connections.
    var useDefaultSSHKey: Bool = false
    /// Pinned SSH host key (Omarchy) or TLS certificate (Windows RDP) fingerprint.
    var trustedHostKeyFingerprint: String?
    var trustedHostKeyType: String?
    /// Copy-on-write Keychain slot revision so host and credential updates flip atomically.
    var credentialRevision: UUID?
    var lastConnectedAt: Date?

    var title: String {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? host : trimmed
    }

    static let validPortRange = 1...65535

    /// Parses an optional port string. Empty/whitespace represents the protocol default (`0`).
    /// Returns `nil` when non-empty input is not an integer in `1...65535`.
    static func parsePortInput(_ text: String) -> Int? {
        let trimmed = text.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return 0 }
        guard let value = Int(trimmed), validPortRange.contains(value) else {
            return nil
        }
        return value
    }

    var effectivePort: Int {
        Self.validPortRange.contains(port) ? port : kind.defaultPort
    }

    var rdpDisplayScale: RdpDisplayScale {
        RdpDisplayScale(rawValue: rdpScalePercent ?? 0) ?? .auto
    }

    var subtitle: String {
        let userPrefix = username.isEmpty ? "" : "\(username)@"
        let portSuffix = effectivePort == kind.defaultPort ? "" : ":\(effectivePort)"
        return "\(userPrefix)\(host)\(portSuffix)"
    }
}

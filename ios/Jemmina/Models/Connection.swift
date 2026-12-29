import Foundation

enum ConnectionKind: String, Codable, CaseIterable, Identifiable {
    case mac
    case omarchy

    var id: String { rawValue }

    var displayName: String {
        switch self {
        case .mac: return "Mac"
        case .omarchy: return "Omarchy"
        }
    }

    var defaultPort: Int {
        switch self {
        case .mac: return 5900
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
    /// Only used by Omarchy (gliff); empty means remote default `"gliff-server"`.
    var serverBin: String = ""
    /// Legacy fallback flag preserved for decoding older saved connections.
    var useDefaultSSHKey: Bool = false
    /// Pinned SSH server host key fingerprint ("SHA256:...") for Omarchy connections.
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

    var subtitle: String {
        let userPrefix = username.isEmpty ? "" : "\(username)@"
        let portSuffix = effectivePort == kind.defaultPort ? "" : ":\(effectivePort)"
        return "\(userPrefix)\(host)\(portSuffix)"
    }
}

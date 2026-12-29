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

struct Connection: Identifiable, Codable, Equatable, Hashable {
    var id: UUID = UUID()
    var name: String
    var kind: ConnectionKind
    var host: String
    var port: Int
    var username: String
    /// Only used by Omarchy (gliff); empty means remote default `"gliff-server"`.
    var serverBin: String = ""
    /// If true, Omarchy uses the app-wide generated Ed25519 SSH key when no per-connection key is set.
    var useDefaultSSHKey: Bool = true
    /// Pinned SSH server host key fingerprint ("SHA256:...") for Omarchy connections.
    var trustedHostKeyFingerprint: String?
    var trustedHostKeyType: String?
    var lastConnectedAt: Date?

    var title: String {
        let trimmed = name.trimmingCharacters(in: .whitespacesAndNewlines)
        return trimmed.isEmpty ? host : trimmed
    }

    var effectivePort: Int {
        port > 0 ? port : kind.defaultPort
    }

    var subtitle: String {
        let userPrefix = username.isEmpty ? "" : "\(username)@"
        let portSuffix = effectivePort == kind.defaultPort ? "" : ":\(effectivePort)"
        return "\(userPrefix)\(host)\(portSuffix)"
    }
}

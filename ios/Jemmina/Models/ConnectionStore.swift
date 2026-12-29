import Foundation
import GliffBridge

struct StoredConnectionCredentials {
    var password: String
    var privateKeyPEM: String
    var passphrase: String
}

private struct ConnectionCredentials: Codable {
    var password: String = ""
    var privateKeyPEM: String = ""
    var passphrase: String = ""

    var isEmpty: Bool {
        password.isEmpty && privateKeyPEM.isEmpty && passphrase.isEmpty
    }
}

private struct SSHKeyBundle: Codable {
    var privateKeyPEM: String
    var publicKeyLine: String?
    var passphrase: String
}

final class ConnectionStore: ObservableObject {
    @Published private(set) var connections: [Connection] = []
    @Published private(set) var defaultSSHPublicKey: String?

    private let fileURL: URL

    init(directory: URL? = nil) {
        let baseDir: URL
        if let directory {
            baseDir = directory
        } else {
            let appSupport = FileManager.default.urls(for: .applicationSupportDirectory, in: .userDomainMask).first!
            baseDir = appSupport.appendingPathComponent("Jemmina", isDirectory: true)
        }
        try? FileManager.default.createDirectory(at: baseDir, withIntermediateDirectories: true)
        self.fileURL = baseDir.appendingPathComponent("connections.json")
        self.defaultSSHPublicKey = Self.loadDefaultSSHKeyBundle()?.publicKeyLine
        load()
    }

    func load() {
        guard let data = try? Data(contentsOf: fileURL) else {
            connections = []
            return
        }
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601
        if let decoded = try? decoder.decode([Connection].self, from: data) {
            connections = decoded
        }
    }

    private func persist(_ list: [Connection]) throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let data = try encoder.encode(list)
        try data.write(to: fileURL, options: .atomic)
    }

    private func persistBestEffort() {
        try? persist(connections)
    }

    func save(
        _ connection: Connection,
        password: String?,
        privateKeyPEM: String?,
        passphrase: String?
    ) throws {
        let validatedPrivateKeyPEM: String?
        if let privateKeyPEM {
            let trimmed = privateKeyPEM.trimmingCharacters(in: .whitespacesAndNewlines)
            validatedPrivateKeyPEM = trimmed.isEmpty ? "" : try Self.validatePrivateKeyPEM(trimmed)
        } else {
            validatedPrivateKeyPEM = nil
        }

        let account = KeychainStore.credentialsAccount(for: connection.id)
        let shouldUpdateCredentials = password != nil || validatedPrivateKeyPEM != nil || passphrase != nil
        var updatedCreds: ConnectionCredentials?
        if shouldUpdateCredentials {
            var creds: ConnectionCredentials
            if password != nil && validatedPrivateKeyPEM != nil && passphrase != nil {
                creds = ConnectionCredentials()
            } else {
                creds = try KeychainStore.loadCodable(ConnectionCredentials.self, account: account) ?? ConnectionCredentials()
            }
            if let password { creds.password = password }
            if let validatedPrivateKeyPEM { creds.privateKeyPEM = validatedPrivateKeyPEM }
            if let passphrase { creds.passphrase = passphrase }
            updatedCreds = creds
        }

        let previousConnections = connections
        var nextConnections = connections
        if let idx = nextConnections.firstIndex(where: { $0.id == connection.id }) {
            nextConnections[idx] = connection
        } else {
            nextConnections.append(connection)
        }

        // Persist connection metadata first so disk write failures never leave
        // newly saved credentials paired with an older host in connections.json.
        try persist(nextConnections)

        if let creds = updatedCreds {
            do {
                if creds.isEmpty {
                    try KeychainStore.delete(account: account)
                } else {
                    try KeychainStore.saveCodable(creds, account: account)
                }
            } catch {
                try? persist(previousConnections)
                throw error
            }
        }

        connections = nextConnections
    }

    func delete(_ connection: Connection) {
        connections.removeAll { $0.id == connection.id }
        try? KeychainStore.delete(account: KeychainStore.credentialsAccount(for: connection.id))
        persistBestEffort()
    }

    func markConnected(_ connectionID: UUID) {
        guard let idx = connections.firstIndex(where: { $0.id == connectionID }) else { return }
        connections[idx].lastConnectedAt = Date()
        persistBestEffort()
    }

    func trustHostKey(for connectionID: UUID, keyType: String, fingerprint: String) {
        guard let idx = connections.firstIndex(where: { $0.id == connectionID }) else { return }
        connections[idx].trustedHostKeyType = keyType
        connections[idx].trustedHostKeyFingerprint = fingerprint
        persistBestEffort()
    }

    func clearTrustedHostKey(for connectionID: UUID) {
        guard let idx = connections.firstIndex(where: { $0.id == connectionID }) else { return }
        connections[idx].trustedHostKeyType = nil
        connections[idx].trustedHostKeyFingerprint = nil
        persistBestEffort()
    }

    func connection(for id: UUID) -> Connection? {
        connections.first { $0.id == id }
    }

    private static func loadCredentials(for connectionID: UUID) -> ConnectionCredentials? {
        try? KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.credentialsAccount(for: connectionID)
        )
    }

    private static func loadDefaultSSHKeyBundle() -> SSHKeyBundle? {
        try? KeychainStore.loadCodable(
            SSHKeyBundle.self,
            account: KeychainStore.defaultSSHKeyBundleAccount
        )
    }

    func loadStoredCredentials(for connectionID: UUID) throws -> StoredConnectionCredentials {
        guard let creds = try KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.credentialsAccount(for: connectionID)
        ) else {
            return StoredConnectionCredentials(password: "", privateKeyPEM: "", passphrase: "")
        }
        return StoredConnectionCredentials(
            password: creds.password,
            privateKeyPEM: creds.privateKeyPEM,
            passphrase: creds.passphrase
        )
    }

    func password(for connectionID: UUID) -> String {
        Self.loadCredentials(for: connectionID)?.password ?? ""
    }

    func privateKeyPEM(for connection: Connection) -> String {
        if let custom = Self.loadCredentials(for: connection.id)?.privateKeyPEM,
           !custom.isEmpty {
            return custom
        }
        if connection.useDefaultSSHKey {
            return Self.loadDefaultSSHKeyBundle()?.privateKeyPEM ?? ""
        }
        return ""
    }

    func customPrivateKeyPEM(for connectionID: UUID) -> String {
        Self.loadCredentials(for: connectionID)?.privateKeyPEM ?? ""
    }

    func passphrase(for connection: Connection) -> String {
        if let creds = Self.loadCredentials(for: connection.id),
           !creds.privateKeyPEM.isEmpty {
            return creds.passphrase
        }
        if connection.useDefaultSSHKey {
            return Self.loadDefaultSSHKeyBundle()?.passphrase ?? ""
        }
        return ""
    }

    func customPassphrase(for connectionID: UUID) -> String {
        Self.loadCredentials(for: connectionID)?.passphrase ?? ""
    }

    @discardableResult
    func generateDefaultEd25519Key(comment: String = "jemmina-ios") throws -> String {
        var privBuf = [CChar](repeating: 0, count: 4096)
        var pubBuf = [CChar](repeating: 0, count: 1024)
        var errBuf = [CChar](repeating: 0, count: 256)
        let rc: Int32 = comment.withCString { cComment in
            gliff_generate_ed25519_key(
                cComment,
                &privBuf,
                Int32(privBuf.count),
                &pubBuf,
                Int32(pubBuf.count),
                &errBuf,
                Int32(errBuf.count)
            )
        }
        guard rc == 0 else {
            let msg = String(cString: errBuf)
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: Int(rc),
                userInfo: [NSLocalizedDescriptionKey: msg.isEmpty ? "Failed to generate Ed25519 key." : msg]
            )
        }
        let privPEM = String(cString: privBuf)
        let pubLine = String(cString: pubBuf)
        let bundle = SSHKeyBundle(privateKeyPEM: privPEM, publicKeyLine: pubLine, passphrase: "")
        try KeychainStore.saveCodable(bundle, account: KeychainStore.defaultSSHKeyBundleAccount)
        defaultSSHPublicKey = pubLine
        return pubLine
    }

    static func validatePrivateKeyPEM(_ raw: String) throws -> String {
        let normalized = raw
            .replacingOccurrences(of: "\r\n", with: "\n")
            .replacingOccurrences(of: "\r", with: "\n")
            .trimmingCharacters(in: .whitespacesAndNewlines)

        let lines = normalized
            .split(separator: "\n", omittingEmptySubsequences: true)
            .map { $0.trimmingCharacters(in: .whitespaces) }

        func invalid(_ message: String) -> NSError {
            NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: message]
            )
        }

        guard lines.count >= 3,
              let first = lines.first,
              let last = lines.last,
              first.hasPrefix("-----BEGIN "),
              first.hasSuffix("-----")
        else {
            throw invalid("Invalid private key. Paste a complete OpenSSH or PEM private key.")
        }

        let label = String(first.dropFirst("-----BEGIN ".count).dropLast("-----".count))
        let supportedLabels: Set<String> = [
            "OPENSSH PRIVATE KEY",
            "PRIVATE KEY",
            "ENCRYPTED PRIVATE KEY",
            "RSA PRIVATE KEY",
            "EC PRIVATE KEY",
            "DSA PRIVATE KEY",
        ]
        guard supportedLabels.contains(label) else {
            throw invalid("Unsupported key format (\(label)). Paste an OpenSSH or PEM private key, not a public key.")
        }

        let expectedFooter = "-----END \(label)-----"
        guard last == expectedFooter else {
            throw invalid("Incomplete private key: missing \(expectedFooter).")
        }

        var base64Body = ""
        var sawBody = false
        for line in lines.dropFirst().dropLast() {
            if !sawBody && line.contains(":") {
                // Legacy PEM headers such as Proc-Type / DEK-Info.
                continue
            }
            sawBody = true
            base64Body.append(line)
        }

        guard let decoded = Data(base64Encoded: base64Body), decoded.count >= 32 else {
            throw invalid("Private key body is corrupted or truncated.")
        }

        if label == "OPENSSH PRIVATE KEY" {
            let magic = Data("openssh-key-v1\0".utf8)
            guard decoded.starts(with: magic) else {
                throw invalid("Invalid OpenSSH private key payload.")
            }
        } else if label == "PRIVATE KEY" || label == "ENCRYPTED PRIVATE KEY" {
            guard decoded.first == 0x30 else {
                throw invalid("Invalid PKCS#8 private key payload.")
            }
        }

        return normalized + "\n"
    }

    func importDefaultPrivateKey(privatePEM: String, passphrase: String, publicKeyLine: String?) throws {
        let validatedPEM = try Self.validatePrivateKeyPEM(privatePEM)
        let normalizedPub = publicKeyLine.flatMap { $0.isEmpty ? nil : $0 }
        let bundle = SSHKeyBundle(privateKeyPEM: validatedPEM, publicKeyLine: normalizedPub, passphrase: passphrase)
        try KeychainStore.saveCodable(bundle, account: KeychainStore.defaultSSHKeyBundleAccount)
        defaultSSHPublicKey = normalizedPub
    }

    var hasDefaultPrivateKey: Bool {
        !(Self.loadDefaultSSHKeyBundle()?.privateKeyPEM ?? "").isEmpty
    }
}

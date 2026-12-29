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
        let existing = connections.first(where: { $0.id == connection.id })
        let oldRevision = existing?.credentialRevision ?? connection.credentialRevision
        let oldAccount = KeychainStore.credentialsAccount(for: connection.id, revision: oldRevision)

        let shouldUpdateCredentials = password != nil || privateKeyPEM != nil || passphrase != nil
        var updatedCreds: ConnectionCredentials?
        if shouldUpdateCredentials {
            var creds: ConnectionCredentials
            if password != nil && privateKeyPEM != nil && passphrase != nil {
                creds = ConnectionCredentials()
            } else {
                creds = try KeychainStore.loadCodable(ConnectionCredentials.self, account: oldAccount) ?? ConnectionCredentials()
            }
            if let password { creds.password = password }
            if let passphrase { creds.passphrase = passphrase }
            if let privateKeyPEM {
                let trimmed = privateKeyPEM.trimmingCharacters(in: .whitespacesAndNewlines)
                creds.privateKeyPEM = trimmed.isEmpty
                    ? ""
                    : try Self.validatePrivateKeyPEM(trimmed, passphrase: creds.passphrase)
            } else if passphrase != nil, !creds.privateKeyPEM.isEmpty {
                creds.privateKeyPEM = try Self.validatePrivateKeyPEM(creds.privateKeyPEM, passphrase: creds.passphrase)
            }
            updatedCreds = creds
        }

        var nextConnection = connection
        let newRevision: UUID?
        let newAccount: String?
        if let creds = updatedCreds {
            // Copy-on-write Keychain slot: write new credentials under a fresh revision
            // BEFORE atomically replacing connections.json so neither a crash nor a
            // write failure can pair an old credential with a new host (or vice versa).
            let rev = UUID()
            let account = KeychainStore.credentialsAccount(for: connection.id, revision: rev)
            if !creds.isEmpty {
                try KeychainStore.saveCodable(creds, account: account)
            }
            nextConnection.credentialRevision = rev
            newRevision = rev
            newAccount = account
        } else {
            nextConnection.credentialRevision = oldRevision
            newRevision = nil
            newAccount = nil
        }

        var nextConnections = connections
        if let idx = nextConnections.firstIndex(where: { $0.id == nextConnection.id }) {
            nextConnections[idx] = nextConnection
        } else {
            nextConnections.append(nextConnection)
        }

        do {
            try persist(nextConnections)
        } catch {
            if let newAccount {
                try? KeychainStore.delete(account: newAccount)
            }
            throw error
        }

        connections = nextConnections
        if newRevision != nil, oldAccount != newAccount {
            try? KeychainStore.delete(account: oldAccount)
        }
    }

    func delete(_ connection: Connection) {
        connections.removeAll { $0.id == connection.id }
        persistBestEffort()
        try? KeychainStore.delete(
            account: KeychainStore.credentialsAccount(for: connection.id, revision: connection.credentialRevision)
        )
        if connection.credentialRevision != nil {
            try? KeychainStore.delete(account: KeychainStore.credentialsAccount(for: connection.id, revision: nil))
        }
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

    private static func loadCredentials(for connection: Connection) -> ConnectionCredentials? {
        try? KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.credentialsAccount(for: connection.id, revision: connection.credentialRevision)
        )
    }

    private static func loadDefaultSSHKeyBundle() -> SSHKeyBundle? {
        try? KeychainStore.loadCodable(
            SSHKeyBundle.self,
            account: KeychainStore.defaultSSHKeyBundleAccount
        )
    }

    func loadStoredCredentials(for connection: Connection) throws -> StoredConnectionCredentials {
        guard let creds = try KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.credentialsAccount(for: connection.id, revision: connection.credentialRevision)
        ) else {
            return StoredConnectionCredentials(password: "", privateKeyPEM: "", passphrase: "")
        }
        return StoredConnectionCredentials(
            password: creds.password,
            privateKeyPEM: creds.privateKeyPEM,
            passphrase: creds.passphrase
        )
    }

    func password(for connection: Connection) -> String {
        Self.loadCredentials(for: connection)?.password ?? ""
    }

    func privateKeyPEM(for connection: Connection) -> String {
        if let custom = Self.loadCredentials(for: connection)?.privateKeyPEM,
           !custom.isEmpty {
            return custom
        }
        if connection.useDefaultSSHKey {
            return Self.loadDefaultSSHKeyBundle()?.privateKeyPEM ?? ""
        }
        return ""
    }

    func customPrivateKeyPEM(for connection: Connection) -> String {
        Self.loadCredentials(for: connection)?.privateKeyPEM ?? ""
    }

    func passphrase(for connection: Connection) -> String {
        if let creds = Self.loadCredentials(for: connection),
           !creds.privateKeyPEM.isEmpty {
            return creds.passphrase
        }
        if connection.useDefaultSSHKey {
            return Self.loadDefaultSSHKeyBundle()?.passphrase ?? ""
        }
        return ""
    }

    func customPassphrase(for connection: Connection) -> String {
        Self.loadCredentials(for: connection)?.passphrase ?? ""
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

    static func validatePrivateKeyPEM(_ raw: String, passphrase: String = "") throws -> String {
        let normalized = raw
            .replacingOccurrences(of: "\r\n", with: "\n")
            .replacingOccurrences(of: "\r", with: "\n")
            .trimmingCharacters(in: .whitespacesAndNewlines)

        guard !normalized.isEmpty, !normalized.contains("\0"), !passphrase.contains("\0") else {
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "Invalid SSH private key."]
            )
        }

        let pemWithNewline = normalized + "\n"
        var errBuf = [CChar](repeating: 0, count: 256)
        let rc: Int32 = pemWithNewline.withCString { cPem in
            if passphrase.isEmpty {
                return gliff_validate_private_key(cPem, nil, &errBuf, Int32(errBuf.count))
            }
            return passphrase.withCString { cPass in
                gliff_validate_private_key(cPem, cPass, &errBuf, Int32(errBuf.count))
            }
        }
        guard rc == 0 else {
            let msg = String(cString: errBuf)
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: Int(rc),
                userInfo: [NSLocalizedDescriptionKey: msg.isEmpty ? "Invalid SSH private key." : msg]
            )
        }
        return pemWithNewline
    }

    func importDefaultPrivateKey(privatePEM: String, passphrase: String, publicKeyLine: String?) throws {
        let validatedPEM = try Self.validatePrivateKeyPEM(privatePEM, passphrase: passphrase)
        let normalizedPub = publicKeyLine.flatMap { $0.isEmpty ? nil : $0 }
        let bundle = SSHKeyBundle(privateKeyPEM: validatedPEM, publicKeyLine: normalizedPub, passphrase: passphrase)
        try KeychainStore.saveCodable(bundle, account: KeychainStore.defaultSSHKeyBundleAccount)
        defaultSSHPublicKey = normalizedPub
    }

    var hasDefaultPrivateKey: Bool {
        !(Self.loadDefaultSSHKeyBundle()?.privateKeyPEM ?? "").isEmpty
    }
}

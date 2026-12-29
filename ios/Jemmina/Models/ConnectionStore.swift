import Foundation
import GliffBridge
import UIKit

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
    @Published private(set) var credentials: [SavedCredential] = []
    @Published private(set) var thumbnailRevisions: [UUID: Int] = [:]

    private let fileURL: URL
    private let credentialsFileURL: URL
    private let thumbnails: ThumbnailStore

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
        self.credentialsFileURL = baseDir.appendingPathComponent("credentials.json")
        self.thumbnails = ThumbnailStore(directory: baseDir.appendingPathComponent("thumbnails", isDirectory: true))
        load()
    }

    func load() {
        let decoder = JSONDecoder()
        decoder.dateDecodingStrategy = .iso8601

        if let data = try? Data(contentsOf: fileURL),
           let decoded = try? decoder.decode([Connection].self, from: data)
        {
            connections = decoded
        } else {
            connections = []
        }

        if let data = try? Data(contentsOf: credentialsFileURL),
           let decoded = try? decoder.decode([SavedCredential].self, from: data)
        {
            credentials = decoded
        } else {
            credentials = []
        }
    }

    private func persist(_ list: [Connection]) throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        encoder.dateEncodingStrategy = .iso8601
        let data = try encoder.encode(list)
        try data.write(to: fileURL, options: .atomic)
    }

    private func persistCredentials(_ list: [SavedCredential]) throws {
        let encoder = JSONEncoder()
        encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
        let data = try encoder.encode(list)
        try data.write(to: credentialsFileURL, options: .atomic)
    }

    private func persistBestEffort() {
        try? persist(connections)
    }

    // MARK: - Connections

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
            if creds.privateKeyPEM.isEmpty {
                creds.passphrase = ""
            }
            updatedCreds = creds
        }

        var nextConnection = connection
        let targetChanged = existing.map {
            $0.kind != connection.kind || $0.host != connection.host || $0.effectivePort != connection.effectivePort
        } ?? false
        if targetChanged {
            nextConnection.runsLinux = nil
        }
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
        if targetChanged {
            deleteThumbnail(for: nextConnection.id)
        }
        if newRevision != nil, oldAccount != newAccount {
            try? KeychainStore.delete(account: oldAccount)
        }
    }

    func delete(_ connection: Connection) {
        connections.removeAll { $0.id == connection.id }
        deleteThumbnail(for: connection.id)
        persistBestEffort()
        try? KeychainStore.delete(
            account: KeychainStore.credentialsAccount(for: connection.id, revision: connection.credentialRevision)
        )
        if connection.credentialRevision != nil {
            try? KeychainStore.delete(account: KeychainStore.credentialsAccount(for: connection.id, revision: nil))
        }
    }

    // MARK: - Thumbnails

    func thumbnailImage(for connectionID: UUID) -> UIImage? {
        thumbnails.image(for: connectionID)
    }

    func thumbnailURL(for connectionID: UUID) -> URL {
        thumbnails.fileURL(for: connectionID)
    }

    @discardableResult
    func saveThumbnail(_ image: UIImage, for connectionID: UUID) -> Bool {
        guard connection(for: connectionID) != nil else { return false }
        guard thumbnails.save(image, for: connectionID) else { return false }
        bumpThumbnailRevision(for: connectionID)
        return true
    }

    @discardableResult
    func saveThumbnailJPEG(_ jpeg: Data, decodedImage: UIImage? = nil, for connectionID: UUID) -> Bool {
        guard connection(for: connectionID) != nil else { return false }
        guard thumbnails.saveJPEG(jpeg, decodedImage: decodedImage, for: connectionID) else { return false }
        bumpThumbnailRevision(for: connectionID)
        return true
    }

    func deleteThumbnail(for connectionID: UUID) {
        thumbnails.delete(for: connectionID)
        bumpThumbnailRevision(for: connectionID)
    }

    private func bumpThumbnailRevision(for connectionID: UUID) {
        let next = (thumbnailRevisions[connectionID] ?? 0) + 1
        if Thread.isMainThread {
            thumbnailRevisions[connectionID] = next
        } else {
            DispatchQueue.main.async { [weak self] in
                self?.thumbnailRevisions[connectionID] = (self?.thumbnailRevisions[connectionID] ?? 0) + 1
            }
        }
    }

    func markConnected(_ connectionID: UUID, runsLinux: Bool) {
        guard let idx = connections.firstIndex(where: { $0.id == connectionID }) else { return }
        connections[idx].lastConnectedAt = Date()
        connections[idx].runsLinux = runsLinux ? true : nil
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

    func setRdpDisplayScale(_ scale: RdpDisplayScale, for connectionID: UUID) {
        guard let idx = connections.firstIndex(where: { $0.id == connectionID }) else { return }
        connections[idx].rdpScalePercent = (scale == .auto) ? nil : scale.rawValue
        persistBestEffort()
    }

    func connection(for id: UUID) -> Connection? {
        connections.first { $0.id == id }
    }

    // MARK: - Reusable Saved Credentials

    func credential(for id: UUID) -> SavedCredential? {
        credentials.first { $0.id == id }
    }

    func connectionsUsing(_ credentialID: UUID) -> [Connection] {
        connections.filter { $0.credentialID == credentialID }
    }

    func saveCredential(
        _ credential: SavedCredential,
        password: String?,
        privateKeyPEM: String?,
        passphrase: String?
    ) throws {
        let existing = credentials.first(where: { $0.id == credential.id })
        let oldRevision = existing?.secretRevision ?? credential.secretRevision
        let oldAccount = KeychainStore.savedCredentialAccount(for: credential.id, revision: oldRevision)

        let shouldUpdateSecrets = password != nil || privateKeyPEM != nil || passphrase != nil
        var updatedSecrets: ConnectionCredentials?
        if shouldUpdateSecrets {
            var secrets: ConnectionCredentials
            if password != nil && privateKeyPEM != nil && passphrase != nil {
                secrets = ConnectionCredentials()
            } else {
                secrets = try KeychainStore.loadCodable(ConnectionCredentials.self, account: oldAccount) ?? ConnectionCredentials()
            }
            if let password { secrets.password = password }
            if let passphrase { secrets.passphrase = passphrase }
            if let privateKeyPEM {
                let trimmed = privateKeyPEM.trimmingCharacters(in: .whitespacesAndNewlines)
                secrets.privateKeyPEM = trimmed.isEmpty
                    ? ""
                    : try Self.validatePrivateKeyPEM(trimmed, passphrase: secrets.passphrase)
            } else if passphrase != nil, !secrets.privateKeyPEM.isEmpty {
                secrets.privateKeyPEM = try Self.validatePrivateKeyPEM(secrets.privateKeyPEM, passphrase: secrets.passphrase)
            }
            if secrets.privateKeyPEM.isEmpty {
                secrets.passphrase = ""
            }
            if secrets.password.isEmpty && secrets.privateKeyPEM.isEmpty {
                throw NSError(
                    domain: "Jemmina.Credential",
                    code: 2,
                    userInfo: [NSLocalizedDescriptionKey: "Enter a password or an SSH private key."]
                )
            }
            if secrets.password.isEmpty,
               connectionsUsing(credential.id).contains(where: { $0.kind == .mac || $0.kind == .windows })
            {
                throw NSError(
                    domain: "Jemmina.Credential",
                    code: 1,
                    userInfo: [NSLocalizedDescriptionKey: "Password cannot be empty while this credential is used by a Mac or RDP machine."]
                )
            }
            updatedSecrets = secrets
        }

        var nextCredential = credential
        if let secrets = updatedSecrets, secrets.privateKeyPEM.isEmpty {
            nextCredential.sshPublicKey = nil
        }
        let newRevision: UUID?
        let newAccount: String?
        if let secrets = updatedSecrets {
            let rev = UUID()
            let account = KeychainStore.savedCredentialAccount(for: credential.id, revision: rev)
            if !secrets.isEmpty {
                try KeychainStore.saveCodable(secrets, account: account)
            }
            nextCredential.secretRevision = rev
            newRevision = rev
            newAccount = account
        } else {
            nextCredential.secretRevision = oldRevision
            newRevision = nil
            newAccount = nil
        }

        var nextCredentials = credentials
        if let idx = nextCredentials.firstIndex(where: { $0.id == nextCredential.id }) {
            nextCredentials[idx] = nextCredential
        } else {
            nextCredentials.append(nextCredential)
        }

        do {
            try persistCredentials(nextCredentials)
        } catch {
            if let newAccount {
                try? KeychainStore.delete(account: newAccount)
            }
            throw error
        }

        credentials = nextCredentials
        if newRevision != nil, oldAccount != newAccount {
            try? KeychainStore.delete(account: oldAccount)
        }
    }

    func deleteCredential(_ credential: SavedCredential) throws {
        var nextConnections = connections
        var detachedAny = false
        for idx in nextConnections.indices where nextConnections[idx].credentialID == credential.id {
            nextConnections[idx].credentialID = nil
            nextConnections[idx].username = credential.username
            detachedAny = true
        }
        let nextCredentials = credentials.filter { $0.id != credential.id }

        if detachedAny {
            try persist(nextConnections)
        }
        do {
            try persistCredentials(nextCredentials)
        } catch {
            if detachedAny {
                try? persist(connections)
            }
            throw error
        }

        connections = nextConnections
        credentials = nextCredentials
        try? KeychainStore.delete(
            account: KeychainStore.savedCredentialAccount(for: credential.id, revision: credential.secretRevision)
        )
        if credential.secretRevision != nil {
            try? KeychainStore.delete(account: KeychainStore.savedCredentialAccount(for: credential.id, revision: nil))
        }
    }

    private static func loadSavedCredentialSecrets(for credential: SavedCredential) -> ConnectionCredentials? {
        try? KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.savedCredentialAccount(for: credential.id, revision: credential.secretRevision)
        )
    }

    func loadSavedCredentialSecrets(for credential: SavedCredential) throws -> StoredConnectionCredentials {
        guard let secrets = try KeychainStore.loadCodable(
            ConnectionCredentials.self,
            account: KeychainStore.savedCredentialAccount(for: credential.id, revision: credential.secretRevision)
        ) else {
            return StoredConnectionCredentials(password: "", privateKeyPEM: "", passphrase: "")
        }
        return StoredConnectionCredentials(
            password: secrets.password,
            privateKeyPEM: secrets.privateKeyPEM,
            passphrase: secrets.passphrase
        )
    }

    func hasSavedPassword(for credential: SavedCredential) -> Bool {
        !(Self.loadSavedCredentialSecrets(for: credential)?.password ?? "").isEmpty
    }

    func hasSavedPrivateKey(for credential: SavedCredential) -> Bool {
        !(Self.loadSavedCredentialSecrets(for: credential)?.privateKeyPEM ?? "").isEmpty
    }

    // MARK: - Resolved Connection Credentials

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

    func resolvedUsername(for connection: Connection) -> String {
        if let credID = connection.credentialID, let saved = credential(for: credID) {
            return saved.username
        }
        return connection.username
    }

    func password(for connection: Connection) -> String {
        if let credID = connection.credentialID, let saved = credential(for: credID) {
            return Self.loadSavedCredentialSecrets(for: saved)?.password ?? ""
        }
        return Self.loadCredentials(for: connection)?.password ?? ""
    }

    func privateKeyPEM(for connection: Connection) -> String {
        if let credID = connection.credentialID, let saved = credential(for: credID) {
            return Self.loadSavedCredentialSecrets(for: saved)?.privateKeyPEM ?? ""
        }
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
        if let credID = connection.credentialID, let saved = credential(for: credID) {
            if let secrets = Self.loadSavedCredentialSecrets(for: saved), !secrets.privateKeyPEM.isEmpty {
                return secrets.passphrase
            }
            return ""
        }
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

    // MARK: - SSH Key Generation & Validation

    static func generateEd25519KeyPair(comment: String = "jemmina-ios") throws -> (privateKeyPEM: String, publicKeyLine: String) {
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
        return (String(cString: privBuf), String(cString: pubBuf))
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
}

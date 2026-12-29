import CryptoKit
import Foundation
import GliffBridge
import Security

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
        ]
        guard supportedLabels.contains(label) else {
            throw invalid("Unsupported key format (\(label)). Paste an OpenSSH or PEM private key, not a public key.")
        }

        let expectedFooter = "-----END \(label)-----"
        guard last == expectedFooter else {
            throw invalid("Incomplete private key: missing \(expectedFooter).")
        }

        var pemHeaders: [String: String] = [:]
        var base64Body = ""
        var sawBody = false
        for line in lines.dropFirst().dropLast() {
            if !sawBody, let colon = line.firstIndex(of: ":") {
                let key = line[..<colon].trimmingCharacters(in: .whitespaces).lowercased()
                let value = line[line.index(after: colon)...].trimmingCharacters(in: .whitespaces)
                pemHeaders[key] = value
                continue
            }
            sawBody = true
            base64Body.append(line)
        }

        guard !base64Body.isEmpty, let decoded = Data(base64Encoded: base64Body) else {
            throw invalid("Private key body is not valid Base64.")
        }

        switch label {
        case "OPENSSH PRIVATE KEY":
            try validateOpenSSHPrivateKey(decoded, passphrase: passphrase)
        case "PRIVATE KEY":
            try validatePKCS8PrivateKey(pem: normalized, der: decoded)
        case "ENCRYPTED PRIVATE KEY":
            try validateEncryptedPKCS8PrivateKey(der: decoded, passphrase: passphrase)
        case "RSA PRIVATE KEY":
            try validateLegacyPEMPrivateKey(
                der: decoded,
                keyType: kSecAttrKeyTypeRSA,
                pemHeaders: pemHeaders,
                passphrase: passphrase
            )
        case "EC PRIVATE KEY":
            try validateLegacyPEMPrivateKey(
                der: decoded,
                keyType: kSecAttrKeyTypeECSECPrimeRandom,
                pemHeaders: pemHeaders,
                passphrase: passphrase
            )
        default:
            throw invalid("Unsupported key format.")
        }

        return normalized + "\n"
    }

    private static func keyError(_ message: String) -> NSError {
        NSError(domain: "Jemmina.SSHKey", code: 1, userInfo: [NSLocalizedDescriptionKey: message])
    }

    private static func validateOpenSSHPrivateKey(_ data: Data, passphrase: String) throws {
        let magic = Data("openssh-key-v1\0".utf8)
        guard data.starts(with: magic) else {
            throw keyError("Invalid OpenSSH private key header.")
        }
        var reader = SSHWireReader(data: data, offset: magic.count)
        let cipherName = try reader.readString()
        let kdfName = try reader.readString()
        let kdfOptions = try reader.readBytes()
        let numKeys = try reader.readUInt32()
        guard numKeys == 1 else {
            throw keyError("OpenSSH private key must contain exactly one key.")
        }
        let publicKeyBlob = try reader.readBytes()
        let privateBlock = try reader.readBytes()
        guard reader.isAtEnd else {
            throw keyError("OpenSSH private key contains unexpected trailing bytes.")
        }

        let pubInfo = try parseAndValidateSSHPublicKeyBlob(publicKeyBlob)

        if cipherName == "none" {
            guard kdfName == "none", kdfOptions.isEmpty else {
                throw keyError("Invalid unencrypted OpenSSH key KDF parameters.")
            }
            var priv = SSHWireReader(data: privateBlock)
            let check1 = try priv.readUInt32()
            let check2 = try priv.readUInt32()
            guard check1 == check2 else {
                throw keyError("OpenSSH private key checksum mismatch.")
            }
            let privType = try priv.readString()
            guard privType == pubInfo.keyType else {
                throw keyError("OpenSSH private key type does not match public key.")
            }
            switch privType {
            case "ssh-ed25519":
                let pub = try priv.readBytes()
                let privBytes = try priv.readBytes()
                guard pub == pubInfo.keyMaterial, privBytes.count == 64 else {
                    throw keyError("Invalid OpenSSH Ed25519 private key material.")
                }
                let seed = Data(privBytes.prefix(32))
                let embeddedPub = Data(privBytes.suffix(32))
                guard embeddedPub == pub else {
                    throw keyError("OpenSSH Ed25519 public/private key mismatch.")
                }
                let derived = try Curve25519.Signing.PrivateKey(rawRepresentation: seed).publicKey.rawRepresentation
                guard derived == pub else {
                    throw keyError("OpenSSH Ed25519 private key failed cryptographic verification.")
                }
            case "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521":
                let curve = try priv.readString()
                let pubPoint = try priv.readBytes()
                let scalarMPInt = try priv.readBytes()
                guard pubPoint == pubInfo.keyMaterial else {
                    throw keyError("OpenSSH ECDSA public/private key mismatch.")
                }
                try validateECDSAPrivateScalar(curve: curve, scalarMPInt: scalarMPInt, expectedX963Public: pubPoint)
            case "ssh-rsa":
                let n = try priv.readBytes()
                let e = try priv.readBytes()
                let d = try priv.readBytes()
                let iqmp = try priv.readBytes()
                let p = try priv.readBytes()
                let q = try priv.readBytes()
                guard !n.isEmpty, !e.isEmpty, !d.isEmpty, !iqmp.isEmpty, !p.isEmpty, !q.isEmpty,
                      n == pubInfo.rsaN, e == pubInfo.rsaE
                else {
                    throw keyError("Invalid OpenSSH RSA private key material.")
                }
            default:
                throw keyError("Unsupported OpenSSH key type (\(privType)).")
            }
            _ = try priv.readBytes() // comment
            let pad = priv.remainingBytes()
            guard pad.count < 8 else {
                throw keyError("Invalid OpenSSH private key padding.")
            }
            for (idx, byte) in pad.enumerated() where byte != UInt8(idx + 1) {
                throw keyError("Corrupted OpenSSH private key padding.")
            }
        } else {
            let blockSize: Int
            switch cipherName {
            case "aes128-ctr", "aes192-ctr", "aes256-ctr",
                 "aes128-cbc", "aes192-cbc", "aes256-cbc",
                 "aes128-gcm@openssh.com", "aes256-gcm@openssh.com":
                blockSize = 16
            case "chacha20-poly1305@openssh.com":
                blockSize = 8
            default:
                throw keyError("Unsupported OpenSSH cipher (\(cipherName)).")
            }
            guard kdfName == "bcrypt" else {
                throw keyError("Unsupported OpenSSH KDF (\(kdfName)).")
            }
            var kdfReader = SSHWireReader(data: kdfOptions)
            let salt = try kdfReader.readBytes()
            let rounds = try kdfReader.readUInt32()
            guard !salt.isEmpty, rounds > 0, kdfReader.isAtEnd else {
                throw keyError("Invalid OpenSSH bcrypt KDF options.")
            }
            guard !privateBlock.isEmpty, privateBlock.count % blockSize == 0 else {
                throw keyError("Encrypted OpenSSH private key block is truncated or malformed.")
            }
            guard !passphrase.isEmpty else {
                throw keyError("This OpenSSH private key is encrypted; enter its passphrase.")
            }
        }
    }

    private struct SSHPublicKeyInfo {
        var keyType: String
        var keyMaterial: Data
        var rsaN: Data?
        var rsaE: Data?
    }

    private static func parseAndValidateSSHPublicKeyBlob(_ blob: Data) throws -> SSHPublicKeyInfo {
        var r = SSHWireReader(data: blob)
        let keyType = try r.readString()
        switch keyType {
        case "ssh-ed25519":
            let pub = try r.readBytes()
            guard r.isAtEnd, pub.count == 32 else {
                throw keyError("Invalid OpenSSH Ed25519 public key.")
            }
            _ = try Curve25519.Signing.PublicKey(rawRepresentation: pub)
            return SSHPublicKeyInfo(keyType: keyType, keyMaterial: pub)
        case "ecdsa-sha2-nistp256", "ecdsa-sha2-nistp384", "ecdsa-sha2-nistp521":
            let curve = try r.readString()
            let point = try r.readBytes()
            guard r.isAtEnd else {
                throw keyError("Invalid OpenSSH ECDSA public key.")
            }
            switch (keyType, curve) {
            case ("ecdsa-sha2-nistp256", "nistp256"):
                _ = try P256.Signing.PublicKey(x963Representation: point)
            case ("ecdsa-sha2-nistp384", "nistp384"):
                _ = try P384.Signing.PublicKey(x963Representation: point)
            case ("ecdsa-sha2-nistp521", "nistp521"):
                _ = try P521.Signing.PublicKey(x963Representation: point)
            default:
                throw keyError("Mismatched OpenSSH ECDSA curve (\(curve)).")
            }
            return SSHPublicKeyInfo(keyType: keyType, keyMaterial: point)
        case "ssh-rsa":
            let e = try r.readBytes()
            let n = try r.readBytes()
            guard r.isAtEnd, !e.isEmpty, n.count >= 64 else {
                throw keyError("Invalid OpenSSH RSA public key.")
            }
            return SSHPublicKeyInfo(keyType: keyType, keyMaterial: blob, rsaN: n, rsaE: e)
        default:
            throw keyError("Unsupported OpenSSH key type (\(keyType)).")
        }
    }

    private static func validateECDSAPrivateScalar(
        curve: String,
        scalarMPInt: Data,
        expectedX963Public: Data
    ) throws {
        let targetLen: Int
        switch curve {
        case "nistp256": targetLen = 32
        case "nistp384": targetLen = 48
        case "nistp521": targetLen = 66
        default:
            throw keyError("Unsupported ECDSA curve (\(curve)).")
        }
        var stripped = scalarMPInt
        while stripped.count > targetLen, stripped.first == 0 {
            stripped.removeFirst()
        }
        guard !stripped.isEmpty, stripped.count <= targetLen else {
            throw keyError("Invalid OpenSSH ECDSA private key scalar.")
        }
        let padded = Data(repeating: 0, count: targetLen - stripped.count) + stripped
        let derived: Data
        switch curve {
        case "nistp256":
            derived = try P256.Signing.PrivateKey(rawRepresentation: padded).publicKey.x963Representation
        case "nistp384":
            derived = try P384.Signing.PrivateKey(rawRepresentation: padded).publicKey.x963Representation
        case "nistp521":
            derived = try P521.Signing.PrivateKey(rawRepresentation: padded).publicKey.x963Representation
        default:
            throw keyError("Unsupported ECDSA curve (\(curve)).")
        }
        guard derived == expectedX963Public else {
            throw keyError("OpenSSH ECDSA private key failed cryptographic verification.")
        }
    }

    private static func validatePKCS8PrivateKey(pem: String, der: Data) throws {
        // 1. EC (P-256 / P-384 / P-521) via CryptoKit
        if (try? P256.Signing.PrivateKey(pemRepresentation: pem)) != nil
            || (try? P384.Signing.PrivateKey(pemRepresentation: pem)) != nil
            || (try? P521.Signing.PrivateKey(pemRepresentation: pem)) != nil
        {
            return
        }

        // 2. Ed25519 RFC 8410 PrivateKeyInfo (exact 48-byte DER structure)
        let ed25519Prefix = Data([
            0x30, 0x2E, 0x02, 0x01, 0x00, 0x30, 0x05, 0x06,
            0x03, 0x2B, 0x65, 0x70, 0x04, 0x22, 0x04, 0x20,
        ])
        if der.count == 48 && der.starts(with: ed25519Prefix) {
            let seed = Data(der.suffix(32))
            _ = try Curve25519.Signing.PrivateKey(rawRepresentation: seed)
            return
        }

        // 3. RSA PKCS#8: unwrap PrivateKeyInfo -> PKCS#1 RSAPrivateKey and validate via SecKey
        if let pkcs1 = unwrapPKCS8RSAPrivateKey(der),
           createSecPrivateKey(der: pkcs1, keyType: kSecAttrKeyTypeRSA)
        {
            return
        }

        throw keyError("Invalid or unsupported PKCS#8 private key.")
    }

    private static func validateEncryptedPKCS8PrivateKey(der: Data, passphrase: String) throws {
        guard !passphrase.isEmpty else {
            throw keyError("This PKCS#8 private key is encrypted; enter its passphrase.")
        }
        // EncryptedPrivateKeyInfo ::= SEQUENCE { encryptionAlgorithm SEQUENCE { OID, ... }, encryptedData OCTET STRING }
        var outer = ASN1DERReader(data: der)
        let seq = try outer.readElement(expectedTag: 0x30)
        guard outer.isAtEnd else {
            throw keyError("Encrypted PKCS#8 key contains unexpected trailing bytes.")
        }
        var inner = ASN1DERReader(data: seq)
        let algSeq = try inner.readElement(expectedTag: 0x30)
        var algReader = ASN1DERReader(data: algSeq)
        let oid = try algReader.readElement(expectedTag: 0x06)
        let encryptedData = try inner.readElement(expectedTag: 0x04)
        guard !oid.isEmpty, encryptedData.count >= 16, inner.isAtEnd else {
            throw keyError("Invalid encrypted PKCS#8 private key structure.")
        }
    }

    private static func validateLegacyPEMPrivateKey(
        der: Data,
        keyType: CFString,
        pemHeaders: [String: String],
        passphrase: String
    ) throws {
        if let procType = pemHeaders["proc-type"], procType.uppercased().contains("ENCRYPTED") {
            guard let dekInfo = pemHeaders["dek-info"], !dekInfo.isEmpty, der.count >= 16 else {
                throw keyError("Invalid encrypted PEM private key headers or payload.")
            }
            guard !passphrase.isEmpty else {
                throw keyError("This PEM private key is encrypted; enter its passphrase.")
            }
            return
        }
        guard createSecPrivateKey(der: der, keyType: keyType) else {
            throw keyError("Invalid PEM private key payload.")
        }
    }

    private static func createSecPrivateKey(der: Data, keyType: CFString) -> Bool {
        let attrs: [String: Any] = [
            kSecAttrKeyType as String: keyType,
            kSecAttrKeyClass as String: kSecAttrKeyClassPrivate,
        ]
        var cfError: Unmanaged<CFError>?
        return SecKeyCreateWithData(der as CFData, attrs as CFDictionary, &cfError) != nil
    }

    private static func unwrapPKCS8RSAPrivateKey(_ der: Data) -> Data? {
        var outer = ASN1DERReader(data: der)
        guard let seq = try? outer.readElement(expectedTag: 0x30), outer.isAtEnd else { return nil }
        var inner = ASN1DERReader(data: seq)
        guard let version = try? inner.readElement(expectedTag: 0x02), version == Data([0x00]),
              let algSeq = try? inner.readElement(expectedTag: 0x30)
        else { return nil }
        var alg = ASN1DERReader(data: algSeq)
        // rsaEncryption OID 1.2.840.113549.1.1.1
        let rsaOID = Data([0x2A, 0x86, 0x48, 0x86, 0xF7, 0x0D, 0x01, 0x01, 0x01])
        guard let oid = try? alg.readElement(expectedTag: 0x06), oid == rsaOID,
              let pkcs1 = try? inner.readElement(expectedTag: 0x04),
              inner.isAtEnd
        else { return nil }
        return pkcs1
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

private struct SSHWireReader {
    let bytes: [UInt8]
    var offset: Int

    init(data: Data, offset: Int = 0) {
        self.bytes = Array(data)
        self.offset = offset
    }

    var isAtEnd: Bool { offset == bytes.count }

    func remainingBytes() -> [UInt8] {
        Array(bytes[offset...])
    }

    mutating func readUInt32() throws -> UInt32 {
        guard offset + 4 <= bytes.count else {
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "Truncated OpenSSH key data."]
            )
        }
        let v = (UInt32(bytes[offset]) << 24)
            | (UInt32(bytes[offset + 1]) << 16)
            | (UInt32(bytes[offset + 2]) << 8)
            | UInt32(bytes[offset + 3])
        offset += 4
        return v
    }

    mutating func readBytes() throws -> Data {
        let len = Int(try readUInt32())
        guard len >= 0, offset + len <= bytes.count else {
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "Truncated OpenSSH key field."]
            )
        }
        let slice = Data(bytes[offset..<(offset + len)])
        offset += len
        return slice
    }

    mutating func readString() throws -> String {
        let data = try readBytes()
        guard let str = String(data: data, encoding: .utf8) else {
            throw NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "Invalid UTF-8 string in OpenSSH key."]
            )
        }
        return str
    }
}

private struct ASN1DERReader {
    let bytes: [UInt8]
    var offset: Int = 0

    init(data: Data) {
        self.bytes = Array(data)
    }

    var isAtEnd: Bool { offset == bytes.count }

    mutating func readElement(expectedTag: UInt8) throws -> Data {
        func fail() -> NSError {
            NSError(
                domain: "Jemmina.SSHKey",
                code: 1,
                userInfo: [NSLocalizedDescriptionKey: "Invalid DER key structure."]
            )
        }
        guard offset < bytes.count, bytes[offset] == expectedTag else { throw fail() }
        offset += 1
        guard offset < bytes.count else { throw fail() }
        let lenByte = bytes[offset]
        offset += 1
        let length: Int
        if (lenByte & 0x80) == 0 {
            length = Int(lenByte)
        } else {
            let count = Int(lenByte & 0x7F)
            guard count >= 1, count <= 4, offset + count <= bytes.count else { throw fail() }
            var acc = 0
            for _ in 0..<count {
                acc = (acc << 8) | Int(bytes[offset])
                offset += 1
            }
            length = acc
        }
        guard offset + length <= bytes.count else { throw fail() }
        let content = Data(bytes[offset..<(offset + length)])
        offset += length
        return content
    }
}

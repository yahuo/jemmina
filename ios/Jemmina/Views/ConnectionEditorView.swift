import SwiftUI

struct ConnectionEditorView: View {
    @ObservedObject var store: ConnectionStore
    let existing: Connection?
    @Environment(\.dismiss) private var dismiss

    @State private var name: String = ""
    @State private var kind: ConnectionKind = .mac
    @State private var host: String = ""
    @State private var portText: String = ""
    @State private var username: String = ""
    @State private var password: String = ""
    @State private var selectedCredentialID: UUID?
    @State private var domain: String = ""
    @State private var rdpDisplayScale: RdpDisplayScale = .auto
    @State private var serverBin: String = ""
    @State private var includeCustomPrivateKey: Bool = false
    @State private var customPrivateKey: String = ""
    @State private var passphrase: String = ""
    @State private var trustedFingerprint: String?
    @State private var trustedKeyType: String?
    @State private var saveError: String?
    @State private var didLoadInitial: Bool = false
    @State private var credentialsLoaded: Bool = true
    @State private var initialPassword: String = ""
    @State private var initialCustomPrivateKey: String = ""
    @State private var initialPassphrase: String = ""
    @State private var showPassword: Bool = false

    var body: some View {
        NavigationStack {
            Form {
                Section("Machine") {
                    Picker("Type", selection: $kind) {
                        ForEach(ConnectionKind.allCases) { item in
                            Text(item.displayName).tag(item)
                        }
                    }
                    .disabled(existing != nil)

                    LabeledContent("Name") {
                        TextField("Optional", text: $name)
                            .multilineTextAlignment(.trailing)
                            .textInputAutocapitalization(.words)
                    }

                    LabeledContent("Host") {
                        TextField("Hostname or IP", text: $host)
                            .multilineTextAlignment(.trailing)
                            .keyboardType(.URL)
                            .textInputAutocapitalization(.never)
                            .autocorrectionDisabled()
                    }

                    LabeledContent("Port") {
                        TextField(String(kind.defaultPort), text: $portText)
                            .multilineTextAlignment(.trailing)
                            .keyboardType(.numberPad)
                    }

                    if hasInvalidPort {
                        Text("Port must be between 1 and 65535.")
                            .font(.footnote)
                            .foregroundStyle(.red)
                    }
                }

                Section("Credentials") {
                    if !availableCredentials.isEmpty {
                        Picker("Credential", selection: $selectedCredentialID) {
                            Text("Custom").tag(UUID?.none)
                            ForEach(availableCredentials) { cred in
                                Text(cred.title).tag(Optional(cred.id))
                            }
                        }
                        .onChange(of: selectedCredentialID) { oldValue, newValue in
                            if newValue == nil,
                               let oldID = oldValue,
                               let oldCred = store.credential(for: oldID),
                               username.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
                            {
                                username = oldCred.username
                            }
                        }
                    }

                    if let selectedCred = selectedCredential {
                        LabeledContent("Username") {
                            Text(selectedCred.username)
                                .foregroundStyle(.secondary)
                        }
                        if selectedCredentialMissingPassword {
                            Text("This credential has no password. \(kind.displayName) connections require a password.")
                                .font(.footnote)
                                .foregroundStyle(.red)
                        }
                    } else {
                        LabeledContent("Username") {
                            TextField("Required", text: $username)
                                .multilineTextAlignment(.trailing)
                                .textContentType(.username)
                                .textInputAutocapitalization(.never)
                                .autocorrectionDisabled()
                        }

                        LabeledContent("Password") {
                            HStack(spacing: 8) {
                                Group {
                                    if showPassword {
                                        TextField(passwordPlaceholder, text: $password)
                                            .textInputAutocapitalization(.never)
                                            .autocorrectionDisabled()
                                    } else {
                                        SecureField(passwordPlaceholder, text: $password)
                                    }
                                }
                                .multilineTextAlignment(.trailing)
                                .textContentType(.password)

                                Button {
                                    showPassword.toggle()
                                } label: {
                                    Image(systemName: showPassword ? "eye.slash" : "eye")
                                        .foregroundStyle(.secondary)
                                }
                                .buttonStyle(.plain)
                                .accessibilityLabel(showPassword ? "Hide Password" : "Show Password")
                            }
                        }
                    }
                    if kind == .windows {
                        LabeledContent("Domain") {
                            TextField("Optional", text: $domain)
                                .multilineTextAlignment(.trailing)
                                .textInputAutocapitalization(.never)
                                .autocorrectionDisabled()
                        }
                    }
                }

                if kind == .windows {
                    Section("Display") {
                        Picker("Scale", selection: $rdpDisplayScale) {
                            ForEach(RdpDisplayScale.allCases) { option in
                                Text(option.displayName).tag(option)
                            }
                        }
                    }

                    if let fp = trustedFingerprint, !fp.isEmpty {
                        Section("Trusted TLS Certificate") {
                            Text(fp)
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                            Button("Forget Certificate", role: .destructive) {
                                trustedFingerprint = nil
                                trustedKeyType = nil
                            }
                        }
                    }
                }

                if kind == .omarchy {
                    Section("Omarchy (SSH)") {
                        if let selectedCred = selectedCredential {
                            if store.hasSavedPrivateKey(for: selectedCred) {
                                Text("Using SSH private key from \(selectedCred.title).")
                                    .font(.footnote)
                                    .foregroundStyle(.secondary)
                            }
                        } else {
                            Toggle("Include SSH Private Key", isOn: $includeCustomPrivateKey)
                            if includeCustomPrivateKey {
                                TextEditor(text: $customPrivateKey)
                                    .font(.system(.footnote, design: .monospaced))
                                    .frame(minHeight: 110)
                                    .autocorrectionDisabled()
                                    .textInputAutocapitalization(.never)
                                LabeledContent("Passphrase") {
                                    SecureField("Optional", text: $passphrase)
                                        .multilineTextAlignment(.trailing)
                                }
                            }
                        }
                        LabeledContent("Server") {
                            TextField("gliff-server", text: $serverBin)
                                .multilineTextAlignment(.trailing)
                                .textInputAutocapitalization(.never)
                                .autocorrectionDisabled()
                        }
                    }

                    if let fp = trustedFingerprint, !fp.isEmpty {
                        Section("Trusted SSH Host Key") {
                            VStack(alignment: .leading, spacing: 4) {
                                if let type = trustedKeyType {
                                    Text(type)
                                        .font(.caption.weight(.semibold))
                                        .foregroundStyle(.secondary)
                                }
                                Text(fp)
                                    .font(.system(.caption, design: .monospaced))
                                    .textSelection(.enabled)
                            }
                            Button("Forget Host Key", role: .destructive) {
                                trustedFingerprint = nil
                                trustedKeyType = nil
                            }
                        }
                    }
                }

                if let saveError {
                    Section {
                        Text(saveError)
                            .foregroundStyle(.red)
                    }
                }
            }
            .scrollDismissesKeyboard(.interactively)
            .navigationTitle(existing == nil ? "New Machine" : "Edit Machine")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .cancellationAction) {
                    Button("Cancel") { dismiss() }
                }
                ToolbarItem(placement: .confirmationAction) {
                    Button("Save") { saveAndDismiss() }
                        .disabled(!canSave)
                }
            }
            .onAppear(perform: loadInitial)
        }
    }

    private var passwordPlaceholder: String {
        (kind == .mac || kind == .windows) ? "Required" : "Optional"
    }

    private var parsedPort: Int? {
        Connection.parsePortInput(portText)
    }

    private var hasInvalidPort: Bool {
        parsedPort == nil
    }

    private var availableCredentials: [SavedCredential] {
        switch kind {
        case .mac, .windows:
            return store.credentials.filter {
                store.hasSavedPassword(for: $0) || $0.id == selectedCredentialID
            }
        case .omarchy:
            return store.credentials
        }
    }

    private var selectedCredential: SavedCredential? {
        guard let id = selectedCredentialID else { return nil }
        return store.credential(for: id)
    }

    private var selectedCredentialMissingPassword: Bool {
        guard (kind == .mac || kind == .windows), let cred = selectedCredential else { return false }
        return !store.hasSavedPassword(for: cred)
    }

    private var missingCustomWindowsPassword: Bool {
        kind == .windows && selectedCredential == nil && credentialsLoaded && password.isEmpty
    }

    private var canSave: Bool {
        let h = host.trimmingCharacters(in: .whitespacesAndNewlines)
        let hasValidUser = selectedCredential != nil || !username.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        return !h.isEmpty
            && hasValidUser
            && parsedPort != nil
            && !selectedCredentialMissingPassword
            && !missingCustomWindowsPassword
    }

    private func loadInitial() {
        guard !didLoadInitial else { return }
        didLoadInitial = true
        guard let existing else { return }
        name = existing.name
        kind = existing.kind
        host = existing.host
        portText = Connection.validPortRange.contains(existing.port) ? String(existing.port) : ""
        username = store.resolvedUsername(for: existing)
        domain = existing.domain ?? ""
        rdpDisplayScale = existing.rdpDisplayScale
        serverBin = existing.serverBin
        trustedFingerprint = existing.trustedHostKeyFingerprint
        trustedKeyType = existing.trustedHostKeyType
        if let credID = existing.credentialID, store.credential(for: credID) != nil {
            selectedCredentialID = credID
            credentialsLoaded = true
            return
        }
        selectedCredentialID = nil
        do {
            let creds = try store.loadStoredCredentials(for: existing)
            password = creds.password
            customPrivateKey = creds.privateKeyPEM
            passphrase = creds.passphrase
            includeCustomPrivateKey = !creds.privateKeyPEM.isEmpty
            initialPassword = creds.password
            initialCustomPrivateKey = creds.privateKeyPEM
            initialPassphrase = creds.passphrase
            credentialsLoaded = true
        } catch {
            credentialsLoaded = false
            saveError = "Could not load saved credentials from Keychain: \(error.localizedDescription)"
        }
    }

    private func saveAndDismiss() {
        let trimmedHost = host.trimmingCharacters(in: .whitespacesAndNewlines)
        let resolvedUser = selectedCredential?.username ?? username.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let validPort = parsedPort else {
            saveError = "Port must be between 1 and 65535."
            return
        }
        var conn = existing ?? Connection(
            name: "",
            kind: kind,
            host: trimmedHost,
            port: validPort,
            username: resolvedUser
        )
        conn.name = name.trimmingCharacters(in: .whitespacesAndNewlines)
        conn.kind = kind
        conn.host = trimmedHost
        conn.port = validPort
        conn.username = resolvedUser
        conn.credentialID = selectedCredential?.id
        let trimmedDomain = domain.trimmingCharacters(in: .whitespacesAndNewlines)
        conn.domain = (kind == .windows && !trimmedDomain.isEmpty) ? trimmedDomain : nil
        conn.rdpScalePercent = (kind == .windows && rdpDisplayScale != .auto) ? rdpDisplayScale.rawValue : nil
        conn.serverBin = serverBin.trimmingCharacters(in: .whitespacesAndNewlines)
        conn.trustedHostKeyFingerprint = trustedFingerprint
        conn.trustedHostKeyType = trustedKeyType

        let passwordArg: String?
        let privateKeyArg: String?
        let passphraseArg: String?
        if selectedCredential != nil {
            // Clear any legacy per-connection inline secrets when switching to a saved credential.
            if existing != nil, existing?.credentialID == nil {
                passwordArg = ""
                privateKeyArg = ""
                passphraseArg = ""
            } else {
                passwordArg = nil
                privateKeyArg = nil
                passphraseArg = nil
            }
        } else if let existing {
            if credentialsLoaded {
                passwordArg = password == initialPassword ? nil : password
                if includeCustomPrivateKey {
                    privateKeyArg = customPrivateKey == initialCustomPrivateKey ? nil : customPrivateKey
                    passphraseArg = passphrase == initialPassphrase ? nil : passphrase
                } else {
                    privateKeyArg = initialCustomPrivateKey.isEmpty ? nil : ""
                    passphraseArg = initialPassphrase.isEmpty ? nil : ""
                }
            } else {
                // Only write fields the user explicitly entered so unread Keychain
                // credentials are never silently wiped.
                passwordArg = password.isEmpty ? nil : password
                if includeCustomPrivateKey {
                    privateKeyArg = customPrivateKey.isEmpty ? nil : customPrivateKey
                    passphraseArg = passphrase.isEmpty ? nil : passphrase
                } else {
                    privateKeyArg = nil
                    passphraseArg = nil
                }
            }
        } else {
            passwordArg = password
            privateKeyArg = includeCustomPrivateKey ? customPrivateKey : ""
            passphraseArg = includeCustomPrivateKey ? passphrase : ""
        }

        let authChanged = selectedCredential != nil
            || passwordArg != nil
            || privateKeyArg != nil
            || passphraseArg != nil
        conn.useDefaultSSHKey = authChanged ? false : (existing?.useDefaultSSHKey ?? false)

        do {
            try store.save(
                conn,
                password: passwordArg,
                privateKeyPEM: privateKeyArg,
                passphrase: passphraseArg
            )
            dismiss()
        } catch {
            saveError = error.localizedDescription
        }
    }
}

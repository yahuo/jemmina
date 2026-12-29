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
    @State private var serverBin: String = ""
    @State private var useDefaultSSHKey: Bool = true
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

                if kind == .omarchy {
                    Section("Omarchy (SSH)") {
                        Toggle("Use App Default Ed25519 Key", isOn: $useDefaultSSHKey)
                        if !useDefaultSSHKey {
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
        kind == .mac ? "Required" : "Optional"
    }

    private var parsedPort: Int? {
        Connection.parsePortInput(portText)
    }

    private var hasInvalidPort: Bool {
        parsedPort == nil
    }

    private var canSave: Bool {
        let h = host.trimmingCharacters(in: .whitespacesAndNewlines)
        let u = username.trimmingCharacters(in: .whitespacesAndNewlines)
        return !h.isEmpty && !u.isEmpty && parsedPort != nil
    }

    private func loadInitial() {
        guard !didLoadInitial else { return }
        didLoadInitial = true
        guard let existing else { return }
        name = existing.name
        kind = existing.kind
        host = existing.host
        portText = Connection.validPortRange.contains(existing.port) ? String(existing.port) : ""
        username = existing.username
        serverBin = existing.serverBin
        useDefaultSSHKey = existing.useDefaultSSHKey
        trustedFingerprint = existing.trustedHostKeyFingerprint
        trustedKeyType = existing.trustedHostKeyType
        do {
            let creds = try store.loadStoredCredentials(for: existing.id)
            password = creds.password
            customPrivateKey = creds.privateKeyPEM
            passphrase = creds.passphrase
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
        let trimmedUser = username.trimmingCharacters(in: .whitespacesAndNewlines)
        guard let validPort = parsedPort else {
            saveError = "Port must be between 1 and 65535."
            return
        }
        var conn = existing ?? Connection(
            name: "",
            kind: kind,
            host: trimmedHost,
            port: validPort,
            username: trimmedUser
        )
        conn.name = name.trimmingCharacters(in: .whitespacesAndNewlines)
        conn.kind = kind
        conn.host = trimmedHost
        conn.port = validPort
        conn.username = trimmedUser
        conn.serverBin = serverBin.trimmingCharacters(in: .whitespacesAndNewlines)
        conn.useDefaultSSHKey = useDefaultSSHKey
        conn.trustedHostKeyFingerprint = trustedFingerprint
        conn.trustedHostKeyType = trustedKeyType

        let passwordArg: String?
        let privateKeyArg: String?
        let passphraseArg: String?
        if let existing {
            if credentialsLoaded {
                passwordArg = password == initialPassword ? nil : password
                if useDefaultSSHKey {
                    privateKeyArg = existing.useDefaultSSHKey && initialCustomPrivateKey.isEmpty ? nil : ""
                    passphraseArg = existing.useDefaultSSHKey && initialPassphrase.isEmpty ? nil : ""
                } else {
                    privateKeyArg = customPrivateKey == initialCustomPrivateKey ? nil : customPrivateKey
                    passphraseArg = passphrase == initialPassphrase ? nil : passphrase
                }
            } else {
                // Only write fields the user explicitly entered so unread Keychain
                // credentials are never silently wiped.
                passwordArg = password.isEmpty ? nil : password
                if useDefaultSSHKey {
                    privateKeyArg = existing.useDefaultSSHKey ? nil : ""
                    passphraseArg = existing.useDefaultSSHKey ? nil : ""
                } else {
                    privateKeyArg = customPrivateKey.isEmpty ? nil : customPrivateKey
                    passphraseArg = passphrase.isEmpty ? nil : passphrase
                }
            }
        } else {
            passwordArg = password
            privateKeyArg = useDefaultSSHKey ? "" : customPrivateKey
            passphraseArg = useDefaultSSHKey ? "" : passphrase
        }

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

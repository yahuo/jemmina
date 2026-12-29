import SwiftUI
import UIKit

struct CredentialsSheetView: View {
    @ObservedObject var store: ConnectionStore
    @Environment(\.dismiss) private var dismiss

    @State private var creatingCredential = false
    @State private var editingCredential: SavedCredential?
    @State private var pendingDeleteCredential: SavedCredential?
    @State private var errorMessage: String?

    var body: some View {
        NavigationStack {
            Form {
                Section {
                    if store.credentials.isEmpty {
                        Text("Save a username and password (or SSH key) once to reuse across Mac, Windows, and Omarchy machines.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                    } else {
                        ForEach(store.credentials) { cred in
                            Button {
                                editingCredential = cred
                            } label: {
                                HStack(spacing: 12) {
                                    VStack(alignment: .leading, spacing: 2) {
                                        Text(cred.title)
                                            .foregroundStyle(.primary)
                                            .lineLimit(1)
                                        let detail = subtitle(for: cred)
                                        if !detail.isEmpty {
                                            Text(detail)
                                                .font(.caption)
                                                .foregroundStyle(.secondary)
                                                .lineLimit(1)
                                        }
                                    }
                                    Spacer()
                                    if store.hasSavedPrivateKey(for: cred) {
                                        Image(systemName: "key.fill")
                                            .font(.caption)
                                            .foregroundStyle(.secondary)
                                    }
                                    Image(systemName: "chevron.right")
                                        .font(.caption.weight(.semibold))
                                        .foregroundStyle(.tertiary)
                                }
                                .contentShape(Rectangle())
                            }
                            .buttonStyle(.plain)
                            .swipeActions(edge: .trailing, allowsFullSwipe: false) {
                                Button(role: .destructive) {
                                    requestDelete(cred)
                                } label: {
                                    Label("Delete", systemImage: "trash")
                                }
                            }
                        }
                    }

                    Button {
                        creatingCredential = true
                    } label: {
                        Label("Add Credential", systemImage: "plus")
                    }
                }

                if let errorMessage {
                    Section {
                        Text(errorMessage)
                            .foregroundStyle(.red)
                    }
                }
            }
            .scrollDismissesKeyboard(.interactively)
            .navigationTitle("Credentials")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
            .sheet(isPresented: $creatingCredential) {
                CredentialEditorView(store: store, existing: nil)
            }
            .sheet(item: $editingCredential) { cred in
                CredentialEditorView(store: store, existing: cred)
            }
            .alert(
                "Delete Credential?",
                isPresented: Binding(
                    get: { pendingDeleteCredential != nil },
                    set: { if !$0 { pendingDeleteCredential = nil } }
                ),
                presenting: pendingDeleteCredential
            ) { cred in
                Button("Delete", role: .destructive) {
                    performDelete(cred)
                    pendingDeleteCredential = nil
                }
                Button("Cancel", role: .cancel) {
                    pendingDeleteCredential = nil
                }
            } message: { cred in
                let names = store.connectionsUsing(cred.id).map(\.title).joined(separator: ", ")
                Text("Used by \(names). Deleting removes this saved credential from those machines.")
            }
        }
    }

    private func subtitle(for cred: SavedCredential) -> String {
        var parts: [String] = []
        if cred.title != cred.username {
            parts.append(cred.username)
        }
        let count = store.connectionsUsing(cred.id).count
        if count > 0 {
            parts.append(count == 1 ? "1 machine" : "\(count) machines")
        }
        return parts.joined(separator: " · ")
    }

    private func requestDelete(_ cred: SavedCredential) {
        if store.connectionsUsing(cred.id).isEmpty {
            performDelete(cred)
        } else {
            pendingDeleteCredential = cred
        }
    }

    private func performDelete(_ cred: SavedCredential) {
        do {
            try store.deleteCredential(cred)
            errorMessage = nil
        } catch {
            errorMessage = error.localizedDescription
        }
    }
}

struct CredentialEditorView: View {
    @ObservedObject var store: ConnectionStore
    let existing: SavedCredential?
    @Environment(\.dismiss) private var dismiss

    @State private var name: String = ""
    @State private var username: String = ""
    @State private var password: String = ""
    @State private var showPassword: Bool = false
    @State private var includePrivateKey: Bool = false
    @State private var privateKeyPEM: String = ""
    @State private var passphrase: String = ""
    @State private var generatedPublicKey: String?
    @State private var keyMatchingPublicKey: String = ""
    @State private var copiedPublicKey: Bool = false

    @State private var didLoadInitial: Bool = false
    @State private var secretsLoaded: Bool = true
    @State private var initialPassword: String = ""
    @State private var initialPrivateKeyPEM: String = ""
    @State private var initialPassphrase: String = ""
    @State private var saveError: String?

    var body: some View {
        NavigationStack {
            Form {
                Section("Account") {
                    LabeledContent("Name") {
                        TextField("Optional", text: $name)
                            .multilineTextAlignment(.trailing)
                            .textInputAutocapitalization(.words)
                    }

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
                                    TextField(requiresPassword ? "Required" : "Optional", text: $password)
                                        .textInputAutocapitalization(.never)
                                        .autocorrectionDisabled()
                                } else {
                                    SecureField(requiresPassword ? "Required" : "Optional", text: $password)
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

                    if missingRequiredPassword {
                        Text("Required while this credential is used by a Mac or Windows machine.")
                            .font(.footnote)
                            .foregroundStyle(.red)
                    }
                }

                Section("SSH Private Key") {
                    Toggle("Include SSH Private Key", isOn: $includePrivateKey)
                    if includePrivateKey {
                        Button(privateKeyPEM.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty ? "Generate Ed25519 Key" : "Regenerate Ed25519 Key") {
                            generateKeyPair()
                        }

                        if let pub = activeSSHPublicKey {
                            Text(pub)
                                .font(.system(.caption, design: .monospaced))
                                .textSelection(.enabled)
                            Button {
                                UIPasteboard.general.string = pub
                                copiedPublicKey = true
                            } label: {
                                Label(
                                    copiedPublicKey ? "Copied to Clipboard" : "Copy Public Key",
                                    systemImage: copiedPublicKey ? "checkmark" : "doc.on.doc"
                                )
                            }
                        }

                        TextEditor(text: $privateKeyPEM)
                            .font(.system(.footnote, design: .monospaced))
                            .frame(minHeight: 120)
                            .autocorrectionDisabled()
                            .textInputAutocapitalization(.never)
                            .onChange(of: privateKeyPEM) { _, _ in
                                copiedPublicKey = false
                            }

                        LabeledContent("Passphrase") {
                            SecureField("Optional", text: $passphrase)
                                .multilineTextAlignment(.trailing)
                        }
                    }

                    if missingAnyAuthMethod && !missingRequiredPassword {
                        Text("Enter a password or include an SSH private key.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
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
            .navigationTitle(existing == nil ? "New Credential" : "Edit Credential")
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

    private var activeSSHPublicKey: String? {
        guard includePrivateKey,
              let pub = generatedPublicKey,
              !pub.isEmpty,
              privateKeyPEM == keyMatchingPublicKey
        else { return nil }
        return pub
    }

    private var requiresPassword: Bool {
        guard let existing else { return false }
        return store.connectionsUsing(existing.id).contains(where: { $0.kind == .mac || $0.kind == .windows })
    }

    private var missingRequiredPassword: Bool {
        requiresPassword && secretsLoaded && password.isEmpty
    }

    private var hasPrivateKeyInput: Bool {
        includePrivateKey && !privateKeyPEM.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
    }

    private var missingAnyAuthMethod: Bool {
        secretsLoaded && password.isEmpty && !hasPrivateKeyInput
    }

    private var canSave: Bool {
        !username.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
            && !missingRequiredPassword
            && !missingAnyAuthMethod
    }

    private func generateKeyPair() {
        let comment = name.trimmingCharacters(in: .whitespacesAndNewlines)
        do {
            let pair = try ConnectionStore.generateEd25519KeyPair(
                comment: comment.isEmpty ? "jemmina-ios" : comment
            )
            keyMatchingPublicKey = pair.privateKeyPEM
            generatedPublicKey = pair.publicKeyLine
            privateKeyPEM = pair.privateKeyPEM
            passphrase = ""
            copiedPublicKey = false
            saveError = nil
        } catch {
            saveError = error.localizedDescription
        }
    }

    private func loadInitial() {
        guard !didLoadInitial else { return }
        didLoadInitial = true
        guard let existing else { return }
        name = existing.name
        username = existing.username
        generatedPublicKey = existing.sshPublicKey
        do {
            let secrets = try store.loadSavedCredentialSecrets(for: existing)
            if existing.sshPublicKey != nil {
                keyMatchingPublicKey = secrets.privateKeyPEM
            }
            password = secrets.password
            privateKeyPEM = secrets.privateKeyPEM
            passphrase = secrets.passphrase
            includePrivateKey = !secrets.privateKeyPEM.isEmpty
            initialPassword = secrets.password
            initialPrivateKeyPEM = secrets.privateKeyPEM
            initialPassphrase = secrets.passphrase
            secretsLoaded = true
        } catch {
            secretsLoaded = false
            saveError = "Could not load saved secrets from Keychain: \(error.localizedDescription)"
        }
    }

    private func saveAndDismiss() {
        let trimmedName = name.trimmingCharacters(in: .whitespacesAndNewlines)
        let trimmedUser = username.trimmingCharacters(in: .whitespacesAndNewlines)
        var cred = existing ?? SavedCredential(name: trimmedName, username: trimmedUser)
        cred.name = trimmedName
        cred.username = trimmedUser

        let passwordArg: String?
        let privateKeyArg: String?
        let passphraseArg: String?
        if existing != nil {
            if secretsLoaded {
                passwordArg = password == initialPassword ? nil : password
                if includePrivateKey {
                    privateKeyArg = privateKeyPEM == initialPrivateKeyPEM ? nil : privateKeyPEM
                    passphraseArg = passphrase == initialPassphrase ? nil : passphrase
                    cred.sshPublicKey = activeSSHPublicKey
                } else {
                    privateKeyArg = initialPrivateKeyPEM.isEmpty ? nil : ""
                    passphraseArg = initialPassphrase.isEmpty ? nil : ""
                    cred.sshPublicKey = nil
                }
            } else {
                passwordArg = password.isEmpty ? nil : password
                if includePrivateKey {
                    privateKeyArg = privateKeyPEM.isEmpty ? nil : privateKeyPEM
                    passphraseArg = passphrase.isEmpty ? nil : passphrase
                    if privateKeyArg != nil {
                        cred.sshPublicKey = activeSSHPublicKey
                    }
                } else {
                    privateKeyArg = nil
                    passphraseArg = nil
                }
            }
        } else {
            passwordArg = password
            privateKeyArg = includePrivateKey ? privateKeyPEM : ""
            passphraseArg = includePrivateKey ? passphrase : ""
            cred.sshPublicKey = activeSSHPublicKey
        }

        do {
            try store.saveCredential(
                cred,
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

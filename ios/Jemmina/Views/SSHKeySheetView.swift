import SwiftUI
import UIKit

struct SSHKeySheetView: View {
    @ObservedObject var store: ConnectionStore
    @Environment(\.dismiss) private var dismiss

    @State private var copied = false
    @State private var errorMessage: String?
    @State private var showImport = false
    @State private var importPEM = ""
    @State private var importPassphrase = ""

    var body: some View {
        NavigationStack {
            Form {
                Section("App Default SSH Key (Omarchy)") {
                    if let pub = store.defaultSSHPublicKey, !pub.isEmpty {
                        Text(pub)
                            .font(.system(.caption, design: .monospaced))
                            .textSelection(.enabled)
                        Button {
                            UIPasteboard.general.string = pub
                            copied = true
                        } label: {
                            Label(copied ? "Copied to Clipboard" : "Copy Public Key", systemImage: copied ? "checkmark" : "doc.on.doc")
                        }
                    } else if store.hasDefaultPrivateKey {
                        Text("A custom private key is stored in Keychain.")
                            .foregroundStyle(.secondary)
                    } else {
                        Text("No default SSH key yet. Generate an Ed25519 key pair and add its public key to ~/.ssh/authorized_keys on your Omarchy machine.")
                            .font(.footnote)
                            .foregroundStyle(.secondary)
                    }

                    Button(store.hasDefaultPrivateKey ? "Regenerate Ed25519 Key" : "Generate Ed25519 Key") {
                        do {
                            try store.generateDefaultEd25519Key()
                            copied = false
                            errorMessage = nil
                        } catch {
                            errorMessage = error.localizedDescription
                        }
                    }

                    Button("Import Existing Private Key (PEM)") {
                        showImport.toggle()
                    }
                }

                if showImport {
                    Section("Paste OpenSSH / PKCS#8 Private Key") {
                        TextEditor(text: $importPEM)
                            .font(.system(.footnote, design: .monospaced))
                            .frame(minHeight: 140)
                            .autocorrectionDisabled()
                            .textInputAutocapitalization(.never)
                        SecureField("Key Passphrase (optional)", text: $importPassphrase)
                        Button("Save Imported Key") {
                            let trimmed = importPEM.trimmingCharacters(in: .whitespacesAndNewlines)
                            guard !trimmed.isEmpty else { return }
                            do {
                                try store.importDefaultPrivateKey(
                                    privatePEM: trimmed,
                                    passphrase: importPassphrase,
                                    publicKeyLine: nil
                                )
                                importPEM = ""
                                importPassphrase = ""
                                errorMessage = nil
                                showImport = false
                            } catch {
                                errorMessage = error.localizedDescription
                            }
                        }
                        .disabled(importPEM.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty)
                    }
                }

                if let errorMessage {
                    Section {
                        Text(errorMessage)
                            .foregroundStyle(.red)
                    }
                }
            }
            .navigationTitle("SSH Key")
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .confirmationAction) {
                    Button("Done") { dismiss() }
                }
            }
        }
    }
}

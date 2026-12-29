import SwiftUI

struct ConnectionListView: View {
    @ObservedObject var store: ConnectionStore
    @State private var editingConnection: Connection?
    @State private var creatingNew = false
    @State private var showingCredentialsSheet = false
    @State private var activeConnection: Connection?

    var body: some View {
        NavigationStack {
            Group {
                if store.connections.isEmpty {
                    ContentUnavailableView {
                        Label("No Machines Yet", systemImage: "display")
                    } actions: {
                        Button("Add Machine") {
                            creatingNew = true
                        }
                        .buttonStyle(.borderedProminent)
                    }
                } else {
                    List {
                        ForEach(store.connections) { conn in
                            HStack(spacing: 12) {
                                Button {
                                    activeConnection = conn
                                } label: {
                                    HStack(spacing: 12) {
                                        machineLogo(for: conn.kind)

                                        Text(conn.title)
                                            .font(.headline)
                                            .foregroundStyle(.primary)
                                            .lineLimit(1)

                                        Spacer(minLength: 8)
                                    }
                                    .padding(.vertical, 3)
                                    .contentShape(Rectangle())
                                }
                                .buttonStyle(.plain)

                                Menu {
                                    Button {
                                        activeConnection = conn
                                    } label: {
                                        Label("Connect", systemImage: "play.fill")
                                    }
                                    Button {
                                        editingConnection = conn
                                    } label: {
                                        Label("Edit", systemImage: "pencil")
                                    }
                                    Divider()
                                    Button(role: .destructive) {
                                        store.delete(conn)
                                    } label: {
                                        Label("Delete", systemImage: "trash")
                                    }
                                } label: {
                                    Image(systemName: "ellipsis")
                                        .font(.body.weight(.medium))
                                        .foregroundStyle(.secondary)
                                        .frame(width: 32, height: 32)
                                        .contentShape(Rectangle())
                                }
                                .buttonStyle(.borderless)
                                .tint(.secondary)
                                .accessibilityLabel("More actions for \(conn.title)")
                            }
                            .swipeActions(edge: .trailing, allowsFullSwipe: false) {
                                Button(role: .destructive) {
                                    store.delete(conn)
                                } label: {
                                    Label("Delete", systemImage: "trash")
                                }
                                Button {
                                    editingConnection = conn
                                } label: {
                                    Label("Edit", systemImage: "pencil")
                                }
                                .tint(.blue)
                            }
                            .contextMenu {
                                Button {
                                    activeConnection = conn
                                } label: {
                                    Label("Connect", systemImage: "play.fill")
                                }
                                Button {
                                    editingConnection = conn
                                } label: {
                                    Label("Edit", systemImage: "pencil")
                                }
                                Button(role: .destructive) {
                                    store.delete(conn)
                                } label: {
                                    Label("Delete", systemImage: "trash")
                                }
                            }
                        }
                    }
                    .listStyle(.insetGrouped)
                    .contentMargins(.top, 8, for: .scrollContent)
                }
            }
            .navigationBarTitleDisplayMode(.inline)
            .toolbar {
                ToolbarItem(placement: .topBarLeading) {
                    Button {
                        showingCredentialsSheet = true
                    } label: {
                        Label("Credentials", systemImage: "key")
                    }
                }
                ToolbarItem(placement: .topBarTrailing) {
                    Button {
                        creatingNew = true
                    } label: {
                        Label("Add", systemImage: "plus")
                    }
                }
            }
            .sheet(isPresented: $creatingNew) {
                ConnectionEditorView(store: store, existing: nil)
            }
            .sheet(item: $editingConnection) { conn in
                ConnectionEditorView(store: store, existing: conn)
            }
            .sheet(isPresented: $showingCredentialsSheet) {
                CredentialsSheetView(store: store)
            }
            .fullScreenCover(item: $activeConnection) { conn in
                SessionView(store: store, connectionID: conn.id) {
                    activeConnection = nil
                }
            }
        }
    }

    @ViewBuilder
    private func machineLogo(for kind: ConnectionKind) -> some View {
        switch kind {
        case .mac:
            Image(systemName: "apple.logo")
                .font(.system(size: 17, weight: .medium))
                .foregroundStyle(.primary)
                .frame(width: 36, height: 36)
                .background(
                    Color.primary.opacity(0.1),
                    in: RoundedRectangle(cornerRadius: 9, style: .continuous)
                )
        case .windows:
            Image(systemName: "square.grid.2x2.fill")
                .font(.system(size: 16, weight: .medium))
                .foregroundStyle(Color.blue)
                .frame(width: 36, height: 36)
                .background(
                    Color.blue.opacity(0.14),
                    in: RoundedRectangle(cornerRadius: 9, style: .continuous)
                )
        case .omarchy:
            Image("OmarchyLogo")
                .resizable()
                .scaledToFit()
                .frame(width: 19, height: 19)
                .foregroundStyle(Color.cyan)
                .frame(width: 36, height: 36)
                .background(
                    Color.cyan.opacity(0.14),
                    in: RoundedRectangle(cornerRadius: 9, style: .continuous)
                )
        }
    }
}

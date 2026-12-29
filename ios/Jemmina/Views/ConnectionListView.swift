import SwiftUI
import UIKit

struct ConnectionListView: View {
    @ObservedObject var store: ConnectionStore
    @State private var editingConnection: Connection?
    @State private var creatingNew = false
    @State private var showingCredentialsSheet = false
    @State private var activeConnection: Connection?

    private let gridColumns = [
        GridItem(.adaptive(minimum: 165, maximum: 280), spacing: 14),
    ]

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
                    ScrollView {
                        LazyVGrid(columns: gridColumns, spacing: 14) {
                            ForEach(store.connections) { conn in
                                ConnectionCardView(
                                    connection: conn,
                                    thumbnail: store.thumbnailImage(for: conn.id),
                                    thumbnailRevision: store.thumbnailRevisions[conn.id] ?? 0,
                                    onConnect: { activeConnection = conn },
                                    onEdit: { editingConnection = conn },
                                    onDelete: { store.delete(conn) }
                                )
                            }
                        }
                        .padding(.horizontal, 16)
                        .padding(.top, 12)
                        .padding(.bottom, 24)
                    }
                    .background(Color(uiColor: .systemGroupedBackground))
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
}

private struct ConnectionCardView: View {
    let connection: Connection
    let thumbnail: UIImage?
    let thumbnailRevision: Int
    let onConnect: () -> Void
    let onEdit: () -> Void
    let onDelete: () -> Void

    private let cornerRadius: CGFloat = 14

    var body: some View {
        let _ = thumbnailRevision
        VStack(spacing: 0) {
            Button(action: onConnect) {
                previewArea
            }
            .buttonStyle(.plain)

            HStack(spacing: 8) {
                Button(action: onConnect) {
                    HStack(spacing: 8) {
                        protocolBadge(for: connection)

                        Text(connection.title)
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(.primary)
                            .lineLimit(1)

                        Spacer(minLength: 4)
                    }
                    .contentShape(Rectangle())
                }
                .buttonStyle(.plain)

                Menu {
                    Button(action: onConnect) {
                        Label("Connect", systemImage: "play.fill")
                    }
                    Button(action: onEdit) {
                        Label("Edit", systemImage: "pencil")
                    }
                    Divider()
                    Button(role: .destructive, action: onDelete) {
                        Label("Delete", systemImage: "trash")
                    }
                } label: {
                    Image(systemName: "ellipsis")
                        .font(.subheadline.weight(.medium))
                        .foregroundStyle(.secondary)
                        .frame(width: 28, height: 28)
                        .contentShape(Rectangle())
                }
                .buttonStyle(.borderless)
                .tint(.secondary)
                .accessibilityLabel("More actions for \(connection.title)")
            }
            .padding(.horizontal, 10)
            .padding(.vertical, 8)
        }
        .background(Color(uiColor: .secondarySystemGroupedBackground))
        .clipShape(RoundedRectangle(cornerRadius: cornerRadius, style: .continuous))
        .overlay(
            RoundedRectangle(cornerRadius: cornerRadius, style: .continuous)
                .strokeBorder(Color.primary.opacity(0.08), lineWidth: 1)
        )
        .shadow(color: Color.black.opacity(0.06), radius: 4, x: 0, y: 2)
        .contextMenu {
            Button(action: onConnect) {
                Label("Connect", systemImage: "play.fill")
            }
            Button(action: onEdit) {
                Label("Edit", systemImage: "pencil")
            }
            Button(role: .destructive, action: onDelete) {
                Label("Delete", systemImage: "trash")
            }
        }
    }

    private var previewArea: some View {
        Color.clear
            .aspectRatio(16 / 10, contentMode: .fit)
            // A tall desktop keeps its top, where the bars and titles are.
            .overlay(alignment: .top) {
                if let thumbnail {
                    Image(uiImage: thumbnail)
                        .resizable()
                        .scaledToFill()
                        // Clipping hides the overflow of a wide desktop but
                        // leaves it tappable, on top of the next card.
                        .allowsHitTesting(false)
                } else {
                    placeholderSurface(for: connection)
                }
            }
            .clipped()
            .contentShape(Rectangle())
            .overlay(alignment: .bottom) {
                Rectangle()
                    .fill(Color.primary.opacity(0.06))
                    .frame(height: 0.5)
            }
    }

    @ViewBuilder
    private func placeholderSurface(for connection: Connection) -> some View {
        switch connection.kind {
        case .mac:
            ZStack {
                Color.primary.opacity(0.06)
                Image(systemName: "apple.logo")
                    .font(.system(size: 32, weight: .medium))
                    .foregroundStyle(.primary.opacity(0.55))
            }
        case .windows:
            ZStack {
                Color.blue.opacity(0.1)
                if connection.runsLinux == true {
                    Image("LinuxLogo")
                        .resizable()
                        .scaledToFit()
                        .frame(width: 38, height: 38)
                        .foregroundStyle(Color.blue.opacity(0.7))
                } else {
                    Image(systemName: "square.grid.2x2.fill")
                        .font(.system(size: 30, weight: .medium))
                        .foregroundStyle(Color.blue.opacity(0.7))
                }
            }
        case .omarchy:
            ZStack {
                Color.cyan.opacity(0.1)
                Image("OmarchyLogo")
                    .resizable()
                    .scaledToFit()
                    .frame(width: 34, height: 34)
                    .foregroundStyle(Color.cyan.opacity(0.8))
            }
        }
    }

    @ViewBuilder
    private func protocolBadge(for connection: Connection) -> some View {
        switch connection.kind {
        case .mac:
            Image(systemName: "apple.logo")
                .font(.system(size: 12, weight: .medium))
                .foregroundStyle(.primary)
                .frame(width: 24, height: 24)
                .background(
                    Color.primary.opacity(0.1),
                    in: RoundedRectangle(cornerRadius: 6, style: .continuous)
                )
        case .windows:
            Group {
                if connection.runsLinux == true {
                    Image("LinuxLogo")
                        .resizable()
                        .scaledToFit()
                        .frame(width: 16, height: 16)
                } else {
                    Image(systemName: "square.grid.2x2.fill")
                        .font(.system(size: 11, weight: .medium))
                }
            }
                .foregroundStyle(Color.blue)
                .frame(width: 24, height: 24)
                .background(
                    Color.blue.opacity(0.14),
                    in: RoundedRectangle(cornerRadius: 6, style: .continuous)
                )
        case .omarchy:
            Image("OmarchyLogo")
                .resizable()
                .scaledToFit()
                .frame(width: 13, height: 13)
                .foregroundStyle(Color.cyan)
                .frame(width: 24, height: 24)
                .background(
                    Color.cyan.opacity(0.14),
                    in: RoundedRectangle(cornerRadius: 6, style: .continuous)
                )
        }
    }
}

import SwiftUI

@main
struct JemminaApp: App {
    @StateObject private var store = ConnectionStore()

    var body: some Scene {
        WindowGroup {
            ConnectionListView(store: store)
                .preferredColorScheme(.dark)
        }
    }
}

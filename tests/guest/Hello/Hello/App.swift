import SwiftUI

@main
struct HelloApp: App {
    var body: some Scene {
        WindowGroup { ContentView() }
    }
}

struct ContentView: View {
    @State private var taps = 0

    var body: some View {
        VStack(spacing: 20) {
            Text("Hello from Quince").font(.title)
            Button("Tapped \(taps) times") { taps += 1 }
        }
    }
}

#Preview { ContentView() }

# Jemmina for iOS

Native iPhone & iPad remote desktop client for:
- **macOS Screen Sharing (High Performance)** via `AppleHPBridge.xcframework`
- **RDP**: Windows, Linux with GNOME Remote Desktop, and other RDP servers (FreeRDP 3, H.264/AVC444 via OpenH264, dynamic display, audio, clipboard) via `RdpBridge.xcframework`
- **Omarchy / Hyprland (`gliff`)** over embedded SSH via `GliffBridge.xcframework`

## Build on macOS

```bash
# 1. Build Go, Rust & FreeRDP 3 XCFrameworks (requires Xcode, Go 1.27+, Rust + iOS targets, CMake, Ninja)
scripts/build-xcframeworks.sh

# 2. Build for iOS Simulator (no signing needed)
xcodebuild -project Jemmina.xcodeproj -scheme Jemmina \
  -destination 'generic/platform=iOS Simulator' \
  CODE_SIGNING_ALLOWED=NO build

# 3. Run unit tests on iOS Simulator
xcodebuild -project Jemmina.xcodeproj -scheme Jemmina \
  -destination 'platform=iOS Simulator,name=iPhone 16' test
```

For device deployment, open `Jemmina.xcodeproj` in Xcode, select your Apple Development Team in Signing & Capabilities, and run on your iPhone or iPad.

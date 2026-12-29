#!/usr/bin/env bash
set -euo pipefail

# Build AppleHPBridge.xcframework (Go) and GliffBridge.xcframework (Rust) for
# iOS arm64 devices and Apple Silicon iOS Simulators. Run on macOS with Xcode.
#
# Usage:
#   scripts/build-xcframeworks.sh [--device-only]
#
# Environment overrides:
#   JEMMINA_DIR   Path to jemmina checkout (default: ..)
#   APPLEHP_DIR   Path to remmina-plugin-applehp checkout (default: ../../remmina-plugin-applehp)
#   OUT_DIR       Output directory for XCFrameworks (default: ./Frameworks)
#   IOS_MIN_VER   Minimum iOS deployment target (default: 17.0)

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "error: build-xcframeworks.sh must be run on macOS with Xcode" >&2
  exit 1
fi

DEVICE_ONLY=0
for arg in "$@"; do
  case "$arg" in
    --device-only) DEVICE_ONLY=1 ;;
    -h|--help)
      sed -n '4,15p' "$0"
      exit 0
      ;;
    *)
      echo "error: unknown option: $arg" >&2
      exit 1
      ;;
  esac
done

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
JEMMINA_DIR="${JEMMINA_DIR:-$ROOT/..}"
APPLEHP_DIR="${APPLEHP_DIR:-$ROOT/../../remmina-plugin-applehp}"
OUT_DIR="${OUT_DIR:-$ROOT/Frameworks}"
BUILD_DIR="${BUILD_DIR:-$ROOT/build/xcframeworks}"
IOS_MIN_VER="${IOS_MIN_VER:-17.0}"

if [[ ! -f "$JEMMINA_DIR/gliff/Cargo.toml" ]]; then
  echo "error: gliff not found at $JEMMINA_DIR/gliff/Cargo.toml" >&2
  exit 1
fi
if [[ ! -f "$APPLEHP_DIR/go/bridge.go" ]]; then
  echo "error: remmina-plugin-applehp not found at $APPLEHP_DIR/go/bridge.go" >&2
  exit 1
fi

require_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    echo "error: required tool '$1' not found in PATH" >&2
    exit 1
  fi
}

require_cmd xcrun
require_cmd xcodebuild
require_cmd go
require_cmd cargo
require_cmd rustup

IOS_SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
IOS_CC="$(xcrun --sdk iphoneos --find clang)"
SIM_SDK="$(xcrun --sdk iphonesimulator --show-sdk-path)"
SIM_CC="$(xcrun --sdk iphonesimulator --find clang)"

mkdir -p "$OUT_DIR" "$BUILD_DIR"

ensure_rust_target() {
  local target="$1"
  if ! rustup target list --installed | grep -qx "$target"; then
    echo "==> Installing Rust target $target"
    rustup target add "$target"
  fi
}

# Rewrites the Mach-O LC_BUILD_VERSION platform tag inside a Go c-archive for
# the iOS simulator slice if Go emitted platform=ios instead of iossimulator.
fix_go_simulator_archive() {
  local archive="$1"
  local tmpdir="$2"
  rm -rf "$tmpdir"
  mkdir -p "$tmpdir"
  (
    cd "$tmpdir"
    ar x "$archive"
    local changed=0
    for obj in *.o; do
      [[ -f "$obj" ]] || continue
      if otool -l "$obj" | grep -q "platform 2$"; then
        vtool -set-build-version iossim "$IOS_MIN_VER" "$IOS_MIN_VER" -replace -output "$obj.sim" "$obj"
        mv "$obj.sim" "$obj"
        changed=1
      fi
    done
    if [[ "$changed" -eq 1 ]]; then
      rm -f "$archive"
      ar rcs "$archive" *.o
    fi
  )
}

build_gliff() {
  echo "==> Building GliffBridge.xcframework"
  ensure_rust_target aarch64-apple-ios
  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    ensure_rust_target aarch64-apple-ios-sim
  fi

  local cargo_target="$BUILD_DIR/gliff-target"
  local manifest="$JEMMINA_DIR/gliff/Cargo.toml"

  IPHONEOS_DEPLOYMENT_TARGET="$IOS_MIN_VER" \
  CARGO_TARGET_DIR="$cargo_target" \
    cargo build --release --manifest-path "$manifest" \
      --target aarch64-apple-ios \
      --no-default-features --features embedded-ssh --locked

  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    IPHONEOS_DEPLOYMENT_TARGET="$IOS_MIN_VER" \
    CARGO_TARGET_DIR="$cargo_target" \
      cargo build --release --manifest-path "$manifest" \
        --target aarch64-apple-ios-sim \
        --no-default-features --features embedded-ssh --locked
  fi

  local headers="$BUILD_DIR/gliff-headers"
  rm -rf "$headers"
  mkdir -p "$headers/GliffBridge"
  cp "$JEMMINA_DIR/gliff/include/gliff_bridge.h" "$headers/GliffBridge/"
  cat >"$headers/GliffBridge/module.modulemap" <<'EOF'
module GliffBridge {
    header "gliff_bridge.h"
    export *
}
EOF

  local out="$OUT_DIR/GliffBridge.xcframework"
  rm -rf "$out"
  local args=(
    -create-xcframework
    -library "$cargo_target/aarch64-apple-ios/release/libgliff_bridge.a"
    -headers "$headers"
  )
  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    args+=(
      -library "$cargo_target/aarch64-apple-ios-sim/release/libgliff_bridge.a"
      -headers "$headers"
    )
  fi
  args+=(-output "$out")
  xcodebuild "${args[@]}"
}

build_applehp() {
  echo "==> Building AppleHPBridge.xcframework"
  local ios_dir="$BUILD_DIR/applehp-ios"
  local sim_dir="$BUILD_DIR/applehp-sim"
  rm -rf "$ios_dir" "$sim_dir"
  mkdir -p "$ios_dir" "$sim_dir"

  local ios_flags="-target arm64-apple-ios${IOS_MIN_VER} -isysroot ${IOS_SDK}"
  (
    cd "$APPLEHP_DIR/go"
    GOOS=ios GOARCH=arm64 CGO_ENABLED=1 \
      CC="$IOS_CC" \
      CGO_CFLAGS="$ios_flags" \
      CGO_LDFLAGS="$ios_flags" \
      go build -buildmode=c-archive -o "$ios_dir/libapplehp_bridge.a" .
  )

  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    local sim_flags="-target arm64-apple-ios${IOS_MIN_VER}-simulator -isysroot ${SIM_SDK}"
    (
      cd "$APPLEHP_DIR/go"
      GOOS=ios GOARCH=arm64 CGO_ENABLED=1 \
        CC="$SIM_CC" \
        CGO_CFLAGS="$sim_flags" \
        CGO_LDFLAGS="$sim_flags" \
        go build -buildmode=c-archive -o "$sim_dir/libapplehp_bridge.a" .
    )
    fix_go_simulator_archive "$sim_dir/libapplehp_bridge.a" "$BUILD_DIR/applehp-sim-repack"
  fi

  local headers="$BUILD_DIR/applehp-headers"
  rm -rf "$headers"
  mkdir -p "$headers/AppleHPBridge"
  cp "$APPLEHP_DIR/go/bridge_types.h" "$headers/AppleHPBridge/"
  cp "$ios_dir/libapplehp_bridge.h" "$headers/AppleHPBridge/"
  cat >"$headers/AppleHPBridge/module.modulemap" <<'EOF'
module AppleHPBridge {
    header "bridge_types.h"
    header "libapplehp_bridge.h"
    export *
}
EOF

  local out="$OUT_DIR/AppleHPBridge.xcframework"
  rm -rf "$out"
  local args=(
    -create-xcframework
    -library "$ios_dir/libapplehp_bridge.a"
    -headers "$headers"
  )
  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    args+=(
      -library "$sim_dir/libapplehp_bridge.a"
      -headers "$headers"
    )
  fi
  args+=(-output "$out")
  xcodebuild "${args[@]}"
}

build_gliff
build_applehp

echo "==> Done: $OUT_DIR/GliffBridge.xcframework and $OUT_DIR/AppleHPBridge.xcframework"

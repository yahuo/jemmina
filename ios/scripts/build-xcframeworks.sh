#!/usr/bin/env bash
set -euo pipefail

# Build AppleHPBridge.xcframework (Go), GliffBridge.xcframework (Rust), and
# RdpBridge.xcframework (FreeRDP 3 + OpenH264 + OpenSSL 3) for iOS arm64 devices
# and Apple Silicon iOS Simulators. Run on macOS with Xcode.
#
# Usage:
#   scripts/build-xcframeworks.sh [--device-only] [--only gliff|applehp|rdp]
#
# Environment overrides:
#   JEMMINA_DIR   Path to jemmina checkout (default: ..)
#   APPLEHP_DIR   Path to remmina-plugin-applehp checkout (default: ../../remmina-plugin-applehp)
#   OUT_DIR       Output directory for XCFrameworks (default: ./Frameworks)
#   BUILD_DIR     Working/cache directory (default: ./build/xcframeworks)
#   IOS_MIN_VER   Minimum iOS deployment target (default: 17.0)

if [[ "$(uname -s)" != "Darwin" ]]; then
  echo "error: build-xcframeworks.sh must be run on macOS with Xcode" >&2
  exit 1
fi

DEVICE_ONLY=0
ONLY=""
while [[ $# -gt 0 ]]; do
  case "$1" in
    --device-only) DEVICE_ONLY=1; shift ;;
    --only)
      ONLY="${2:-}"
      if [[ "$ONLY" != "gliff" && "$ONLY" != "applehp" && "$ONLY" != "rdp" ]]; then
        echo "error: --only must be one of gliff, applehp, rdp" >&2
        exit 1
      fi
      shift 2
      ;;
    -h|--help)
      sed -n '4,16p' "$0"
      exit 0
      ;;
    *)
      echo "error: unknown option: $1" >&2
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
JOBS="$(sysctl -n hw.ncpu 2>/dev/null || echo 8)"

FREERDP_TAG="${FREERDP_TAG:-3.24.0}"
OPENH264_TAG="${OPENH264_TAG:-v2.6.0}"
OPENSSL_TAG="${OPENSSL_TAG:-openssl-3.6.1}"

require_cmd() {
  if ! command -v "$1" >/dev/null 2>&1; then
    echo "error: required tool '$1' not found in PATH" >&2
    exit 1
  fi
}

require_cmd xcrun
require_cmd xcodebuild

IOS_SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
IOS_CC="$(xcrun --sdk iphoneos --find clang)"
IOS_CXX="$(xcrun --sdk iphoneos --find clang++)"
SIM_SDK="$(xcrun --sdk iphonesimulator --show-sdk-path)"
SIM_CC="$(xcrun --sdk iphonesimulator --find clang)"
SIM_CXX="$(xcrun --sdk iphonesimulator --find clang++)"
LIBTOOL_BIN="$(xcrun --find libtool)"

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
  require_cmd cargo
  require_cmd rustup
  if [[ ! -f "$JEMMINA_DIR/gliff/Cargo.toml" ]]; then
    echo "error: gliff not found at $JEMMINA_DIR/gliff/Cargo.toml" >&2
    exit 1
  fi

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
  require_cmd go
  if [[ ! -f "$APPLEHP_DIR/go/bridge.go" ]]; then
    echo "error: remmina-plugin-applehp not found at $APPLEHP_DIR/go/bridge.go" >&2
    exit 1
  fi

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

clone_tag_if_missing() {
  local repo="$1"
  local tag="$2"
  local dest="$3"
  if [[ -f "$dest/.jemmina-tag" && "$(cat "$dest/.jemmina-tag")" == "$tag" ]]; then
    return 0
  fi
  rm -rf "$dest"
  echo "==> Cloning $repo ($tag)"
  git clone --depth 1 --branch "$tag" "$repo" "$dest"
  echo "$tag" >"$dest/.jemmina-tag"
}

build_openssl_slice() {
  local slice="$1" # ios | sim
  local src="$2"
  local prefix="$3"
  if [[ -f "$prefix/lib/libssl.a" && -f "$prefix/lib/libcrypto.a" ]]; then
    return 0
  fi

  echo "==> Building OpenSSL ($OPENSSL_TAG) for $slice"
  local work="$BUILD_DIR/rdp-work/openssl-$slice"
  rm -rf "$work" "$prefix"
  mkdir -p "$work" "$prefix"

  local target_name sdk_path target_flag
  if [[ "$slice" == "ios" ]]; then
    target_name="ios64-xcrun"
    sdk_path="$IOS_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}"
  else
    target_name="iossimulator-arm64-xcrun"
    sdk_path="$SIM_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}-simulator"
  fi

  (
    cd "$work"
    CC="$(xcrun --find clang)" \
    CFLAGS="-arch arm64 ${target_flag} -isysroot ${sdk_path} -O2" \
      "$src/Configure" "$target_name" \
      no-shared no-tests no-apps no-docs no-ui-console no-engine no-dso no-async \
      --prefix="$prefix" \
      --openssldir="$prefix/ssl"
    make -j"$JOBS" build_libs
    make install_dev
  )
}

build_openh264_slice() {
  local slice="$1" # ios | sim
  local src="$2"
  local prefix="$3"
  if [[ -f "$prefix/lib/libopenh264.a" && -f "$prefix/include/wels/codec_api.h" ]]; then
    return 0
  fi

  echo "==> Building OpenH264 ($OPENH264_TAG) for $slice"
  local work="$BUILD_DIR/rdp-work/openh264-$slice"
  rm -rf "$work" "$prefix"
  cp -R "$src" "$work"
  mkdir -p "$prefix"

  local sdk_path target_flag cc_bin cxx_bin
  if [[ "$slice" == "ios" ]]; then
    sdk_path="$IOS_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}"
    cc_bin="$IOS_CC"
    cxx_bin="$IOS_CXX"
  else
    sdk_path="$SIM_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}-simulator"
    cc_bin="$SIM_CC"
    cxx_bin="$SIM_CXX"
  fi

  local common_flags="-arch arm64 ${target_flag} -isysroot ${sdk_path} -O2"
  (
    cd "$work"
    make -j"$JOBS" \
      OS=ios \
      ARCH=arm64 \
      SDK_MIN="$IOS_MIN_VER" \
      CC="$cc_bin" \
      CXX="$cxx_bin" \
      CFLAGS_OPT="$common_flags" \
      LDFLAGS="$common_flags" \
      HAVE_AVX2=No \
      PREFIX="$prefix" \
      install-static
  )
}

build_freerdp_slice() {
  local slice="$1" # ios | sim
  local src="$2"
  local openssl_prefix="$3"
  local openh264_prefix="$4"
  local prefix="$5"
  # The stamp marks a prefix built with the RDPEI (multi-touch) channel; older caches lack it and are rebuilt.
  local stamp="$prefix/.with-rdpei"
  if [[ -f "$stamp" && -f "$prefix/lib/libfreerdp3.a" && -f "$prefix/lib/libfreerdp-client3.a" && -f "$prefix/lib/libwinpr3.a" ]]; then
    return 0
  fi

  echo "==> Building FreeRDP ($FREERDP_TAG) for $slice"
  local build_sub="$BUILD_DIR/rdp-work/freerdp-$slice"
  rm -rf "$build_sub" "$prefix"

  local platform_arg
  if [[ "$slice" == "ios" ]]; then
    platform_arg="OS64"
  else
    platform_arg="SIMULATORARM64"
  fi

  cmake -S "$src" -B "$build_sub" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$src/cmake/ios.toolchain.cmake" \
    -DPLATFORM="$platform_arg" \
    -DDEPLOYMENT_TARGET="$IOS_MIN_VER" \
    -DENABLE_BITCODE=OFF \
    -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=OFF \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DBUILD_SHARED_LIBS=OFF \
    -DBUILD_TESTING=OFF \
    -DWITH_CLIENT=ON \
    -DWITH_CLIENT_COMMON=ON \
    -DWITH_CLIENT_CHANNELS=ON \
    -DWITH_CLIENT_IOS=OFF \
    -DWITH_CLIENT_SDL=OFF \
    -DWITH_CLIENT_MAC=OFF \
    -DWITH_SERVER=OFF \
    -DWITH_SHADOW=OFF \
    -DWITH_PROXY=OFF \
    -DWITH_SAMPLE=OFF \
    -DWITH_MANPAGES=OFF \
    -DWITH_WAYLAND=OFF \
    -DWITH_X11=OFF \
    -DWITH_CUPS=OFF \
    -DWITH_PCSC=OFF \
    -DWITH_PKCS11=OFF \
    -DWITH_GSSAPI=OFF \
    -DWITH_KRB5=OFF \
    -DWITH_FUSE=OFF \
    -DWITH_CAIRO=OFF \
    -DWITH_SWSCALE=OFF \
    -DWITH_FFMPEG=OFF \
    -DWITH_DSP_FFMPEG=OFF \
    -DWITH_VIDEO_FFMPEG=OFF \
    -DWITH_PULSE=OFF \
    -DWITH_ALSA=OFF \
    -DWITH_OSS=OFF \
    -DWITH_MACAUDIO=OFF \
    -DWITH_IOSAUDIO=OFF \
    -DWITH_JPEG=OFF \
    -DWITH_WEBP=OFF \
    -DWITH_URIPARSER=OFF \
    -DWITH_JSON_DISABLED=ON \
    -DWITH_AAD=OFF \
    -DWITH_LIBSYSTEMD=OFF \
    -DWITH_VERBOSE_WINPR_ASSERT=OFF \
    -DWITH_UNICODE_BUILTIN=ON \
    -DWITH_INTERNAL_RC4=ON \
    -DWITH_INTERNAL_MD4=ON \
    -DWITH_INTERNAL_MD5=ON \
    -DWITH_OPENH264=ON \
    -DWITH_OPENH264_LOADING=OFF \
    -DOPENH264_INCLUDE_DIR="$openh264_prefix/include" \
    -DOPENH264_LIBRARY="$openh264_prefix/lib/libopenh264.a" \
    -DOPENSSL_ROOT_DIR="$openssl_prefix" \
    -DOPENSSL_INCLUDE_DIR="$openssl_prefix/include" \
    -DOPENSSL_CRYPTO_LIBRARY="$openssl_prefix/lib/libcrypto.a" \
    -DOPENSSL_SSL_LIBRARY="$openssl_prefix/lib/libssl.a" \
    -DCHANNEL_CLIPRDR=ON \
    -DCHANNEL_CLIPRDR_CLIENT=ON \
    -DCHANNEL_DISP=ON \
    -DCHANNEL_DISP_CLIENT=ON \
    -DCHANNEL_DRDYNVC=ON \
    -DCHANNEL_DRDYNVC_CLIENT=ON \
    -DCHANNEL_RDPDR=ON \
    -DCHANNEL_RDPDR_CLIENT=ON \
    -DCHANNEL_RDPEI=ON \
    -DCHANNEL_RDPEI_CLIENT=ON \
    -DCHANNEL_RDPGFX=ON \
    -DCHANNEL_RDPGFX_CLIENT=ON \
    -DCHANNEL_RDPSND=ON \
    -DCHANNEL_RDPSND_CLIENT=ON \
    -DCHANNEL_AUDIN=OFF \
    -DCHANNEL_DRIVE=OFF \
    -DCHANNEL_ENCOMSP=OFF \
    -DCHANNEL_GEOMETRY=OFF \
    -DCHANNEL_LOCATION=OFF \
    -DCHANNEL_PARALLEL=OFF \
    -DCHANNEL_PRINTER=OFF \
    -DCHANNEL_RAIL=OFF \
    -DCHANNEL_REMDESK=OFF \
    -DCHANNEL_SERIAL=OFF \
    -DCHANNEL_SMARTCARD=OFF \
    -DCHANNEL_SSHAGENT=OFF \
    -DCHANNEL_TSMF=OFF \
    -DCHANNEL_URBDRC=OFF \
    -DCHANNEL_VIDEO=OFF \
    -DCHANNEL_AINPUT=OFF

  cmake --build "$build_sub" --parallel "$JOBS"
  cmake --install "$build_sub"
  touch "$stamp"
}

build_rdp_slice_archive() {
  local slice="$1" # ios | sim
  local openssl_prefix="$2"
  local openh264_prefix="$3"
  local freerdp_prefix="$4"
  local out_lib="$5"

  local cc_bin sdk_path target_flag
  if [[ "$slice" == "ios" ]]; then
    cc_bin="$IOS_CC"
    sdk_path="$IOS_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}"
  else
    cc_bin="$SIM_CC"
    sdk_path="$SIM_SDK"
    target_flag="-target arm64-apple-ios${IOS_MIN_VER}-simulator"
  fi

  local obj_dir="$BUILD_DIR/rdp-bridge-$slice"
  rm -rf "$obj_dir"
  mkdir -p "$obj_dir"

  "$cc_bin" \
    -arch arm64 ${target_flag} -isysroot "$sdk_path" \
    -O2 -Wall -Wextra -Wno-deprecated-declarations \
    -I"$ROOT/rdp-bridge/include" \
    -isystem "$freerdp_prefix/include/freerdp3" \
    -isystem "$freerdp_prefix/include/winpr3" \
    -isystem "$openssl_prefix/include" \
    -c "$ROOT/rdp-bridge/src/rdp_bridge.c" \
    -o "$obj_dir/rdp_bridge.o"

  "$LIBTOOL_BIN" -static -o "$out_lib" \
    "$obj_dir/rdp_bridge.o" \
    "$freerdp_prefix/lib/libfreerdp-client3.a" \
    "$freerdp_prefix/lib/libfreerdp3.a" \
    "$freerdp_prefix/lib/libwinpr3.a" \
    "$openh264_prefix/lib/libopenh264.a" \
    "$openssl_prefix/lib/libssl.a" \
    "$openssl_prefix/lib/libcrypto.a"
}

build_rdp() {
  require_cmd cmake
  require_cmd ninja
  require_cmd git
  require_cmd perl
  require_cmd make

  if [[ ! -f "$ROOT/rdp-bridge/src/rdp_bridge.c" ]]; then
    echo "error: rdp-bridge not found at $ROOT/rdp-bridge/src/rdp_bridge.c" >&2
    exit 1
  fi

  echo "==> Building RdpBridge.xcframework"
  local src_root="$BUILD_DIR/rdp-src"
  local deps_root="$BUILD_DIR/rdp-deps"
  mkdir -p "$src_root" "$deps_root"

  clone_tag_if_missing "https://github.com/openssl/openssl.git" "$OPENSSL_TAG" "$src_root/openssl"
  clone_tag_if_missing "https://github.com/cisco/openh264.git" "$OPENH264_TAG" "$src_root/openh264"
  clone_tag_if_missing "https://github.com/FreeRDP/FreeRDP.git" "$FREERDP_TAG" "$src_root/freerdp"

  local slices=(ios)
  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    slices+=(sim)
  fi

  for slice in "${slices[@]}"; do
    local ssl_pre="$deps_root/openssl-$slice"
    local h264_pre="$deps_root/openh264-$slice"
    local rdp_pre="$deps_root/freerdp-$slice"
    build_openssl_slice "$slice" "$src_root/openssl" "$ssl_pre"
    build_openh264_slice "$slice" "$src_root/openh264" "$h264_pre"
    build_freerdp_slice "$slice" "$src_root/freerdp" "$ssl_pre" "$h264_pre" "$rdp_pre"
    build_rdp_slice_archive "$slice" "$ssl_pre" "$h264_pre" "$rdp_pre" "$BUILD_DIR/librdp_bridge_${slice}.a"
  done

  local headers="$BUILD_DIR/rdp-headers"
  rm -rf "$headers"
  mkdir -p "$headers/RdpBridge"
  cp "$ROOT/rdp-bridge/include/rdp_bridge.h" "$headers/RdpBridge/"
  cat >"$headers/RdpBridge/module.modulemap" <<'EOF'
module RdpBridge {
    header "rdp_bridge.h"
    export *
}
EOF

  local out="$OUT_DIR/RdpBridge.xcframework"
  rm -rf "$out"
  local args=(
    -create-xcframework
    -library "$BUILD_DIR/librdp_bridge_ios.a"
    -headers "$headers"
  )
  if [[ "$DEVICE_ONLY" -eq 0 ]]; then
    args+=(
      -library "$BUILD_DIR/librdp_bridge_sim.a"
      -headers "$headers"
    )
  fi
  args+=(-output "$out")
  xcodebuild "${args[@]}"
}

if [[ -z "$ONLY" || "$ONLY" == "gliff" ]]; then
  build_gliff
fi
if [[ -z "$ONLY" || "$ONLY" == "applehp" ]]; then
  build_applehp
fi
if [[ -z "$ONLY" || "$ONLY" == "rdp" ]]; then
  build_rdp
fi

echo "==> Done: XCFrameworks written to $OUT_DIR"

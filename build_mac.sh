#!/bin/bash
# Development build of Moonlight for macOS.
#
# Usage: ./build_mac.sh [release|relwithdebinfo|debug]    (default: release)
#
# Builds for the host architecture into build/<type>/ and produces
# build/<type>/app/Moonlight.app, runnable on this machine. Use
# scripts/generate-dmg.sh for distributable builds, which are for Apple Silicon only.
#
# qmake is taken from $QMAKE, then PATH (qmake6, qmake), then the newest Qt
# under ~/Qt. ccache is used automatically when it is on PATH. The project is
# qmake-based and qmake only generates Makefiles, so the build runs on make.

set -euo pipefail

SOURCE_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

fail() {
    echo "error: $*" >&2
    exit 1
}

BUILD_TYPE="$(echo "${1:-release}" | tr '[:upper:]' '[:lower:]')"
case "$BUILD_TYPE" in
    release|relwithdebinfo) MAKE_TARGET=release ;;
    debug) MAKE_TARGET=debug ;;
    *) fail "unknown build type '$1' (expected release, relwithdebinfo or debug)" ;;
esac

find_qmake() {
    if [ -n "${QMAKE:-}" ]; then
        echo "$QMAKE"
        return
    fi
    for candidate in qmake6 qmake; do
        if command -v "$candidate" >/dev/null; then
            command -v "$candidate"
            return
        fi
    done
    printf "%s\n" "$HOME"/Qt/[0-9]*/macos/bin/qmake | sort -V | tail -n 1
}

QMAKE_BIN="$(find_qmake)"
[ -n "$QMAKE_BIN" ] && [ -x "$QMAKE_BIN" ] ||
    fail "qmake not found. Add Qt's bin directory to PATH or set QMAKE=/path/to/qmake."

cd "$SOURCE_ROOT"

# Initialize submodules only when some are missing, so submodules checked out
# at other commits for local work are left alone.
if [ -e .git ] && git submodule status --recursive | grep '^-' >/dev/null; then
    echo "Initializing submodules"
    git submodule update --init --recursive
fi

# setup-deps.py pins the prebuilt-library release, so fetch the libraries
# again whenever it changes.
DEPS_STAMP=libs/mac/.setup-deps.sha
DEPS_HASH="$(shasum setup-deps.py | cut -d ' ' -f 1)"
if [ "$(cat "$DEPS_STAMP" 2>/dev/null)" != "$DEPS_HASH" ]; then
    echo "Fetching prebuilt dependencies"
    python3 setup-deps.py
    echo "$DEPS_HASH" > "$DEPS_STAMP"
fi

QMAKE_ARGS=("QMAKE_APPLE_DEVICE_ARCHS=$(uname -m)")

if command -v ccache >/dev/null; then
    echo "Using ccache"
    # Give ccache the real toolchain compiler rather than the /usr/bin shim so
    # its cache is invalidated when Xcode is updated.
    QMAKE_ARGS+=("QMAKE_CC=ccache $(xcrun -find clang)" "QMAKE_CXX=ccache $(xcrun -find clang++)")
fi

if [ "$BUILD_TYPE" = release ]; then
    # globaldefs.pri forces debug info into every build. -after applies the
    # removal once the project files have been read.
    QMAKE_ARGS+=(-after "CONFIG-=force_debug_info")
fi

BUILD_DIR="$SOURCE_ROOT/build/$BUILD_TYPE"
mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

echo "Configuring $BUILD_TYPE build with $QMAKE_BIN"
"$QMAKE_BIN" -r "$SOURCE_ROOT/moonlight-qt.pro" "${QMAKE_ARGS[@]}"

echo "Building"
make -j"$(sysctl -n hw.logicalcpu)" "$MAKE_TARGET"

# The File Provider extension only loads from a signed app, so the bundle is signed ad hoc from
# the inside out: the bundled libraries, then the app. The extension already carries its own
# signature and sandbox entitlement from its build; --deep would re-sign it without them.
APP="$BUILD_DIR/app/Moonlight.app"
APPEX="$APP/Contents/PlugIns/MoonlightFileProvider.appex"
echo "Signing $APP"
find "$APP/Contents/Frameworks" -maxdepth 1 \( -name "*.dylib" -o -name "*.framework" \) -print0 |
    xargs -0 codesign --force --sign -
codesign --force --sign - "$APP"

codesign --verify --strict --deep "$APP" ||
    fail "the signed app does not verify"
codesign -d --entitlements - "$APPEX" 2>/dev/null | grep -q com.apple.security.app-sandbox ||
    fail "the File Provider extension lost its sandbox entitlement"
pluginkit -a "$APPEX"

echo "Built $APP"

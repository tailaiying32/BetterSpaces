#!/bin/bash
# ./build.sh           builds build/BetterSpaces.app
# ./build.sh install   builds, then replaces /Applications/BetterSpaces.app and launches it
#
# Signing: uses your "Developer ID Application" certificate if the keychain has one, so the
# signature is the same on every build and macOS keeps the Accessibility permission.
# Without one the app is ad-hoc signed and the permission must be granted again after each
# build. Set SIGN_IDENTITY to pick a certificate yourself.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
BUILD="$ROOT/build"
APP="$BUILD/BetterSpaces.app"
INSTALLED="/Applications/BetterSpaces.app"
TARGET="arm64-apple-macosx14.0"

rm -rf "$BUILD"
mkdir -p "$BUILD/obj" "$APP/Contents/MacOS" "$APP/Contents/Resources"

clang -target "$TARGET" -O2 -Wall -Wextra -c "$ROOT/src/EventSerialize.c" -o "$BUILD/obj/EventSerialize.o"
clang -target "$TARGET" -O2 -Wall -Wextra -c "$ROOT/src/GlideEngine.c" -o "$BUILD/obj/GlideEngine.o"

swiftc -target "$TARGET" -O \
    -module-cache-path "$BUILD/module-cache" \
    -import-objc-header "$ROOT/src/GlideEngine.h" \
    "$ROOT/src/AppMain.swift" \
    "$BUILD/obj/EventSerialize.o" \
    "$BUILD/obj/GlideEngine.o" \
    -framework AppKit \
    -framework ApplicationServices \
    -framework CoreGraphics \
    -framework CoreFoundation \
    -framework CoreVideo \
    -framework ServiceManagement \
    -Xlinker -undefined -Xlinker dynamic_lookup \
    -o "$APP/Contents/MacOS/BetterSpaces"

cp "$ROOT/Info.plist" "$APP/Contents/Info.plist"
cp "$ROOT/icon/BetterSpaces.icns" "$APP/Contents/Resources/BetterSpaces.icns"   # redraw with: swift icon/make-icon.swift

IDENTITY="${SIGN_IDENTITY:-$(security find-identity -v -p codesigning | awk -F'"' '/Developer ID Application/{print $2; exit}')}"
if [ -n "$IDENTITY" ]; then
    # release.sh sets TIMESTAMP=1: a signed timestamp is required for notarization, but it
    # needs Apple's server, so everyday builds skip it.
    if [ "${TIMESTAMP:-0}" = "1" ]; then STAMP="--timestamp"; else STAMP="--timestamp=none"; fi
    codesign --force --options runtime $STAMP --sign "$IDENTITY" "$APP"
    echo "Built $APP (signed with a Developer ID certificate)"
else
    codesign --force --sign - "$APP"
    echo "Built $APP (ad-hoc signed: Accessibility must be granted again after each build)"
fi

if [ "${1:-}" = "install" ]; then
    pkill -x BetterSpaces 2>/dev/null || true
    sleep 0.5
    rm -rf "$INSTALLED"
    ditto "$APP" "$INSTALLED"
    touch "$INSTALLED"      # nudges Finder to pick up a changed icon
    open "$INSTALLED"
    echo "Installed and launched $INSTALLED"
fi

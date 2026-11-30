#!/bin/bash
# Builds the downloadable app: Developer ID signed, notarized by Apple, zipped into dist/.
#
# One-time setup, which stores your notarization sign-in in the keychain:
#   xcrun notarytool store-credentials BetterSpaces-notary
# (asks for your Apple ID, team ID, and an app-specific password from account.apple.com)
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
APP="$ROOT/build/BetterSpaces.app"
DIST="$ROOT/dist"
PROFILE="${NOTARY_PROFILE:-BetterSpaces-notary}"
VERSION="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$ROOT/Info.plist")"
ZIP="$DIST/BetterSpaces-$VERSION.zip"

TIMESTAMP=1 "$ROOT/build.sh"
SIGNATURE="$(codesign -dvv "$APP" 2>&1)"
if [[ "$SIGNATURE" != *"Authority=Developer ID Application"* ]]; then
    echo "A release needs a Developer ID Application certificate in the keychain." >&2
    exit 1
fi
codesign --verify --strict --deep "$APP"

rm -rf "$DIST"
mkdir -p "$DIST"
ditto -c -k --keepParent "$APP" "$DIST/upload.zip"

echo "Sending to Apple for notarization (usually a few minutes)…"
xcrun notarytool submit "$DIST/upload.zip" --keychain-profile "$PROFILE" --wait
rm "$DIST/upload.zip"

# Attach Apple's ticket to the app so it opens without a network check, then zip that
xcrun stapler staple "$APP"
ditto -c -k --keepParent "$APP" "$ZIP"
spctl --assess --type execute -vv "$APP"
echo "Release ready: $ZIP"

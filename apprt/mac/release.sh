#!/bin/bash
# Mac release: build the app, check it, package it.
#   apprt/mac/release.sh [out-dir]     (default ~/Developer/purplish-release-<version>, shared with apprt/ios/release.sh)
#   Purplish-<v>.dmg                   macOS 14.0+, Apple silicon, ad hoc signed (no notarizing: apprt/mac/README.md)
# The version is apprt/mac/Info.plist's (the app-release skill bumps it with the iPhone app's).
# Env: PURPLISH_MAC_OUT (build dir, as build.sh).
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${PURPLISH_MAC_OUT:-$HOME/Developer/ios-mac-app-build}"
V="$(plutil -extract CFBundleShortVersionString raw "$HERE/Info.plist")"
B="$(plutil -extract CFBundleVersion raw "$HERE/Info.plist")"
R="${1:-$HOME/Developer/purplish-release-$V}"
mkdir -p "$R"; R="$(cd "$R" && pwd)"
APP="$OUT/Purplish.app"

echo "== build $V ($B)"
"$HERE/build.sh"

echo "== check"
got="$(plutil -extract CFBundleShortVersionString raw "$APP/Contents/Info.plist")"
[ "$got" = "$V" ] || { echo "release.sh: built app says $got, Info.plist says $V" >&2; exit 1; }
codesign --verify --deep --strict "$APP" || { echo "release.sh: signature check failed" >&2; exit 1; }
lipo -archs "$APP/Contents/MacOS/Purplish" | grep -q arm64 || { echo "release.sh: no arm64 binary" >&2; exit 1; }

echo "== dmg"
DMG_OUT="$R/Purplish-$V.dmg" "$HERE/dmg.sh" "$APP"
hdiutil verify -quiet "$R/Purplish-$V.dmg" 2>/dev/null

echo
ls -lh "$R/Purplish-$V.dmg" | awk '{print $5, $NF}'
shasum -a 256 "$R/Purplish-$V.dmg"

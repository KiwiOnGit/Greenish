#!/bin/bash
# Build Purplish.app for macOS (Apple silicon) without an xcodeproj.
#   apprt/mac/build.sh [run]        Output: ~/Developer/ios-mac-app-build/Purplish.app
# Env: PURPLISH_MAC_OUT (build dir), GLES_OVERRIDE (guest OpenGLES binary, default: built into $OUT/gles-guest by
# native/gles/guest/make-guest-gles.sh).
# The core is native/ built with IOS_USER_HOST_APP=ON (static lib, NSView screen) and miniglib (no Homebrew glib in the
# bundle). gles/ is GPL-2: the app is a GPL-2 combined work unless the core is built with IOS_USER_GLES=OFF.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../.." && pwd)"
OUT="${PURPLISH_MAC_OUT:-$HOME/Developer/ios-mac-app-build}"
CORE="$OUT/core" IPSWB="$OUT/ipsw" OBJ="$OUT/obj" GUEST="$OUT/guest"
APP="$OUT/Greenish.app"
# Guest OpenGLES, fat armv6+armv7+arm64, made from this repo (native/gles/guest/make-guest-gles.sh) unless given.
[ -n "${GLES_OVERRIDE:-}" ] || GLES_OVERRIDE="$("$ROOT/native/gles/guest/make-guest-gles.sh" "$OUT/gles-guest/OpenGLES")"
MIN=14.0
mkdir -p "$OBJ" "$GUEST"

# 1. Emulator core + IPSW library.
cmake -S "$ROOT/native" -B "$CORE" -G Ninja -DCMAKE_BUILD_TYPE=Release -DIOS_USER_HOST_APP=ON -DIOS_USER_GLES_MINIGLIB=ON \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN >/dev/null
ninja -C "$CORE" ios-user
cmake -S "$ROOT/native/ipsw" -B "$IPSWB" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN >/dev/null
ninja -C "$IPSWB" purplish_ipsw

# 2. Host (Objective-C++).
xcrun clang++ -std=c++20 -O2 -fobjc-arc -mmacosx-version-min=$MIN -I"$ROOT/native/ipsw" \
  -c "$HERE/host.mm" -o "$OBJ/host.o"
xcrun clang++ -std=c++20 -O2 -mmacosx-version-min=$MIN -I"$ROOT/native/ipsw" \
  -c "$ROOT/apprt/shared/ipa_server.cpp" -o "$OBJ/ipa_server.o"
xcrun clang++ -std=c++20 -O2 -mmacosx-version-min=$MIN -I"$ROOT/native/ipsw" \
  -c "$ROOT/apprt/shared/store_server.cpp" -o "$OBJ/store_server.o"

# 3. SwiftUI layer + link.
GLES_LIB=()
[ -f "$CORE/gles/libios_user_gles.a" ] && GLES_LIB=("$CORE/gles/libios_user_gles.a" -framework OpenGL -framework IOSurface)
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"
xcrun swiftc -swift-version 5 -O -parse-as-library -target "arm64-apple-macos$MIN" \
  -import-objc-header "$HERE/Bridge.h" \
  "$ROOT"/ui/Sources/*.swift "$HERE/MacApp.swift" "$HERE/MacUI.swift" \
  "$OBJ/host.o" "$OBJ/ipa_server.o" "$OBJ/store_server.o" "$CORE/libios-user.a" "${GLES_LIB[@]}" "$IPSWB/libpurplish_ipsw.a" \
  "$CORE/dynarmic/src/dynarmic/libdynarmic.a" "$CORE/dynarmic/externals/fmt/libfmt.a" \
  "$CORE/dynarmic/externals/mcl/src/libmcl.a" \
  -lc++ -lz -lbz2 -lsqlite3 \
  -framework AppKit -framework SceneKit -framework Metal -framework QuartzCore -framework ImageIO -framework CoreText -framework CoreGraphics \
  -framework UniformTypeIdentifiers -framework AudioToolbox -framework CoreAudio \
  -framework VideoToolbox -framework CoreMedia -framework CoreVideo -framework Foundation -framework CoreLocation \
  -framework AVFoundation -framework Speech -framework IOKit \
  -o "$APP/Contents/MacOS/Greenish"

# 4. Resources: boot logo, iOS 6 GSCapabilities, guest GL override, IPA installer helpers, icon.
R="$APP/Contents/Resources"
cp "$HERE/Info.plist" "$APP/Contents/Info.plist"
cp "$ROOT/data/store/catalog.db" "$R/catalog.db"   # the App Store's catalog (tools/store)
cp "$ROOT/ui/boot.jpeg" "$R/boot.jpeg"
cp "$ROOT/ui/boot7.png" "$R/boot7.png"
cp "$ROOT/3d/iphone4_black/iphone4_black.usdz" "$R/iphone4_black.usdz"   # 3D phones (exported from 3d/<model>/<model>.blend or 3d/iphone4-4s, 3d/iphone5-5s)
cp "$ROOT/3d/iphone4_white/iphone4_white.usdz" "$R/iphone4_white.usdz"
cp "$ROOT/3d/iphone4s_black/iphone4s_black.usdz" "$R/iphone4s_black.usdz"
cp "$ROOT/3d/iphone4s_white/iphone4s_white.usdz" "$R/iphone4s_white.usdz"
cp "$ROOT/3d/iphone5_slate/iphone5_slate.usdz" "$R/iphone5_slate.usdz"
cp "$ROOT/3d/iphone5_white/iphone5_white.usdz" "$R/iphone5_white.usdz"
cp "$ROOT/3d/iphone5s_spacegray/iphone5s_spacegray.usdz" "$R/iphone5s_spacegray.usdz"
cp "$ROOT/3d/iphone5s_silver/iphone5s_silver.usdz" "$R/iphone5s_silver.usdz"
cp "$ROOT/3d/iphone5s_gold/iphone5s_gold.usdz" "$R/iphone5s_gold.usdz"
cp "$ROOT/3d/iphone3gs/iphone3gs.usdz" "$R/iphone3gs.usdz"
cp "$ROOT/3d/iphone3g/iphone3g.usdz" "$R/iphone3g.usdz"
cp "$ROOT/3d/iphone2g/iphone2g.usdz" "$R/iphone2g.usdz"
cp "$ROOT/3d/ipadmini1_slate/ipadmini1_slate.usdz" "$R/ipadmini1_slate.usdz"
cp "$ROOT/3d/ipadmini1_white/ipadmini1_white.usdz" "$R/ipadmini1_white.usdz"
cp "$ROOT/native/tools/ios6/GSCapabilities.plist" "$R/GSCapabilities.plist"
cp "$ROOT/native/tools/ios6/GSCapabilities-n41ap.plist" "$R/GSCapabilities-n41ap.plist"
cp "$ROOT/native/tools/ios6/GSCapabilities-n94ap.plist" "$R/GSCapabilities-n94ap.plist"
cp "$ROOT/native/tools/ios6/GSCapabilities-p105ap.plist" "$R/GSCapabilities-p105ap.plist"
cp "$ROOT/native/tools/ios6/GSCapabilities-n88ap.plist" "$R/GSCapabilities-n88ap.plist"
if [ -f "$GLES_OVERRIDE" ]; then cp "$GLES_OVERRIDE" "$R/OpenGLES.guest"
else echo "warning: no guest OpenGLES override at $GLES_OVERRIDE: packages built by the app get no guest GL" >&2; fi
if "$ROOT/apprt/ios/guest/build-greenish.sh" "$GUEST"; then
  cp "$GUEST/greenish_ui.dylib" "$R/greenish_ui.guest"
fi
if command -v ldid >/dev/null && xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1 && "$ROOT/apprt/ios/guest/build.sh" "$GUEST"; then
  cp "$GUEST/appinstalld" "$R/appinstalld.guest"
  cp "$GUEST/syslogd-wrap" "$R/syslogd-wrap.guest"
  cp "$GUEST/appinstalld.armv6" "$R/appinstalld-armv6.guest"
  cp "$GUEST/syslogd-wrap.armv6" "$R/syslogd-wrap-armv6.guest"
  cp "$GUEST/appcompat.dylib" "$R/appcompat.guest"
fi
ICON="$ROOT/apprt/ios/Assets.xcassets/AppIcon.appiconset/icon-1024.png"
if [ -f "$ICON" ]; then
  IS="$OUT/AppIcon.iconset"; rm -rf "$IS"; mkdir -p "$IS"
  for s in 16 32 128 256 512; do
    sips -z $s $s "$ICON" --out "$IS/icon_${s}x${s}.png" >/dev/null
    sips -z $((s * 2)) $((s * 2)) "$ICON" --out "$IS/icon_${s}x${s}@2x.png" >/dev/null
  done
  iconutil -c icns "$IS" -o "$R/AppIcon.icns"
fi

# 5. Sign (ad hoc; no hardened runtime, so MAP_JIT needs no entitlement).
codesign --force --deep --sign - "$APP"
echo "built $APP"
if [ "${1:-}" = run ]; then open "$APP"; fi

#!/bin/bash
# Package a built Purplish.app as a release disk image: the app and an Applications shortcut, side by side, so it is
# installed by dragging one onto the other.
#   apprt/mac/dmg.sh [path/to/Purplish.app]     Output: next to the app, Purplish-<version>.dmg
# Build the app first (apprt/mac/build.sh). The app stays ad hoc signed (apprt/mac/README.md): no notarizing here.
# Env: PURPLISH_MAC_OUT (build dir, as build.sh), DMG_OUT (output path), DMG_LAYOUT=0 (no Finder layout step).
set -euo pipefail
OUT="${PURPLISH_MAC_OUT:-$HOME/Developer/ios-mac-app-build}"
APP="${1:-$OUT/Purplish.app}"
[ -d "$APP" ] || { echo "dmg.sh: no app at $APP (run apprt/mac/build.sh first)" >&2; exit 1; }
VER="$(/usr/libexec/PlistBuddy -c 'Print :CFBundleShortVersionString' "$APP/Contents/Info.plist" 2>/dev/null || echo 0)"
NAME="Purplish"
DMG="${DMG_OUT:-$(dirname "$APP")/$NAME-$VER.dmg}"

HERE="$(cd "$(dirname "$0")" && pwd)"
# Window: content W x H points; icon centres at (APPX, Y) and (APPSX, Y); an arrow between (dmg-background.swift).
W=540 H=280 APPX=135 APPSX=405 Y=125 TITLE=28

# Stage: the app, the Applications link, and hidden: the window background.
STAGE="$(mktemp -d)"; RW="$(mktemp -u).dmg"; MNT=""
cleanup() { [ -n "$MNT" ] && hdiutil detach "$MNT" -quiet -force 2>/dev/null || true; rm -rf "$STAGE" "$RW"; }
trap cleanup EXIT
ditto "$APP" "$STAGE/$NAME.app"
ln -s /Applications "$STAGE/Applications"
mkdir "$STAGE/.background"
for sc in 1 2; do
  xcrun swift "$HERE/dmg-background.swift" "$STAGE/.background/bg$sc.png" $sc $W $((H + 40)) $APPX $APPSX $Y
done
tiffutil -cathidpicheck "$STAGE/.background/bg1.png" "$STAGE/.background/bg2.png" -out "$STAGE/.background/background.tiff" 2>/dev/null
rm "$STAGE/.background/"bg?.png

# Writable image first, so Finder can lay out the window; then compressed read-only.
hdiutil create -quiet -fs HFS+ -volname "$NAME" -srcfolder "$STAGE" -format UDRW -ov "$RW"
# Finder only sees a volume mounted without -nobrowse: the layout step needs it shown (briefly, in the sidebar).
NB=""; [ "${DMG_LAYOUT:-1}" = 0 ] && NB=-nobrowse   # a string: macOS bash 3.2 calls an empty array unbound (set -u)
MNT="$(hdiutil attach "$RW" $NB -noautoopen | awk -F'\t' '/\/Volumes\//{print $NF; exit}')"
# Window layout: icon view, app on the left, Applications on the right. Best effort: Finder may ask once for
# Automation permission; without it the image still works, with Finder's default layout.
[ "${DMG_LAYOUT:-1}" = 0 ] || osascript <<EOF >/dev/null 2>&1 || echo "dmg.sh: Finder layout skipped (Automation permission?); image still fine" >&2
tell application "Finder"
  tell disk "$(basename "$MNT")"
    open
    set current view of container window to icon view
    set toolbar visible of container window to false
    set statusbar visible of container window to false
    set the bounds of container window to {200, 120, 200 + $W, 120 + $H + $TITLE}
    set o to the icon view options of container window
    set arrangement of o to not arranged
    set icon size of o to 112
    set text size of o to 13
    set background picture of o to file ".background:background.tiff"
    set position of item "$NAME.app" of container window to {$APPX, $Y}
    set position of item "Applications" of container window to {$APPSX, $Y}
    update without registering applications
    delay 1
    close
  end tell
end tell
EOF
# Volume icon: the app's, as .VolumeIcon.icns plus the root's custom-icon flag. Copied onto the mounted volume:
# after Finder's layout step, which took both away again (and hdiutil create -srcfolder leaves the file out).
# The square iOS artwork in macOS's rounded shape (dmg-volicon.swift): Finder rounds app icons, not volume icons.
xcrun swift "$HERE/dmg-volicon.swift" "$HERE/../ios/Assets.xcassets/AppIcon.appiconset/icon-1024.png" "$STAGE/vol.iconset"
iconutil -c icns "$STAGE/vol.iconset" -o "$MNT/.VolumeIcon.icns"
SetFile -a C "$MNT"
GetFileInfo -a "$MNT" | grep -q C || echo "dmg.sh: volume icon flag not set" >&2
sync
hdiutil detach "$MNT" -quiet; MNT=""
rm -f "$DMG"
hdiutil convert -quiet "$RW" -format UDZO -imagekey zlib-level=9 -o "$DMG"
echo "built $DMG"

#!/bin/zsh
# Builds the iPhone app from this repo alone (core, guest files, app) and optionally installs it.
#
#   apprt/ios/build.sh [install]
#
# env:
#   BUILD      build output dir (default ~/Developer/ios-purplish-build-iphone): core in $BUILD, app in $BUILD/app
#   TEAM       development team id for signing (default 99V2REC394; a free Personal Team id works too)
#   BUNDLE_ID  default dev.purplish.emu
#   DEVICE     devicectl device id for install (default: the only connected iPhone)
# Needs Xcode, Homebrew cmake, ninja, boost, glib and ldid, and external-sources/dynarmic (README.md). The app then
# needs JIT: built-in helper (external-sources/StikJIT present) or StikDebug.
set -e
HERE=${0:A:h}
BUILD=${BUILD:-$HOME/Developer/ios-greenish-build-iphone}
TEAM=${TEAM:-99V2REC394}
BUNDLE_ID=${BUNDLE_ID:-dev.greenish.emu}
zsh $HERE/core.sh $BUILD 17.0
echo "== build app"
cmake -G Xcode -S $HERE -B $BUILD/app/xcode -DEMU_BUILD=$BUILD -DTEAM=$TEAM -DBUNDLE_ID=$BUNDLE_ID >/dev/null
xcodebuild -project $BUILD/app/xcode/PurplishApp.xcodeproj -target Purplish -configuration Release -sdk iphoneos \
    -allowProvisioningUpdates build > $BUILD/app/xcodebuild.log 2>&1 \
    || { grep -E "error" $BUILD/app/xcodebuild.log | head -20; echo "xcodebuild failed: $BUILD/app/xcodebuild.log"; exit 1; }
APP=$BUILD/app/xcode/Release-iphoneos/Purplish.app
echo "built $APP"
if [[ "$1" == install ]]; then
    DEV=${DEVICE:-$(xcrun devicectl list devices 2>/dev/null | awk '/physical/ && /iPhone|iPad/ && /available/ {for (i=1;i<=NF;i++) if ($i ~ /^[0-9A-F]{8}-/) print $i}' | head -1)}
    [[ -n "$DEV" ]] || { echo "no available iPhone (set DEVICE)"; exit 1; }
    echo "== install on $DEV"
    xcrun devicectl device install app --device $DEV $APP | grep -i "installed" || true
fi

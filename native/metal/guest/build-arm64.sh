#!/bin/bash
# Build the arm64 guest Metal plugin bundle (/System/Library/Extensions/GreenishMetal.bundle).
# Loaded by iOS 13 Metal.framework via AGXAccelerator's MetalPluginName/MetalPluginClassName.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
OUT="${1:-$HOME/Developer/ios-metal-guest/GreenishMetal.bundle}"
mkdir -p "$OUT"
SDK="$(xcrun --sdk iphoneos --show-sdk-path)"
xcrun --sdk iphoneos clang -arch arm64 -miphoneos-version-min=13.0 \
    -fno-objc-arc -bundle -Os -isysroot "$SDK" \
    -Wno-deprecated-declarations -Wno-protocol -Wno-objc-protocol-method-implementation -Wno-objc-protocol-property-synthesis \
    -Wl,-U,_OBJC_CLASS_\$_MTLIOAccelDevice -Wl,-U,_OBJC_METACLASS_\$_MTLIOAccelDevice \
    -I"$HERE/.." \
    -framework Foundation -framework Metal \
    -o "$OUT/GreenishMetal" "$HERE/greenish_metal.m"
if command -v "${LDID:-ldid}" >/dev/null 2>&1; then "${LDID:-ldid}" -S "$OUT/GreenishMetal"; fi
cat > "$OUT/Info.plist" << 'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDevelopmentRegion</key>
	<string>English</string>
	<key>CFBundleExecutable</key>
	<string>GreenishMetal</string>
	<key>CFBundleIdentifier</key>
	<string>com.apple.GreenishMetal</string>
	<key>CFBundleInfoDictionaryVersion</key>
	<string>6.0</string>
	<key>CFBundleName</key>
	<string>GreenishMetal</string>
	<key>CFBundlePackageType</key>
	<string>BNDL</string>
	<key>CFBundleShortVersionString</key>
	<string>1.0</string>
	<key>CFBundleVersion</key>
	<string>1.0</string>
	<key>NSPrincipalClass</key>
	<string>GreenishMTLDevice</string>
</dict>
</plist>
PLIST
file "$OUT/GreenishMetal"

#!/bin/sh
# Builds the guest camera plugin (purplishcam.c) for arm64 (+ armv7 when iPhoneOS SDK is present)
# and writes it as a C array to <out.inc> for kern/seed.cpp.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-cam.sh <out.inc>}
t=$(mktemp -d)
trap 'rm -rf "$t"' EXIT

cat > "$t/libSystem64.tbd" << 'EOF'
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-ios ]
install-name: '/usr/lib/libSystem.B.dylib'
current-version: 1.0
compatibility-version: 1.0
exports:
  - targets: [ arm64-ios ]
    symbols: [ dyld_stub_binder, _dlopen, _dlsym, _malloc, _free, _memset ]
...
EOF

if xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1; then
    CC64="xcrun --sdk iphoneos clang -target arm64-apple-ios7.0"
    LD64="xcrun --sdk iphoneos ld"
else
    CC64="clang -target arm64-apple-ios7.0"
    LD64="ld"
fi

$CC64 -c -Os -fno-stack-protector -fno-builtin -fvisibility=hidden -Wall -Wno-unused-function \
    "$here/purplishcam.c" -o "$t/purplishcam64.o"
$LD64 -arch arm64 -dylib -platform_version ios 7.0.0 7.0.0 -no_fixup_chains -no_data_const \
    -install_name /System/Library/MediaCapture/H6ISP.mediacapture \
    "$t/purplishcam64.o" "$t/libSystem64.tbd" -o "$t/purplishcam-arm64.dylib"

if xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1; then
    xcrun -sdk iphoneos clang -target armv7-apple-ios6.0 -isysroot /dev/null -Os -fno-stack-protector -fno-builtin -fvisibility=hidden \
      -nostdlib -dynamiclib -Wall -Wno-unused-function -install_name /System/Library/MediaCapture/H1ISP.mediacapture \
      "$here/purplishcam.c" -L"$here" -lSystem -o "$t/purplishcam-armv7.dylib"
    lipo -create "$t/purplishcam-armv7.dylib" "$t/purplishcam-arm64.dylib" -output "$t/purplishcam.dylib"
else
    cp "$t/purplishcam-arm64.dylib" "$t/purplishcam.dylib"
fi

python3 -I "$here/fixup.py" inc "$t/purplishcam.dylib" "$out" kPurplishCam

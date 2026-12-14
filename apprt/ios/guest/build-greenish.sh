#!/bin/sh
# Builds greenish_ui.dylib (arm64 iOS 8 SpringBoard tweak) using stub TBDs.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${1:?usage: build-greenish.sh <out dir>}
mkdir -p "$out"
gen=$(mktemp -d)
trap 'rm -rf "$gen"' EXIT

cat > "$gen/libSystem.tbd" << 'EOF'
--- !tapi-tbd
tbd-version: 4
targets: [ arm64-ios ]
install-name: '/usr/lib/libSystem.B.dylib'
current-version: 1.0
compatibility-version: 1.0
exports:
  - targets: [ arm64-ios ]
    symbols: [ dyld_stub_binder, _dlopen, _dlsym, _open, _write, _close, _usleep, _pthread_create, _strcmp, _getprogname ]
...
EOF

CLANG=/Library/Developer/CommandLineTools/usr/bin/clang
LD=/Library/Developer/CommandLineTools/usr/bin/ld
[ -x "$CLANG" ] || CLANG=clang
[ -x "$LD" ] || LD=ld

"$CLANG" -target arm64-apple-ios7.0 -Os -fno-stack-protector -fPIC -c "$here/greenish_ui.c" -o "$gen/greenish_ui.o"
"$LD" -arch arm64 -dylib -platform_version ios 7.0.0 7.0.0 -no_fixup_chains -no_data_const \
    -install_name /usr/lib/greenish/greenish_ui.dylib \
    "$gen/greenish_ui.o" "$gen/libSystem.tbd" \
    -o "$out/greenish_ui.dylib"
if command -v ldid >/dev/null 2>&1; then
    ldid -S "$out/greenish_ui.dylib"
fi
file "$out/greenish_ui.dylib"

#!/bin/bash
# The arm64 slice of the guest OpenGLES override (iPhone 5S / A7 guests), added to the existing fat armv6+armv7
# build without touching those slices.
#
#   build-arm64.sh [BASE] [OUT]
#     BASE  the armv6+armv7 OpenGLES (qemu-ios contrib/gles-public/build.sh), default prebuilt/OpenGLES-armv6-armv7
#     OUT   default ~/Developer/ios-gles-guest/OpenGLES (fat armv6+armv7+arm64)
#
# Sources: a copy of qemu-ios contrib/gles-public + contrib/it-gles (qemu-ios 8ffe1bebb3), with the arm64 changes
# under __aarch64__ / __LP64__. The trap is `svc #0x4751` (cpu::kSvcGuestService) instead of the cp15 mcr; the host
# takes the low 32 bits of every guest pointer (the 64-bit task window offset), so the wire is unchanged.
# Linked with Xcode's ld for iOS 7.0 (classic dyld info, no chained fixups, ObjC sections in __DATA where 7.x libobjc looks) against text stubs naming only what the
# shim binds, so a new undefined symbol fails here and not in the guest's dyld.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
BASE="${1:-$HERE/prebuilt/OpenGLES-armv6-armv7}"
OUT="${2:-$HOME/Developer/ios-gles-guest/OpenGLES}"
GEN="$(mktemp -d /tmp/gles-arm64.XXXXXX)"
trap 'rm -rf "$GEN"' EXIT
mkdir -p "$(dirname "$OUT")"
sh "$HERE/it-gles/genstubs.sh" "$GEN/gles_stubs.h"
sh "$HERE/it-gles/gles-exports.sh" "$HERE/gles-public/opengles.exports" "$HERE/../vendor/hw/arm/guest-services/gles-names.h" "$GEN"
[ ! -f "$HERE/gen-sig64.py" ] || python3 "$HERE/gen-sig64.py" "$HERE/../vendor/hw/arm/guest-services/gles-names.h" "$GEN/gles_sig64.h"
tbd() {   # tbd FILE INSTALL_NAME CURRENT COMPAT SYMBOLS OBJC_CLASSES
    printf -- "--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\ninstall-name: '%s'\ncurrent-version: %s\ncompatibility-version: %s\nexports:\n  - targets: [ arm64-ios ]\n    symbols: [ %s ]\n    objc-classes: [ %s ]\n...\n" \
        "$2" "$3" "$4" "$5" "$6" >"$1"
}
tbd "$GEN/CoreFoundation.tbd" /System/Library/Frameworks/CoreFoundation.framework/CoreFoundation 847.27 150 \
    ___CFConstantStringClassReference NSObject
tbd "$GEN/libobjc.tbd" /usr/lib/libobjc.A.dylib 551.1 1 "_objc_msgSend, _objc_msgSendSuper2, __objc_empty_cache" ""
tbd "$GEN/Foundation.tbd" /System/Library/Frameworks/Foundation.framework/Foundation 1047.25 300 "" ""
tbd "$GEN/libSystem.tbd" /usr/lib/libSystem.B.dylib 1197.1.1 1 "dyld_stub_binder, _OSSpinLockLock, _OSSpinLockUnlock, \
___stack_chk_fail, ___stack_chk_guard, __dyld_get_image_header, __dyld_get_image_name, __dyld_get_image_vmaddr_slide, \
__dyld_image_count, _access, _bzero, _calloc, _close, _dlclose, _dlopen, _dlsym, _free, _lseek, _memcpy, _memset, _mmap, \
_open, _pthread_cond_signal, _pthread_cond_wait, _pthread_create, _pthread_getspecific, _pthread_key_create, \
_pthread_mutex_lock, _pthread_mutex_unlock, _pthread_once, _pthread_setspecific, _strcmp, _syscall, _write" ""
if xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1; then
    CC="xcrun --sdk iphoneos clang -target arm64-apple-ios7.0"
    LD="xcrun --sdk iphoneos ld"
else
    CC="clang -target arm64-apple-ios7.0"
    LD="ld"
fi
$CC -c -x objective-c -fno-objc-arc -fno-objc-msgsend-selector-stubs -Os -I"$GEN" -I"$HERE/../vendor" \
    -Wno-objc-root-class -D_FORTIFY_SOURCE=0 -Werror=implicit-function-declaration -Werror=void-pointer-to-int-cast \
    -o "$GEN/opengles-arm64.o" "$HERE/gles-public/opengles.c"
$LD -arch arm64 -dylib -platform_version ios 7.0.0 7.0.0 -no_fixup_chains -no_data_const \
    -install_name /System/Library/Frameworks/OpenGLES.framework/OpenGLES -compatibility_version 1.0 -current_version 1.0 \
    -exported_symbols_list "$GEN/gles2x.exp" -o "$GEN/OpenGLES-arm64" "$GEN/opengles-arm64.o" \
    "$GEN/CoreFoundation.tbd" "$GEN/libobjc.tbd" "$GEN/Foundation.tbd" "$GEN/libSystem.tbd"
if otool -l "$GEN/OpenGLES-arm64" | grep -q LC_DYLD_CHAINED_FIXUPS; then echo "build-arm64.sh: chained fixups" >&2; exit 1; fi
if command -v "${LDID:-ldid}" >/dev/null; then "${LDID:-ldid}" -S "$GEN/OpenGLES-arm64"; fi
# The 32-bit slices are copied byte for byte from BASE.
for a in armv6 armv7; do lipo "$BASE" -thin $a -output "$GEN/OpenGLES-$a"; done
rm -f "$OUT"
lipo -create "$GEN/OpenGLES-armv6" "$GEN/OpenGLES-armv7" "$GEN/OpenGLES-arm64" -output "$OUT"
for a in armv6 armv7; do
    lipo "$OUT" -thin $a -output "$GEN/chk-$a"
    cmp -s "$GEN/chk-$a" "$GEN/OpenGLES-$a" || { echo "build-arm64.sh: $a slice changed" >&2; exit 1; }
done
diff <(grep -v '^#' "$HERE/gles-public/opengles.exports" | sed 's/^/_/' | sort) \
     <(xcrun nm -gU -arch arm64 "$OUT" 2>/dev/null | awk '{print $3}' | sort) >/dev/null ||
    { echo "build-arm64.sh: the arm64 slice does not export exactly opengles.exports" >&2; exit 1; }
file "$OUT"

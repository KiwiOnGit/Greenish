#!/bin/zsh
# Configures (first time) and builds the iOS emulator core (libios-user.a + gles/) that the iPhone app links, plus the
# guest OpenGLES override the app bundles. Everything comes from this repo; DIR only holds build output.
#
#   apprt/ios/core.sh DIR [MIN_IOS]     MIN_IOS: core deployment target, 17.0 (default, App Store/sideload IPA) or 16.0
#                                       (TrollStore tipa / jailbreak deb)
#   env SDK: iphoneos (default) or iphonesimulator (apprt/ios/sim.sh)
# Needs Xcode, Homebrew boost (headers) and glib, ninja, cmake; external-sources/dynarmic (see README.md).
set -e
HERE=${0:A:h}
REPO=${HERE:h:h}
DIR=${1:?usage: core.sh DIR [MIN_IOS]}
MIN=${2:-17.0}
SDK=${SDK:-iphoneos}
if [[ ! -f $DIR/build.ninja ]]; then
    echo "== configure core $DIR (iOS $MIN, $SDK)"
    cmake -G Ninja -S $REPO/native -B $DIR -DCMAKE_BUILD_TYPE=Release -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT=$SDK \
        -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=$MIN \
        -DIOS_USER_SOFTMEM=ON -DIOS_USER_DUAL_MAP=ON -DIOS_USER_GLES=ON -DIOS_USER_GLES_MINIGLIB=ON \
        -DBoost_INCLUDE_DIR=$(brew --prefix boost)/include >/dev/null
fi
# MAP_JIT fallback after flip on TXM chips (A15+) before iOS 26: TrollStore / jailbreak core only (dynamic-codesigning).
cmake -S $REPO/native -B $DIR -DIOS_USER_MAPJIT_AUTO=$([[ $MIN == 16.0 ]] && echo ON || echo OFF) >/dev/null
echo "== build core $DIR"
ninja -C $DIR ios-user | tail -1
# The guest OpenGLES (apprt/ios/CMakeLists.txt GLES_OVERRIDE defaults to this path).
$REPO/native/gles/guest/make-guest-gles.sh $DIR/gles-guest/OpenGLES >/dev/null

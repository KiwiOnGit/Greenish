# Purplish iOS app (Xcode generator; driven by apprt/ios/run.sh).
#   cmake -G Xcode -S apprt/ios -B <dir> -DEMU_BUILD=<ios cross-build dir with libios-user.a> -DTEAM=<team id>
cmake_minimum_required(VERSION 3.20)
set(CMAKE_SYSTEM_NAME iOS)
set(CMAKE_OSX_ARCHITECTURES arm64)
set(CMAKE_OSX_DEPLOYMENT_TARGET 17.0)
project(PurplishApp OBJCXX CXX C Swift)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_Swift_LANGUAGE_VERSION 5)

set(EMU_BUILD "$ENV{HOME}/Developer/ios-purplish-build-iphone" CACHE PATH "emulator cross-build dir (libios-user.a)")
set(TEAM "" CACHE STRING "development team id (free or paid; only get-task-allow is used)")
set(BUNDLE_ID "com.olliemunday.purplish" CACHE STRING "bundle identifier")
# TROLLSTORE=ON: unsigned build for tipa.sh (ldid signs it with Purplish-trollstore.entitlements).
option(TROLLSTORE "unsigned build for a TrollStore .tipa (apprt/ios/tipa.sh)" OFF)

set(ROOTFS_TOOL "${CMAKE_CURRENT_SOURCE_DIR}/pkg_tool.c")   # package fixup/check (purplish_pkg_fixup), pushed packages only
# SwiftUI layer: the shared ui/Sources views (ui/build.sh previews them in the Simulator) + Bridge.swift.
# main.mm stays first: early_ctor must be the image's first static initializer (JIT pool wait).
file(GLOB UI_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../../ui/Sources/*.swift")
# ui/boot.jpeg, ui/boot7.png: the Apple logo the phone screen shows while iOS boots (PhoneView.bootImage; boot7 = iOS 7 flat).
set(UI_BOOT_IMAGE "${CMAKE_CURRENT_SOURCE_DIR}/../../ui/boot.jpeg" "${CMAKE_CURRENT_SOURCE_DIR}/../../ui/boot7.png")
# 3d/iphone4{,s}_{black,white}/*.usdz (colourways), 3d/iphone5_{slate,white}/*.usdz, 3d/iphone5s_{spacegray,silver,gold}/*.usdz (colourways), 3d/iphone3gs/iphone3gs.usdz, 3d/iphone3g/iphone3g.usdz, 3d/iphone2g/iphone2g.usdz: the 3D phones (ui/Sources/Phone3D.swift; exported from 3d/<model>/<model>.blend).
set(UI_PHONE_MODEL "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone4_black/iphone4_black.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone4_white/iphone4_white.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone4s_black/iphone4s_black.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone4s_white/iphone4s_white.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone5_slate/iphone5_slate.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone5_white/iphone5_white.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone5s_spacegray/iphone5s_spacegray.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone5s_silver/iphone5s_silver.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone5s_gold/iphone5s_gold.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone3gs/iphone3gs.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone3g/iphone3g.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/iphone2g/iphone2g.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/ipadmini1_slate/ipadmini1_slate.usdz" "${CMAKE_CURRENT_SOURCE_DIR}/../../3d/ipadmini1_white/ipadmini1_white.usdz")
# native/ipsw: the app builds its iOS package from Apple's IPSW (main.mm ensure_rootfs). Resources it seeds the
# overlay with: the guest OpenGLES override (gles-public build, native/gles/guest/make-guest-gles.sh) and
# the iOS 6 GSCapabilities plist.
set(IPSW_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../native/ipsw")
set(IPSW_SOURCES "${IPSW_DIR}/zip.cpp" "${IPSW_DIR}/crypt.cpp" "${IPSW_DIR}/udif.cpp" "${IPSW_DIR}/hfsplus.cpp"
    "${IPSW_DIR}/build.cpp" "${IPSW_DIR}/http_dev.mm" "${IPSW_DIR}/package.mm" "${IPSW_DIR}/jailbreak.cpp")
# Default: the fat armv6+armv7+arm64 build core.sh makes in the core build dir (native/gles/guest/make-guest-gles.sh,
# from this repo only).
set(GLES_OVERRIDE "${EMU_BUILD}/gles-guest/OpenGLES" CACHE FILEPATH "guest OpenGLES override (fat armv6+armv7+arm64)")
set(GSCAP_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/../../native/tools/ios6/GSCapabilities.plist")
set(GSCAP_N41_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/../../native/tools/ios6/GSCapabilities-n41ap.plist")
set(GSCAP_N94_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/../../native/tools/ios6/GSCapabilities-n94ap.plist")
set(GSCAP_P105_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/../../native/tools/ios6/GSCapabilities-p105ap.plist")
set(GSCAP_N88_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/../../native/tools/ios6/GSCapabilities-n88ap.plist")
# The App Store's catalog (data/store/catalog.db: tools/store/prepdb.py, charts2012.py, meta2012.py).
set(STORE_CATALOG "${CMAKE_CURRENT_SOURCE_DIR}/../../data/store/catalog.db")
set(PKG_RESOURCES "${STORE_CATALOG}" "${GSCAP_PLIST}" "${GSCAP_N41_PLIST}" "${GSCAP_N94_PLIST}" "${GSCAP_N88_PLIST}" "${GSCAP_P105_PLIST}")
if(EXISTS "${GLES_OVERRIDE}")
    # Renamed to OpenGLES.guest (a Resources file named like a framework binary confuses tools); main.mm looks it up.
    # Wrapped (guest/wrap.sh): not a Mach-O at rest, so sideload re-signers leave it alone.
    set(GLES_GUEST "${CMAKE_CURRENT_BINARY_DIR}/OpenGLES.guest")
    add_custom_command(OUTPUT "${GLES_GUEST}"
        COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/guest/wrap.sh" "${GLES_OVERRIDE}" "${GLES_GUEST}"
        DEPENDS "${GLES_OVERRIDE}" "${CMAKE_CURRENT_SOURCE_DIR}/guest/wrap.sh")
    list(APPEND PKG_RESOURCES "${GLES_GUEST}")
else()
    message(WARNING "no guest OpenGLES override at ${GLES_OVERRIDE}: packages built by the app get no guest GL")
endif()
# IPA installs: guest helpers (apprt/ios/guest, armv7, built here; needs ldid) seeded into the overlay by main.mm
# (seed_app_installer), plus appcompat.dylib (per-app fixes, seed_app_compat). Named *.guest in Resources like OpenGLES.guest.
set(GUEST_DIR "${CMAKE_CURRENT_SOURCE_DIR}/guest")
set(GUEST_OUT "${CMAKE_CURRENT_BINARY_DIR}/guest")
find_program(LDID ldid)
if(LDID)
    add_custom_command(OUTPUT "${GUEST_OUT}/appinstalld.guest" "${GUEST_OUT}/syslogd-wrap.guest" "${GUEST_OUT}/appcompat.guest"
                              "${GUEST_OUT}/appinstalld-armv6.guest" "${GUEST_OUT}/syslogd-wrap-armv6.guest" "${GUEST_OUT}/greenish_ui.guest"
        COMMAND "${GUEST_DIR}/build.sh" "${GUEST_OUT}"
        COMMAND "${GUEST_DIR}/build-greenish.sh" "${GUEST_OUT}"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/appinstalld.armv6" "${GUEST_OUT}/appinstalld-armv6.guest"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/syslogd-wrap.armv6" "${GUEST_OUT}/syslogd-wrap-armv6.guest"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/appinstalld" "${GUEST_OUT}/appinstalld.guest"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/syslogd-wrap" "${GUEST_OUT}/syslogd-wrap.guest"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/appcompat.dylib" "${GUEST_OUT}/appcompat.guest"
        COMMAND "${GUEST_DIR}/wrap.sh" "${GUEST_OUT}/greenish_ui.dylib" "${GUEST_OUT}/greenish_ui.guest"
        DEPENDS "${GUEST_DIR}/build.sh" "${GUEST_DIR}/build-greenish.sh" "${GUEST_DIR}/wrap.sh" "${GUEST_DIR}/appinstalld.c" "${GUEST_DIR}/syslogd-wrap.c" "${GUEST_DIR}/start.s"
                "${GUEST_DIR}/start6.s" "${GUEST_DIR}/armv6fix.py" "${GUEST_DIR}/greenish_ui.c"
                "${GUEST_DIR}/appcompat.c" "${GUEST_DIR}/libSystem.tbd" "${GUEST_DIR}/libobjc.tbd"
                "${GUEST_DIR}/appinstalld.entitlements"
        COMMENT "guest IPA installer + app compat + Greenish iOS 8 SpringBoard tweak")
    list(APPEND PKG_RESOURCES "${GUEST_OUT}/appinstalld.guest" "${GUEST_OUT}/syslogd-wrap.guest" "${GUEST_OUT}/appcompat.guest"
                              "${GUEST_OUT}/appinstalld-armv6.guest" "${GUEST_OUT}/syslogd-wrap-armv6.guest" "${GUEST_OUT}/greenish_ui.guest")
else()
    message(WARNING "ldid not found (brew install ldid): the app is built without IPA installs")
endif()
# App icon: Assets.xcassets (AppIcon, one 1024 PNG; actool makes the sizes). Source: art/make-icon.swift.
set(APP_ASSETS "${CMAKE_CURRENT_SOURCE_DIR}/Assets.xcassets")
add_executable(Purplish MACOSX_BUNDLE main.mm "${ROOTFS_TOOL}" ../shared/ipa_server.cpp ../shared/store_server.cpp Bridge.swift BuiltInJIT.swift ${UI_SOURCES} ${UI_BOOT_IMAGE} ${UI_PHONE_MODEL}
    "${APP_ASSETS}" ${IPSW_SOURCES} ${PKG_RESOURCES})
set_source_files_properties(${UI_BOOT_IMAGE} ${UI_PHONE_MODEL} "${APP_ASSETS}" ${PKG_RESOURCES} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
target_include_directories(Purplish PRIVATE "${IPSW_DIR}")
target_link_libraries(Purplish PRIVATE
    "${EMU_BUILD}/libios-user.a"
    "${EMU_BUILD}/dynarmic/src/dynarmic/libdynarmic.a"
    "${EMU_BUILD}/dynarmic/externals/fmt/libfmt.a"
    "${EMU_BUILD}/dynarmic/externals/mcl/src/libmcl.a"
    c++ z bz2 sqlite3   # sqlite3: native kern/seed.cpp (iOS 6 trust store)
    "-framework UIKit" "-framework QuartzCore" "-framework ImageIO" "-framework CoreText" "-framework CoreGraphics"
    "-framework UniformTypeIdentifiers" "-framework AudioToolbox" "-framework CoreAudio"
    "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo" "-framework CoreMotion" "-framework CoreLocation" "-framework Metal" "-framework SceneKit"
    "-framework AVFoundation"   # AVFoundation: native/audio/host_in.mm (AVAudioSession)
    "-framework Speech")        # Speech: native/net/siri.mm (Siri speech to text)

# GL host (native/gles for iphoneos in ${EMU_BUILD}/gles, EAGL backend): linked when present. It is there when the
# emulator was configured with -DIOS_USER_GLES=ON (libios-user.a then needs it: hardware GL in the guest), or when
# native/gles was built standalone there (GL probe only). libgles_selftest.a (standalone build only) adds the
# PURPLISH_GLPROBE launch probe (main.mm).
set(GLES_BUILD "${EMU_BUILD}/gles" CACHE PATH "native/gles iphoneos build (libios_user_gles.a, optional libgles_selftest.a)")
if(EXISTS "${GLES_BUILD}/libios_user_gles.a")
    message(STATUS "GL host: ${GLES_BUILD}")
    target_compile_definitions(Purplish PRIVATE PURPLISH_HAVE_GLES=1)
    if(EXISTS "${GLES_BUILD}/libgles_selftest.a")
        target_compile_definitions(Purplish PRIVATE PURPLISH_HAVE_GLES_SELFTEST=1)
        target_include_directories(Purplish PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/../../native/gles/tests")
        target_link_libraries(Purplish PRIVATE "${GLES_BUILD}/libgles_selftest.a")
    endif()
    target_link_libraries(Purplish PRIVATE "${GLES_BUILD}/libios_user_gles.a" z
        "-framework OpenGLES" "-framework IOSurface" "-framework Foundation")
endif()

set(APP_ENTITLEMENTS "" CACHE STRING "Entitlements variant: empty = free-team default, extva = test build with extended-virtual-addressing (paid team)")
if(APP_ENTITLEMENTS)
    set(APP_ENT_SUFFIX "-${APP_ENTITLEMENTS}")
endif()
set(APP_MIN_IOS 17.0 CACHE STRING "App deployment target (16.0 for iOS 16 TrollStore builds; core EMU_BUILD must match)")
set_target_properties(Purplish PROPERTIES
    MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${BUNDLE_ID}"
    XCODE_ATTRIBUTE_INFOPLIST_FILE "${CMAKE_CURRENT_SOURCE_DIR}/Info.plist"
    XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME AppIcon
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
    XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${TEAM}"
    XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "Apple Development"
    XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS "${CMAKE_CURRENT_SOURCE_DIR}/Purplish${APP_ENT_SUFFIX}.entitlements"
    XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
    XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET ${APP_MIN_IOS}
    XCODE_ATTRIBUTE_ENABLE_BITCODE NO
    XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC YES
    XCODE_ATTRIBUTE_SWIFT_OBJC_BRIDGING_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/Bridge.h"
    XCODE_ATTRIBUTE_SWIFT_OPTIMIZATION_LEVEL "-O"
    XCODE_ATTRIBUTE_GCC_OPTIMIZATION_LEVEL s
    XCODE_ATTRIBUTE_DEBUG_INFORMATION_FORMAT dwarf-with-dsym)
if(TROLLSTORE)
    set_target_properties(Purplish PROPERTIES
        XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED NO
        XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED NO
        XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY ""
        XCODE_ATTRIBUTE_CODE_SIGN_ENTITLEMENTS "")
endif()

# Built-in StikJIT helper (apprt/ios/STIKDEBUG.md): PlugIns/PurplishJIT.appex, started by BuiltInJIT.swift. StikJIT
# (external-sources/StikJIT, MPL-2.0; prebuilt idevice FFI under MIT) is compiled from source straight into it: no
# xcframework, no xcodegen, and the app itself never links it (deployment APP_MIN_IOS; the helper is 17.4+).
set(STIKJIT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../external-sources/StikJIT" CACHE PATH "StikJIT checkout (github.com/StikDebug/StikJIT)")
if(EXISTS "${STIKJIT_DIR}/Sources/StikJIT.swift" AND NOT TROLLSTORE AND NOT APP_MIN_IOS VERSION_LESS 17.0)
    get_filename_component(STIKJIT_DIR "${STIKJIT_DIR}" ABSOLUTE)
    file(GLOB STIKJIT_SOURCES "${STIKJIT_DIR}/Sources/*.swift")
    set(STIKJIT_SCRIPTS "${STIKJIT_DIR}/Scripts/universal.js" "${STIKJIT_DIR}/Scripts/legacy.js")
    add_executable(PurplishJIT MACOSX_BUNDLE jithelper/JITHelper.swift ${STIKJIT_SOURCES} ${STIKJIT_SCRIPTS})
    set_source_files_properties(${STIKJIT_SCRIPTS} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    target_link_libraries(PurplishJIT PRIVATE "-Wl,-hidden-lidevice_ffi"
        "-framework JavaScriptCore" "-framework Network" "-framework Security" "-framework CFNetwork"
        "-framework SystemConfiguration" "-framework IOKit")
    set_target_properties(PurplishJIT PROPERTIES
        BUNDLE_EXTENSION appex
        XCODE_PRODUCT_TYPE com.apple.product-type.app-extension
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_CURRENT_SOURCE_DIR}/jithelper/Info.plist"
        XCODE_ATTRIBUTE_INFOPLIST_FILE "${CMAKE_CURRENT_SOURCE_DIR}/jithelper/Info.plist"
        XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER "${BUNDLE_ID}.JITHelper"
        XCODE_ATTRIBUTE_PRODUCT_NAME PurplishJIT
        XCODE_ATTRIBUTE_IPHONEOS_DEPLOYMENT_TARGET 17.4
        XCODE_ATTRIBUTE_TARGETED_DEVICE_FAMILY "1,2"
        XCODE_ATTRIBUTE_APPLICATION_EXTENSION_API_ONLY YES
        XCODE_ATTRIBUTE_SWIFT_INCLUDE_PATHS "\"${STIKJIT_DIR}/idevice\" \"${STIKJIT_DIR}/iokit\""
        XCODE_ATTRIBUTE_LIBRARY_SEARCH_PATHS "\"${STIKJIT_DIR}/idevice\""
        XCODE_ATTRIBUTE_HEADER_SEARCH_PATHS "\"${STIKJIT_DIR}/idevice\" \"${STIKJIT_DIR}/iokit\""
        XCODE_ATTRIBUTE_SWIFT_OPTIMIZATION_LEVEL "-O"
        XCODE_ATTRIBUTE_SKIP_INSTALL YES
        XCODE_ATTRIBUTE_CODE_SIGN_STYLE Automatic
        XCODE_ATTRIBUTE_DEVELOPMENT_TEAM "${TEAM}"
        XCODE_ATTRIBUTE_CODE_SIGN_IDENTITY "Apple Development")
    set_target_properties(Purplish PROPERTIES XCODE_EMBED_APP_EXTENSIONS PurplishJIT)
    add_dependencies(Purplish PurplishJIT)
else()
    message(WARNING "no StikJIT at ${STIKJIT_DIR} (or TrollStore build): no built-in JIT helper, StikDebug only")
endif()

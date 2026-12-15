cmake_minimum_required(VERSION 3.20)
project(ios-user CXX C OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if (NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

# dynarmic from external-sources: A32 (armv6/armv7 guests) and A64 (arm64 guests, iPhone 5s).
set(DYNARMIC_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../external-sources/dynarmic" CACHE PATH "dynarmic tree")
set(DYNARMIC_FRONTENDS "A32;A64" CACHE STRING "" FORCE)
set(DYNARMIC_TESTS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
set(DYNARMIC_USE_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
# Dual-mapped JIT memory (RX + RW alias) instead of MAP_JIT. Required on iOS 26+ (TXM); on macOS it is a test mode.
option(IOS_USER_SOFTMEM "guest memory is a per-page host-pointer table with frames + COW, no 4 GB window (mem/guest_mem_soft.cpp)" OFF)
if (IOS_USER_SOFTMEM)
    add_compile_definitions(IOSUSER_SOFTMEM=1)
endif()
option(IOS_USER_DUAL_MAP "dynarmic code cache is dual-mapped (cpu/dual_map.cpp)" OFF)
add_subdirectory("${DYNARMIC_SRC}" dynarmic EXCLUDE_FROM_ALL)
if (IOS_USER_DUAL_MAP)
    target_compile_definitions(dynarmic PUBLIC OAKNUT_DUAL_MAP)
endif()
# TrollStore / jailbreak core (dynamic-codesigning): on TXM chips (A15+) before iOS 26, MAP_JIT is the fallback after
# flip (cpu/dual_map.cpp "Code-write modes"; flip is on in every iOS build). apprt/ios/core.sh sets it for MIN_IOS 16.0.
option(IOS_USER_MAPJIT_AUTO "MAP_JIT JIT pool fallback on TXM chips before iOS 26 (needs dynamic-codesigning)" OFF)
if (IOS_USER_MAPJIT_AUTO)
    set_property(SOURCE cpu/dual_map.cpp APPEND PROPERTY COMPILE_DEFINITIONS PURPLISH_MAPJIT_AUTO)
endif()

# iOS: the emulator is a static library linked into the app in ios/ (entry point ios_user_main).
# IOS_USER_HOST_APP (macOS): the same for the Mac app (apprt/mac): static library, main renamed, the screen is an
# NSView the app owns (host/display_macapp.mm) instead of the CLI's own window. OFF = the ios-user CLI, unchanged.
option(IOS_USER_HOST_APP "macOS: build ios-user as a static library for the Mac app (apprt/mac)" OFF)
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP)
    function(ios_user_target name)
        add_library(${name} STATIC ${ARGN})
    endfunction()
else()
    function(ios_user_target name)
        add_executable(${name} ${ARGN})
    endfunction()
endif()

ios_user_target(ios-user
    main.cpp
    profile/profile.cpp
    cpu/dynarmic_a32.cpp
    cpu/dynarmic_a64.cpp
    cpu/jit_pcache.cpp
    $<$<BOOL:${IOS_USER_DUAL_MAP}>:cpu/dual_map.cpp>
    $<$<NOT:$<BOOL:${IOS_USER_SOFTMEM}>>:mem/guest_mem.cpp>
    $<$<BOOL:${IOS_USER_SOFTMEM}>:mem/guest_mem_soft.cpp>
    loader/macho.cpp
    kern/kernel.cpp
    kern/abi64.cpp
    kern/syscalls_ios4.cpp
    kern/syscalls_ios6.cpp
    kern/syscalls_ios7.cpp
    kern/syscalls_ios8.cpp
    kern/syscalls_ios13.cpp
    kern/bsd_ios6.cpp
    kern/psynch.cpp
    kern/bsd_file.cpp
    kern/bsd_misc.cpp
    kern/sysctl.cpp
    kern/mach.cpp
    kern/host_vm.cpp
    kern/vfs.cpp
    kern/seed.cpp
    kern/bsd_extra.cpp
    kern/bsd_thread.cpp
    kern/bsd_kqueue.cpp
    kern/bsd_net.cpp
    kern/host_sockinfo.cpp
    kern/fd.cpp
    kern/pty.cpp
    kern/proc.cpp
    kern/workq.cpp
    kern/qos.cpp
    kern/sync.cpp
    kern/bootstrap.cpp
    kern/ipc/ipc.cpp
    kern/iokit/registry.cpp
    # networking (net/): en0 over host sockets, routing/kernel-event sockets, Wi-Fi
    net/net.cpp
    net/wifi.cpp
    net/prefs.cpp
    net/weather.mm net/stocks.mm net/maps.mm net/places.mm net/knowledge.mm net/siri.mm
    # display (gfx/, host/) and input (hid/)
    gfx/surface.cpp
    gfx/clcd.cpp
    gfx/coresurface.cpp
    gfx/register.cpp
    metal/metal_host.mm
    $<IF:$<STREQUAL:${CMAKE_SYSTEM_NAME},iOS>,host/display_ios.mm,$<IF:$<BOOL:${IOS_USER_HOST_APP}>,host/display_macapp.mm,host/display.mm>>
    host/perf.cpp
    host/api.cpp
    hid/event.cpp
    hid/queue.cpp
    hid/hid.cpp
    hid/register.cpp
    hid/gps.cpp
    # Touch ID (bio/): Mesa sensor + SEP matcher stand-in (iPhone 5s)
    bio/mesa.cpp
    # media (media/): video decoder
    media/vxd.cpp media/camera.cpp media/camera_host.mm
    # audio (audio/): iOS 6 IOAudio2Device
    audio/audio.cpp
    audio/amc.cpp
    audio/aac_host.cpp
    audio/host_out.cpp
    audio/host_in.mm
)
target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

# Guest video decoder plugin for iPhone OS 1.x-3.x (media/guest), embedded in the binary; kern/seed.cpp writes it to
# the overlay. Needs Xcode's iphoneos clang; set IOS_USER_GUEST_VD=OFF to build without it (no video on those versions).
option(IOS_USER_GUEST_VD "embed the iPhone OS 1-3 guest video decoder plugin (media/guest)" ON)
if (IOS_USER_GUEST_VD)
    set(PVD_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/purplishvd.inc)
    add_custom_command(OUTPUT ${PVD_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/media/guest/build.sh ${PVD_INC}
        DEPENDS media/guest/purplishvd.c media/guest/stub.s media/guest/fixup.py media/guest/build.sh media/guest/libSystem.tbd
        COMMENT "Guest video decoder plugin (media/guest)")
    # The iOS 6 camera capture plugin, built and seeded the same way.
    set(PCAM_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/purplishcam.inc)
    add_custom_command(OUTPUT ${PCAM_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/media/guest/build-cam.sh ${PCAM_INC}
        DEPENDS media/guest/purplishcam.c media/guest/fixup.py media/guest/build-cam.sh media/guest/libSystem.tbd
        COMMENT "Guest camera plugin (media/guest)")
    target_sources(ios-user PRIVATE ${PVD_INC} ${PCAM_INC})
    target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/guest)
    target_compile_definitions(ios-user PRIVATE IOS_USER_GUEST_VD=1)
endif()
# iOS 6 root certificates (tools/truststore): Apple's current root list, embedded; kern/seed.cpp merges it into the
# guest's trust settings store (/var/Keychains/TrustStore.sqlite3) with libsqlite3. Needs python3 at build time; the
# apps link -lsqlite3 (apprt/mac/build.sh, apprt/ios/CMakeLists.txt).
option(IOS_USER_ROOTCA "merge an up-to-date root certificate list into the iOS 6 trust store (tools/truststore)" ON)
if (IOS_USER_ROOTCA)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    set(TS_INC ${CMAKE_CURRENT_BINARY_DIR}/guest/truststore.inc)
    add_custom_command(OUTPUT ${TS_INC}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/guest
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/truststore/make_truststore.py
                ${CMAKE_CURRENT_SOURCE_DIR}/tools/truststore/roots.pem ${TS_INC}
        DEPENDS tools/truststore/make_truststore.py tools/truststore/roots.pem
        COMMENT "iOS 6 trust store (tools/truststore)")
    target_sources(ios-user PRIVATE ${TS_INC})
    target_include_directories(ios-user PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/guest)
    target_compile_definitions(ios-user PRIVATE IOS_USER_ROOTCA=1)
    target_link_libraries(ios-user PRIVATE sqlite3)
endif()
target_link_libraries(ios-user PRIVATE dynarmic z)   # z: net/siri.mm (ACE streams)
# Speex decoder for the Siri stand-in (net/siri.mm: iOS 5 / 6 assistantd sends Speex_WB_Quality8): libspeex 1.2.1
# (BSD, github.com/xiph/speex) in external-sources/speex, not in git. Without it Siri answers only typed requests.
set(SPEEX_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../external-sources/speex" CACHE PATH "libspeex tree")
if (EXISTS "${SPEEX_SRC}/libspeex/speex.c")
    set(_spx bits cb_search exc_10_16_table exc_10_32_table exc_20_32_table exc_5_256_table exc_5_64_table exc_8_128_table
        filters gain_table gain_table_lbr hexc_10_32_table hexc_table high_lsp_tables lpc lsp lsp_tables_nb ltp modes
        modes_wb nb_celp quant_lsp sb_celp speex speex_callbacks stereo vbr vq window)
    list(TRANSFORM _spx PREPEND "${SPEEX_SRC}/libspeex/")
    list(TRANSFORM _spx APPEND ".c")
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/speex/speex/speex_config_types.h
        "#ifndef __SPEEX_TYPES_H__\n#define __SPEEX_TYPES_H__\n#include <stdint.h>\ntypedef int16_t spx_int16_t;\n"
        "typedef uint16_t spx_uint16_t;\ntypedef int32_t spx_int32_t;\ntypedef uint32_t spx_uint32_t;\n#endif\n")
    target_sources(ios-user PRIVATE ${_spx})
    set_source_files_properties(${_spx} PROPERTIES COMPILE_DEFINITIONS "FLOATING_POINT;EXPORT=" COMPILE_OPTIONS "-w")
    target_include_directories(ios-user PRIVATE "${SPEEX_SRC}/include" ${CMAKE_CURRENT_BINARY_DIR}/speex)
    target_compile_definitions(ios-user PRIVATE IOS_USER_SPEEX=1)
endif()
target_compile_options(ios-user PRIVATE -Wall -Wno-unused-parameter -Wno-unused-function)
set_source_files_properties(host/display.mm host/display_ios.mm host/display_macapp.mm audio/host_in.mm media/camera_host.mm metal/metal_host.mm net/weather.mm net/stocks.mm net/maps.mm net/places.mm net/knowledge.mm net/siri.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP)
    set_source_files_properties(main.cpp PROPERTIES COMPILE_DEFINITIONS "main=ios_user_main")
endif()
if (CMAKE_SYSTEM_NAME STREQUAL "iOS")
    # kern/host_sockinfo.cpp: proc_pidfdinfo is in iOS libSystem but its headers are macOS-only. Copies of them
    # (and two headers they pull in) from the macOS SDK, for that one file.
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-path OUTPUT_VARIABLE _mac_sdk OUTPUT_STRIP_TRAILING_WHITESPACE)
    foreach(_h libproc.h sys/proc_info.h sys/kern_control.h net/route.h)
        configure_file("${_mac_sdk}/usr/include/${_h}" "${CMAKE_BINARY_DIR}/procinfo/${_h}" COPYONLY)
    endforeach()
    set_source_files_properties(kern/host_sockinfo.cpp PROPERTIES INCLUDE_DIRECTORIES "${CMAKE_BINARY_DIR}/procinfo")
    set(_ui_fw "-framework UIKit" "-framework AVFoundation")   # AVFoundation: audio/host_in.mm session
else()
    set(_ui_fw "-framework AppKit")
endif()
# App builds: Metal screen upscaler (host/upscale.mm) and frame generation (host/framegen.mm); the CLI window
# (display.mm) does without.
if (CMAKE_SYSTEM_NAME STREQUAL "iOS" OR IOS_USER_HOST_APP)
    target_sources(ios-user PRIVATE host/upscale.mm host/framegen.mm host/location.mm)
    set_source_files_properties(host/upscale.mm host/framegen.mm host/location.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(ios-user PRIVATE "-framework Metal" "-framework CoreLocation")
endif()
target_link_libraries(ios-user PRIVATE ${_ui_fw} "-framework QuartzCore" "-framework Metal" "-framework ImageIO" "-framework CoreText"
                      "-framework CoreGraphics" "-framework UniformTypeIdentifiers"
                      "-framework AudioToolbox" "-framework CoreAudio"
                      "-framework VideoToolbox" "-framework CoreMedia" "-framework CoreVideo"
                      "-framework AVFoundation" "-framework Speech")   # net/siri.mm: host speech to text

# OpenGL ES host (gles/). GPL-2.0-or-later (QEMU-derived): linking it makes ios-user a GPL-2
# combined work. -DIOS_USER_GLES=OFF builds without it (software CoreAnimation only).
option(IOS_USER_GLES "Build the GL guest-service host (gles/, GPL-2)" ON)
if (IOS_USER_GLES)
    set(IOS_USER_GLES_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory(gles)
    target_link_libraries(ios-user PRIVATE ios_user_gles)
    target_compile_definitions(ios-user PRIVATE IOS_USER_GLES=1)
endif()

cmake_minimum_required(VERSION 3.20)

include(FetchContent)

# GLAD GL loader: use the vendored copy when present, otherwise fetch the
# generator and produce the same GL 3.3 core loader (glad1 keeps the
# glad/glad.h + gladLoadGLLoader API this code uses). Either way the result is
# a `glad` target nwiiruntime links against.
set(NWII_VENDORED_GLAD "${CMAKE_CURRENT_SOURCE_DIR}/src/platform/glad")
if(ANDROID)
    find_library(NWII_GLES_LIBRARY GLESv3 REQUIRED)
elseif(EXISTS "${NWII_VENDORED_GLAD}/src/glad.c")
    add_library(glad STATIC "${NWII_VENDORED_GLAD}/src/glad.c")
    target_include_directories(glad PUBLIC "${NWII_VENDORED_GLAD}/include")
else()
    message(STATUS "vendored GLAD not found - fetching Dav1dde/glad v0.1.36")
    set(GLAD_PROFILE "core" CACHE STRING "" FORCE)
    set(GLAD_API "gl=3.3" CACHE STRING "" FORCE)
    set(GLAD_GENERATOR "c" CACHE STRING "" FORCE)
    FetchContent_Declare(glad
        GIT_REPOSITORY https://github.com/Dav1dde/glad.git
        GIT_TAG        v0.1.36
    )
    FetchContent_MakeAvailable(glad)
endif()

# Zstandard decodes RVZ disc images for the on-device installer.
set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(ZSTD_LEGACY_SUPPORT OFF CACHE BOOL "" FORCE)
FetchContent_Declare(zstd
    GIT_REPOSITORY https://github.com/facebook/zstd.git
    GIT_TAG        v1.5.6
    SOURCE_SUBDIR  build/cmake
)
FetchContent_MakeAvailable(zstd)

add_library(nwiiruntime STATIC
    src/install/rvz_reader.cpp
    src/install/iso_reader.cpp
    src/install/disc_installer.cpp
    src/install/install_screen.cpp
    src/core/loader.cpp
    src/core/config.cpp
    src/core/audio_out.cpp
    src/core/os_hle_stubs.cpp
    src/core/event_scheduler.cpp
    src/input/input_manager.cpp
    src/input/sources/mouse_keyboard_source.cpp
    src/input/sources/gamepad_source.cpp
    src/input/sources/phone_source.cpp
    src/input/sources/script_source.cpp
    src/hle/memory.cpp
    src/hle/gx.cpp
    src/hle/pad.cpp
    src/hle/dvd.cpp
    src/hle/gx/fifo_parser.cpp
    src/hle/gx/gx_matrix_seam.cpp
    src/hle/gx/gx_state_seam.cpp
    src/hle/gx/gx_state_seam.cpp
    src/hle/gx/renderer_gl.cpp
    src/hle/gx/gl_counters.cpp
    src/hle/gx/renderer_factory.cpp
    src/hle/gx/tev_shader_gen.cpp
    src/hle/texture_cache_gl.cpp
    src/hle/ax.cpp
    src/hle/ios.cpp
    src/hle/ios_kernel.cpp
    src/hle/virtual_disc.cpp
    src/hw/mmio_dispatcher.cpp
    src/platform/platform.cpp
    src/platform/wii_platform.cpp
    src/platform/gc_platform.cpp
    src/hw/hw_pi.cpp
    src/hw/hw_pe.cpp
    src/hw/hw_vi.cpp
    src/hw/hw_dsp.cpp
    src/hw/ax_native.cpp
    src/hw/hw_ai.cpp
    src/hw/hw_di.cpp
    src/hw/hw_ipc.cpp
    src/hw/hw_all.cpp
    src/hw/hw_cp.cpp
    src/hle/devices/di_device.cpp
    src/hle/devices/fs_device.cpp
    src/hle/devices/stm_device.cpp
    src/hle/devices/usb_device.cpp
    src/hle/devices/es_device.cpp
    src/hle/devices/kd_device.cpp
    src/hle/native_wc24.cpp
    src/hle/native_fpu.cpp
    src/hle/native_mtx.cpp
    src/hle/native_axfx.cpp
    src/hle/native_mem.cpp
    src/core/heap_sampler.cpp
    src/hle/native_thp.cpp
    src/hle/thp_decode.cpp
    src/hle/interpreter.cpp
    src/game_abi/game_loader.cpp
)

# NWII_SPLIT_GAME (Android): the runtime becomes libnwiiruntime.so (public,
# prebuilt into the APK, entry point SDL_main) and the recompiled game
# libgame.so, loaded with dlopen at startup (runtime/game_abi.h; the
# on-device installer writes it to the app's files dir, development builds
# package it in the APK). Off: one library as before (libmain.so).
option(NWII_SPLIT_GAME "Runtime and recompiled game in separate shared libraries" OFF)
if(NWII_SPLIT_GAME AND NOT ANDROID)
    message(FATAL_ERROR "NWII_SPLIT_GAME is only implemented for Android")
endif()
if(NWII_SPLIT_GAME)
    target_compile_definitions(nwiiruntime PRIVATE NWII_GAME_DLOPEN)
else()
    target_sources(nwiiruntime PRIVATE src/game_abi/game_entry.cpp)
endif()

if(ANDROID)
    target_link_libraries(nwiiruntime PUBLIC SDL2::SDL2 tomlplusplus::tomlplusplus "${NWII_GLES_LIBRARY}")
    # Calls between the runtime and the recompiled game stay inside libmain.so:
    # bind them directly instead of through the PLT (4% of the game thread).
    target_compile_options(nwiiruntime PUBLIC -fno-semantic-interposition)
    # The recompiled game is the hot code: no stack canaries (the NDK default
    # adds one to every function with an address-taken local) and scheduling
    # for the big cores the game and render threads run on (ARMv8.0 only, so
    # it still runs on the little ones).
    target_compile_options(nwiiruntime PUBLIC -fno-stack-protector -mcpu=cortex-a73)
    target_link_options(nwiiruntime INTERFACE -Wl,-Bsymbolic)
else()
    target_link_libraries(nwiiruntime PUBLIC SDL2-static tomlplusplus::tomlplusplus glad)
    # SDL renames main() to SDL_main; SDL2main provides the real entry point.
    if(WIN32 AND TARGET SDL2main)
        target_link_libraries(nwiiruntime PUBLIC SDL2main)
    endif()
endif()

if(APPLE)
    find_library(COCOA_LIBRARY Cocoa)
    find_library(METAL_LIBRARY Metal)
    find_library(QUARTZCORE_LIBRARY QuartzCore)
    find_library(IOKIT_LIBRARY IOKit)
    find_library(COREVIDEO_LIBRARY CoreVideo)
    target_link_libraries(nwiiruntime PUBLIC 
        ${COCOA_LIBRARY} 
        ${METAL_LIBRARY} 
        ${QUARTZCORE_LIBRARY}
        ${IOKIT_LIBRARY} 
        ${COREVIDEO_LIBRARY}
    )
    target_sources(nwiiruntime PRIVATE src/hle/gx/renderer_metal.mm)
endif()

target_include_directories(nwiiruntime PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(nwiiruntime PRIVATE libzstd_static)
target_include_directories(nwiiruntime PRIVATE ${zstd_SOURCE_DIR}/lib)

# add_executable(nwiiruntime_exe src/main.cpp)
# target_link_libraries(nwiiruntime_exe PRIVATE nwiiruntime)

# target_link_libraries(nwiiruntime_exe PRIVATE nwiirecomp_lib)

if(NWII_SPLIT_GAME)
    # Cached: the deferred call below runs in the top-level directory scope.
    set(NWII_RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}" CACHE INTERNAL "")
    # libnwiiruntime.so: every runtime object (the game's imports are not all
    # reachable from main.cpp) plus main.cpp; --gc-sections drops what is
    # neither reachable nor exported.
    add_library(nwiiruntime_shared SHARED src/core/main.cpp)
    set_target_properties(nwiiruntime_shared PROPERTIES OUTPUT_NAME nwiiruntime
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
    target_include_directories(nwiiruntime_shared PRIVATE src include)
    target_link_libraries(nwiiruntime_shared PRIVATE
        -Wl,--whole-archive nwiiruntime -Wl,--no-whole-archive)
    target_link_options(nwiiruntime_shared PRIVATE
        "-Wl,--version-script=${NWII_RUNTIME_DIR}/src/game_abi/runtime_exports.map")
    set_property(TARGET nwiiruntime_shared APPEND PROPERTY LINK_DEPENDS
        "${NWII_RUNTIME_DIR}/src/game_abi/runtime_exports.map")

    # What the generated code compiles and links against.
    add_library(nwiiruntime_game_sdk INTERFACE)
    target_include_directories(nwiiruntime_game_sdk INTERFACE include)
    target_compile_options(nwiiruntime_game_sdk INTERFACE
        -fno-semantic-interposition -fno-stack-protector -mcpu=cortex-a73)
    target_link_libraries(nwiiruntime_game_sdk INTERFACE nwiiruntime_shared)

    # The export's CMakeLists.txt (written by nWiiRecomp) builds one library
    # from main.cpp + the generated sources, linked to nwiiruntime. Turn it
    # into libgame.so once that directory is done: main.cpp moves to the
    # runtime, the ABI entry point comes in, and it links the runtime's
    # shared library instead of the static one.
    function(nwii_split_game_target)
        set(game "${CMAKE_PROJECT_NAME}")
        if(NOT TARGET "${game}")
            message(FATAL_ERROR "NWII_SPLIT_GAME: no target ${game}")
        endif()
        # Exports written by a current nWiiRecomp already declare libgame.so
        # themselves (NWII_GAME_SPLIT); only older ones need the rewrite.
        get_target_property(already "${game}" NWII_GAME_SPLIT)
        if(already)
            return()
        endif()
        get_target_property(sources "${game}" SOURCES)
        list(FILTER sources EXCLUDE REGEX "(^|/)nWiiRuntime/src/core/main\\.cpp$")
        list(APPEND sources "${NWII_RUNTIME_DIR}/src/game_abi/game_entry.cpp")
        set_property(TARGET "${game}" PROPERTY SOURCES ${sources})
        set_property(TARGET "${game}" PROPERTY LINK_LIBRARIES nwiiruntime_game_sdk)
        set_target_properties("${game}" PROPERTIES OUTPUT_NAME game)
        target_link_options("${game}" PRIVATE -Wl,-Bsymbolic
            "-Wl,--version-script=${NWII_RUNTIME_DIR}/src/game_abi/game_exports.map")
        set_property(TARGET "${game}" APPEND PROPERTY LINK_DEPENDS
            "${NWII_RUNTIME_DIR}/src/game_abi/game_exports.map")
        message(STATUS "NWII_SPLIT_GAME: ${game} -> libgame.so, runtime -> libnwiiruntime.so")
    endfunction()
    cmake_language(DEFER DIRECTORY "${CMAKE_SOURCE_DIR}" CALL nwii_split_game_target)
endif()

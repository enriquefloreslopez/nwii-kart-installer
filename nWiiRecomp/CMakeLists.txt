cmake_minimum_required(VERSION 3.20)

# Standalone build of the tool chain (configure this directory directly, e.g.
# for Android arm64: the installer app links nwiitools and calls
# nwii_recompile/nwii_postprocess in process). Inside the repository's
# top-level build it reuses the targets defined there.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(nWiiTools LANGUAGES C CXX)
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
    include(FetchContent)
    FetchContent_Declare(
        tomlplusplus
        GIT_REPOSITORY https://github.com/marzer/tomlplusplus.git
        GIT_TAG        v3.4.0
    )
    FetchContent_MakeAvailable(tomlplusplus)
    set(NWII_STANDALONE ON)
else()
    set(CMAKE_CXX_STANDARD 20)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(NWII_STANDALONE OFF)
endif()

# The runtime's DOL/REL loader without the rest of the runtime: linking the
# whole nwiiruntime pulled in objects that need the game's globals (g_mmu,
# g_ctx_ptr), so the host nwiirecomp no longer linked.
set(NWII_RT "${CMAKE_CURRENT_SOURCE_DIR}/../nWiiRuntime")
add_library(nwiiloader STATIC "${NWII_RT}/src/core/loader.cpp" "${NWII_RT}/src/core/config.cpp")
target_include_directories(nwiiloader PUBLIC "${NWII_RT}/include")
target_link_libraries(nwiiloader PUBLIC tomlplusplus::tomlplusplus)
set(NWII_LOADER_LIB nwiiloader)
if(NWII_STANDALONE)
    add_subdirectory(../nWiiAnalyzer nWiiAnalyzer)
endif()

# Post-export passes (C++ port of tools/postprocess.py).
add_library(nwiipostprocess_lib STATIC
    src/postprocess/gpr_locals.cpp
    src/postprocess/lazy_flush.cpp
    src/postprocess/passes.cpp
    src/postprocess/postprocess.cpp
)
target_include_directories(nwiipostprocess_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(nwiipostprocess_lib PUBLIC tomlplusplus::tomlplusplus)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(nwiipostprocess_lib PUBLIC Threads::Threads)
endif()

add_executable(nwiipostprocess src/postprocess/main.cpp)
target_link_libraries(nwiipostprocess PRIVATE nwiipostprocess_lib)

# Analyzer + recompiler (nwii_recompile).
add_library(nwiirecomp_lib STATIC
    src/recompiler.cpp
    src/symbols.cpp
    src/api.cpp
)
target_include_directories(nwiirecomp_lib PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/../nWiiAnalyzer/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../nWiiRuntime/include
)
target_link_libraries(nwiirecomp_lib PUBLIC ${NWII_LOADER_LIB} nwiianalyzer nwiipostprocess_lib
                      tomlplusplus::tomlplusplus)

add_executable(nwiirecomp "src/main.cpp")
target_link_libraries(nwiirecomp PRIVATE nwiirecomp_lib)

# Texture pack generator (nwii_build_texpack; C++ port of tools/texpack/*.py
# and local/texwork/upscale3d.py). Encodes with ARM's astc-encoder (Apache-2.0,
# official 5.7.1 release, core library only). Off in the repository's
# top-level build so that one does not download astcenc.
option(NWII_TEXPACK "Build the texture pack generator" ${NWII_STANDALONE})
if(NWII_TEXPACK)
    include(FetchContent)
    set(ASTCENC_CLI OFF CACHE BOOL "" FORCE)
    set(ASTCENC_WERROR OFF CACHE BOOL "" FORCE)
    set(ASTCENC_UNITTEST OFF CACHE BOOL "" FORCE)
    set(ASTCENC_SHAREDLIB OFF CACHE BOOL "" FORCE)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
        set(ASTCENC_ISA_NEON ON CACHE BOOL "" FORCE)
        set(NWII_ASTCENC_TARGET astcenc-neon-static)
    else()
        set(ASTCENC_ISA_SSE41 ON CACHE BOOL "" FORCE)
        set(NWII_ASTCENC_TARGET astcenc-sse4.1-static)
    endif()
    FetchContent_Declare(
        astcenc
        URL      https://github.com/ARM-software/astc-encoder/archive/refs/tags/5.7.1.tar.gz
        URL_HASH SHA256=37ff3928c4c156fb3ac0d1adb5df144ff9c5cdbc8a8e1ffeb20229cc7f35c767
    )
    FetchContent_MakeAvailable(astcenc)
    set_target_properties(${NWII_ASTCENC_TARGET} PROPERTIES POSITION_INDEPENDENT_CODE ON)

    # stb_truetype (Xbox icon text) and stb_image (PNG assets), public domain.
    set(NWII_STB_DIR "${CMAKE_CURRENT_BINARY_DIR}/stb")
    set(NWII_STB_COMMIT 21866938dc8288aec83f31bb02e655a0d3847cd7)
    foreach(pair "stb_truetype.h;428cfe93520f2aed5e413a220b0db5bba5b17e2ebe5a64e4a8efa9eeeb67ec5f"
                 "stb_image.h;dfc2aadda6295f67f677587773f25e5bf8c8ad427ed0db7c518525c91e72e020")
        list(GET pair 0 f)
        list(GET pair 1 h)
        if(NOT EXISTS "${NWII_STB_DIR}/${f}")
            file(DOWNLOAD "https://raw.githubusercontent.com/nothings/stb/${NWII_STB_COMMIT}/${f}"
                 "${NWII_STB_DIR}/${f}" EXPECTED_HASH SHA256=${h} TLS_VERIFY ON)
        endif()
    endforeach()

    # Embedded Roboto Bold (Apache-2.0, third_party/roboto) for the Xbox labels.
    set(NWII_FONT_INC "${NWII_STB_DIR}/roboto_bold.inc")
    set(NWII_FONT_TTF "${CMAKE_CURRENT_SOURCE_DIR}/third_party/roboto/Roboto-Bold.ttf")
    if(NOT EXISTS "${NWII_FONT_INC}" OR "${NWII_FONT_TTF}" IS_NEWER_THAN "${NWII_FONT_INC}")
        file(READ "${NWII_FONT_TTF}" _hex HEX)
        string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _hex "${_hex}")
        file(WRITE "${NWII_FONT_INC}" "${_hex}\n")
    endif()

    add_library(nwiitexpack_lib STATIC
        src/texpack/core.cpp
        src/texpack/race.cpp
        src/texpack/ui.cpp
        src/texpack/xbox.cpp
        src/texpack/xbox_body.cpp
        src/texpack/texpack.cpp
        src/texpack/overrides.cpp
    )
    target_include_directories(nwiitexpack_lib PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        PRIVATE ${NWII_STB_DIR})
    target_link_libraries(nwiitexpack_lib PUBLIC nwiipostprocess_lib ${NWII_ASTCENC_TARGET}
                          tomlplusplus::tomlplusplus)

    add_executable(nwiitexpack src/texpack/main.cpp)
    target_include_directories(nwiitexpack PRIVATE ${NWII_STB_DIR})
    target_link_libraries(nwiitexpack PRIVATE nwiitexpack_lib)
    if(WIN32)
        target_link_libraries(nwiitexpack PRIVATE psapi)
    endif()
endif()

# One shared library with the C API (include/nwii/nwii_tools.h) for the app.
if(NWII_STANDALONE AND NOT WIN32)
    set(NWII_TOOLS_WHOLE nwiirecomp_lib nwiipostprocess_lib)
    if(NWII_TEXPACK)
        list(APPEND NWII_TOOLS_WHOLE nwiitexpack_lib)
    endif()
    add_library(nwiitools SHARED src/tools_so.cpp)
    target_link_libraries(nwiitools PRIVATE
        -Wl,--whole-archive ${NWII_TOOLS_WHOLE} -Wl,--no-whole-archive
        nwiianalyzer ${NWII_LOADER_LIB} tomlplusplus::tomlplusplus)
    if(NWII_TEXPACK)
        target_link_libraries(nwiitools PRIVATE ${NWII_ASTCENC_TARGET})
    endif()
endif()

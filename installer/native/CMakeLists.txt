# On-device build driver (installer phase 4). Android only (NDK):
#   cmake -G Ninja -S installer/native -B build-android-installer \
#     -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DCMAKE_BUILD_TYPE=Release
# nwiibuild: static library for the app (C API in nwii_build.h).
# nwtc_buildcli: test harness, packaged as lib/arm64-v8a/libnwtc_buildcli.so.
cmake_minimum_required(VERSION 3.20)
project(nwii_installer_native CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(nwiibuild STATIC nwii_build.cpp)
target_include_directories(nwiibuild PUBLIC . ${CMAKE_CURRENT_SOURCE_DIR}/../../nWiiRuntime/include)
target_link_libraries(nwiibuild PUBLIC z dl)

add_executable(nwtc_buildcli nwii_build_cli.cpp)
target_link_libraries(nwtc_buildcli PRIVATE nwiibuild)
target_link_options(nwtc_buildcli PRIVATE -static-libstdc++)
# Packaged as a "library" so the APK installer extracts it to nativeLibraryDir.
set_target_properties(nwtc_buildcli PROPERTIES OUTPUT_NAME libnwtc_buildcli.so SUFFIX "")

# libnwinstaller.so: JNI of the installer app (org.nwiirecomp.installer.Native).
# Disc probe/extraction (the runtime's RVZ reader + the ISO reader, zstd
# decompression only), the build driver, and libnwiitools.so (recompiler,
# postprocess, texture pack) linked as a shared library:
#   -DNWII_TOOLS_SO=<build-android-tools>/libnwiitools.so -DNWII_ZSTD_SRC=<zstd source>
set(NWII_RT_SRC ${CMAKE_CURRENT_SOURCE_DIR}/../../nWiiRuntime/src)
if(NWII_TOOLS_SO AND NWII_ZSTD_SRC)
    enable_language(C)
    file(GLOB NWII_ZSTD_SOURCES ${NWII_ZSTD_SRC}/lib/common/*.c ${NWII_ZSTD_SRC}/lib/decompress/*.c)
    add_library(nwinstaller SHARED
        nwii_installer_jni.cpp
        ${NWII_RT_SRC}/install/rvz_reader.cpp
        ${NWII_RT_SRC}/install/iso_reader.cpp
        ${NWII_RT_SRC}/install/disc_installer.cpp
        ${NWII_ZSTD_SOURCES})
    target_compile_definitions(nwinstaller PRIVATE ZSTD_DISABLE_ASM)
    target_include_directories(nwinstaller PRIVATE ${NWII_ZSTD_SRC}/lib
        ${CMAKE_CURRENT_SOURCE_DIR}/../../nWiiRecomp/include)
    add_library(nwiitools SHARED IMPORTED)
    set_target_properties(nwiitools PROPERTIES IMPORTED_LOCATION ${NWII_TOOLS_SO} IMPORTED_NO_SONAME OFF)
    target_link_libraries(nwinstaller PRIVATE nwiibuild nwiitools log)
    target_link_options(nwinstaller PRIVATE -static-libstdc++ -Wl,--no-undefined)
endif()

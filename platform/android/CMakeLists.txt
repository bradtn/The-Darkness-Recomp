# Android counterpart of DarkMacPlatform (cmake/MacOS.cmake): Win32/XAudio2/
# XInput stand-ins over Bionic, AAudio and the app shell's input bridge.
# The root project enables CXX only; the vendored SHA-256 and AES are C.
enable_language(C)
add_library(DarkAndroidPlatform STATIC
    native_shim.cpp settings_shim.cpp audio_driver.cpp
    "${PROJECT_SOURCE_DIR}/third_party/sha256/sha256.c"
    "${PROJECT_SOURCE_DIR}/third_party/tiny-aes/aes.c")
target_include_directories(DarkAndroidPlatform PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${PROJECT_SOURCE_DIR}/third_party/sha256"
    "${PROJECT_SOURCE_DIR}/third_party/tiny-aes"
    "${PROJECT_SOURCE_DIR}")
# tiny-AES: the XEX loader needs AES-128 CBC only (BCryptDecrypt).
target_compile_definitions(DarkAndroidPlatform PRIVATE AES128=1 CBC=1 ECB=0 CTR=0)

# macOS compiles audio_driver.mm inside DarkRuntime because it #includes
# runtime/native/audio_driver.cpp. Here it lives in the platform library, so
# give that one file DarkRuntime's flags and the generated AOT headers.
set_source_files_properties(audio_driver.cpp PROPERTIES
    COMPILE_OPTIONS "-ffp-model=strict;-ffp-contract=off"
    COMPILE_DEFINITIONS "NOMINMAX;WIN32_LEAN_AND_MEAN;_CRT_SECURE_NO_WARNINGS;DARK_STALL_PROFILER=$<BOOL:${DARK_STALL_PROFILER}>")
target_include_directories(DarkAndroidPlatform PRIVATE "${PROJECT_SOURCE_DIR}/runtime/native")

find_package(Threads REQUIRED)
# DarkRecompPPC supplies the generated ppc_*.h include dirs for audio_driver.cpp.
# The runtime symbols that file references come from DarkRuntime, which links
# this library; lld resolves the archive cycle regardless of order.
target_link_libraries(DarkAndroidPlatform PUBLIC DarkRecompPPC Threads::Threads aaudio log android atomic dl)

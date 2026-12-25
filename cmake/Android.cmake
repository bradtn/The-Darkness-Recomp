# Native Android arm64 host. Mirrors cmake/MacOS.cmake; Windows stays in the root file.
# Configure with the NDK toolchain file:
#   cmake -S . -B build_android/arm64 -G Ninja \
#     -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake \
#     -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 -DANDROID_STL=c++_static \
#     -DDARK_GENERATED_DIR=$PWD/build_android/generated -DCMAKE_BUILD_TYPE=Release
if(NOT ANDROID_ABI STREQUAL "arm64-v8a")
    message(FATAL_ERROR "DarkRecomp for Android supports arm64-v8a only (ANDROID_ABI=${ANDROID_ABI}).")
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
find_package(Python3 3.11 REQUIRED COMPONENTS Interpreter)
find_package(Threads REQUIRED)
include(CTest)
set(DARK_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated" CACHE PATH "Verified AOT output")
set(DARK_STALL_PROFILER OFF CACHE BOOL "Enable runtime stall profiler")
set(DARK_XMA_ROOT "${CMAKE_SOURCE_DIR}/build_android/deps/ffmpeg-darkxma" CACHE PATH "Native patched XMA codec (arm64 Android)")
set(DARK_SIMDE "${CMAKE_SOURCE_DIR}/refs/UnleashedRecomp/tools/XenonRecomp/thirdparty/simde")
option(DARK_ANDROID_RUNTIME_ONLY "Build the translation and runtime libraries without the app or renderer" OFF)

# Shared runtime switches: the POSIX host branches that macOS introduced.
add_compile_definitions(DARK_HOST_POSIX=1)
# Guest loads skip the null/MMIO range check; the host maps zero pages there.
add_compile_definitions(DARK_GUEST_ZERO_PAGES=1)
# Record guest lock and event operations in memory; printed on a deadlock or crash.
add_compile_definitions(DARK_GUEST_LOCK_TRACE=1)
# The NDK makes -Wformat-security an error; the diagnostics print fixed
# internal format tables, which macOS and Windows already accept.
add_compile_options(-Wno-error=format-security)
# Every device that runs this (Vulkan 1.3, 2019+ Snapdragon/Dimensity/Tensor)
# is ARMv8.2-A or newer. Targeting it inlines LSE atomics instead of the
# baseline's outlined __aarch64_* helper calls, which showed up in profiles of
# every hot thread (shared_ptr counts, guest atomics).
add_compile_options(-march=armv8.2-a -fno-semantic-interposition)
# Bind calls inside libdarkrecomp.so directly instead of through the PLT.
add_link_options(-Wl,-Bsymbolic)
# Optimise across files at the link, so the runtime, the renderer and the import
# thunks inline into each other. Weak translated functions keep their overrides:
# the linker resolves those before anything is inlined. The cache only makes
# later links faster.
option(DARK_ANDROID_LTO "ThinLTO for the Android libraries (Release only)" ON)
if(DARK_ANDROID_LTO AND CMAKE_BUILD_TYPE STREQUAL "Release")
    set(DARK_LTO_JOBS 16 CACHE STRING "ThinLTO link threads")
    add_compile_options(-flto=thin)
    add_link_options(-flto=thin -fuse-ld=lld -Wl,--lto-O3 "-Wl,--thinlto-jobs=${DARK_LTO_JOBS}"
        "-Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/lto-cache")
endif()

set(ENV{DARK_HOST_PROFILE} android)
execute_process(COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/recompile.py"
    --output "${DARK_GENERATED_DIR}" --verify RESULT_VARIABLE DARK_AOT_STATUS)
if(NOT DARK_AOT_STATUS EQUAL 0)
    message(FATAL_ERROR "AOT verification failed. Run tools/build_android.sh to generate the translation.")
endif()
include("${DARK_GENERATED_DIR}/sources.cmake")
add_custom_target(VerifyAOT
    COMMAND "${CMAKE_COMMAND}" -E env DARK_HOST_PROFILE=android
        "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/recompile.py"
        --output "${DARK_GENERATED_DIR}" --verify VERBATIM)
add_library(DarkRecompPPC STATIC ${DARK_PPC_SOURCES})
add_dependencies(DarkRecompPPC VerifyAOT)
target_include_directories(DarkRecompPPC PUBLIC "${DARK_GENERATED_DIR}" "${DARK_SIMDE}")
target_compile_options(DarkRecompPPC PRIVATE -ffp-model=strict -ffp-contract=off -Wno-ignored-attributes)
target_compile_definitions(DarkRecompPPC PUBLIC DARK_NATIVE_SSSE3=0)

add_subdirectory(platform/android)

add_library(DarkXmaRaw STATIC runtime/native/xma_raw_decoder.cpp)
target_include_directories(DarkXmaRaw PRIVATE "${DARK_XMA_ROOT}/include")
target_link_libraries(DarkXmaRaw PUBLIC "${DARK_XMA_ROOT}/lib/libavcodec.a" "${DARK_XMA_ROOT}/lib/libavutil.a")

add_library(DarkRuntime STATIC
    runtime/native/runtime.cpp runtime/native/kernel.cpp runtime/native/dispatcher.cpp
    runtime/native/filesystem.cpp runtime/native/storage.cpp runtime/native/guest_runner.cpp
    runtime/native/input.cpp runtime/native/xma_bridge.cpp
    runtime/native/xex_image.cpp runtime/native/native_menu_assets.cpp
    runtime/native/language_settings.cpp runtime/native/xma_source_probe.cpp runtime/native/video_mods.cpp
    runtime/native/native_menu_text.cpp runtime/native/achievements.cpp runtime/native/achievements_catalog.cpp
    runtime/native/fov_settings.cpp runtime/native/fov_camera.cpp
    runtime/native/draw_distance.cpp runtime/native/movement.cpp runtime/native/movement_settings.cpp
    runtime/native/developer_combat.cpp runtime/native/dualsense_controller.cpp
    runtime/native/graphics_settings.cpp runtime/native/video_settings_menu.cpp
    runtime/native/mouse_look.cpp runtime/native/menu_pointer.cpp runtime/native/keyboard_bindings.cpp
    runtime/native/keyboard_menu.cpp runtime/native/keyboard_menu_guest.cpp runtime/native/controller_layout.cpp
    runtime/native/developer_tools.cpp runtime/native/developer_player.cpp
    runtime/native/developer_missions.cpp runtime/native/developer_invincibility.cpp
    runtime/native/developer_player_lookup.cpp runtime/native/developer_update.cpp
    runtime/native/developer_noclip.cpp runtime/native/developer_darkness.cpp
    runtime/native/developer_weapon_assets.cpp runtime/native/stall_profiler.cpp
    runtime/native/observer_cpu_diagnostic.cpp
    runtime/native/main_world_cpu_diagnostic.cpp
    runtime/native/guest_thread_dispatch_trace.cpp
    runtime/native/guest_lock_trace.cpp
    runtime/native/application_thread_qos.cpp
    runtime/native/render_frame_witness.cpp
    renderer/engine/render_trace.cpp renderer/engine/stored_geometry.cpp renderer/engine/scene_work.cpp
    renderer/metal/capture/world_mesh.cpp renderer/engine/engine_transforms.cpp
    renderer/engine/engine_texture_constants.cpp renderer/engine/engine_vertex_descriptor.cpp
    renderer/engine/engine_palette.cpp renderer/engine/engine_vertex_program.cpp
    renderer/metal/capture/simple_mesh.cpp renderer/engine/subtitle_font.cpp)
target_include_directories(DarkRuntime PRIVATE "${CMAKE_SOURCE_DIR}/third_party/stb")
target_include_directories(DarkRuntime PUBLIC "${CMAKE_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/native_assets")
target_compile_options(DarkRuntime PRIVATE -ffp-model=strict -ffp-contract=off)
target_compile_definitions(DarkRuntime PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN
    _CRT_SECURE_NO_WARNINGS DARK_STALL_PROFILER=$<BOOL:${DARK_STALL_PROFILER}>)
target_link_libraries(DarkRuntime PUBLIC DarkRecompPPC DarkAndroidPlatform DarkXmaRaw)

include("${CMAKE_SOURCE_DIR}/cmake/RustMovement.cmake")

# Native assets: shaders, menu text and the video menu. No icon or Info.plist on Android.
set(DARK_MENU_TEXT_HEADER "${CMAKE_BINARY_DIR}/native_assets/native_menu_text.generated.h")
set(DARK_VIDEO_MENU "${CMAKE_BINARY_DIR}/native_assets/CubeWnd.pc.xcr")
set(DARK_VIDEO_MENU_RUSSIAN "${CMAKE_BINARY_DIR}/native_assets/CubeWnd.pc.ru.xcr")
set(DARK_VIDEO_ARCHIVE "${CMAKE_BINARY_DIR}/native_assets/GameContext_Create.pc.xdf")
set(DARK_NATIVE_ASSETS_MANIFEST "${CMAKE_BINARY_DIR}/native_assets.manifest.json")
set(DARK_SHADER_DIR "${CMAKE_BINARY_DIR}/native_shaders")
set(DARK_SHADER_HEADERS
    "${DARK_SHADER_DIR}/engine_vertex_template.generated.h"
    "${DARK_SHADER_DIR}/engine_world_template.generated.h"
    "${DARK_SHADER_DIR}/engine_world_fragments.generated.h"
    "${DARK_SHADER_DIR}/engine_world_fragment_bindings.generated.h")
add_custom_target(VerifyNativeAssets
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tools/verify_native_assets.py"
        --root "${CMAKE_SOURCE_DIR}" --build "${CMAKE_BINARY_DIR}" --groups shaders,menu_text,video_menu
    BYPRODUCTS "${DARK_NATIVE_ASSETS_MANIFEST}" "${DARK_MENU_TEXT_HEADER}" ${DARK_SHADER_HEADERS}
        "${DARK_VIDEO_MENU}" "${DARK_VIDEO_MENU_RUSSIAN}" "${DARK_VIDEO_ARCHIVE}" "${DARK_VIDEO_MENU}.source.sha256"
    VERBATIM)
add_custom_target(NativeShaders)
add_dependencies(NativeShaders VerifyNativeAssets)
add_dependencies(DarkRuntime VerifyNativeAssets)
target_include_directories(DarkRuntime PRIVATE "${DARK_SHADER_DIR}")

if(NOT DARK_ANDROID_RUNTIME_ONLY)
    add_subdirectory(renderer/vulkan)
    if(EXISTS "${CMAKE_SOURCE_DIR}/app/android/CMakeLists.txt")
        add_subdirectory(app/android)
    endif()
endif()

# Headless device probe: the runtime with no renderer (tools/android/runtime_probe.cpp).
add_executable(DarkRuntimeProbe tools/android/runtime_probe.cpp
    app/windows/display_settings.cpp app/windows/keyboard_settings.cpp app/windows/mouse_settings.cpp
    runtime/native/application_poll.cpp runtime/native/light_flicker.cpp)
target_link_libraries(DarkRuntimeProbe PRIVATE DarkRuntime)
target_link_options(DarkRuntimeProbe PRIVATE -static-libstdc++ -Wl,--no-undefined)

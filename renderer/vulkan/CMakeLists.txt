# Vulkan renderer for the Android arm64 host (also builds on Linux for
# syntax and shader checks). Same shader toolchain pins as renderer/metal,
# with the GLSL backend standing in for MSL: SPIRV-Cross is used only for
# reflection here, and SPIR-V goes straight to the driver.
include(FetchContent)
set(ENABLE_OPT ON CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(ENABLE_HLSL ON CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_SPVREMAPPER OFF CACHE BOOL "" FORCE)
set(ENABLE_CTEST OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_CLI OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_GLSL ON CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_MSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_CPP OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_REFLECT OFF CACHE BOOL "" FORCE)
set(SPIRV_CROSS_ENABLE_C_API OFF CACHE BOOL "" FORCE)
FetchContent_Declare(dark_spirv_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git
    GIT_TAG 2a611a970fdbc41ac2e3e328802aed9985352dca
    GIT_SHALLOW FALSE)
FetchContent_Declare(dark_spirv_tools
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Tools.git
    GIT_TAG 33e02568181e3312f49a3cf33df470bf96ef293a
    GIT_SHALLOW FALSE)
FetchContent_Declare(dark_glslang
    GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
    GIT_TAG 8a85691a0740d390761a1008b4696f57facd02c4
    GIT_SHALLOW FALSE)
FetchContent_Declare(dark_spirv_cross
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Cross.git
    GIT_TAG d8e3e2b141b8c8a167b2e3984736a6baacff316c
    GIT_SHALLOW FALSE)
FetchContent_Declare(dark_vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG v1.3.296
    GIT_SHALLOW TRUE)
# Reuse bootstrap downloads while keeping clean builds reproducible.
foreach(dep IN ITEMS spirv-headers spirv-tools glslang spirv-cross vulkan-headers)
    string(TOUPPER "DARK_${dep}" variable)
    string(REPLACE "-" "_" variable "${variable}")
    if(EXISTS "${CMAKE_BINARY_DIR}/deps/${dep}/CMakeLists.txt")
        set(FETCHCONTENT_SOURCE_DIR_${variable} "${CMAKE_BINARY_DIR}/deps/${dep}")
    endif()
endforeach()
FetchContent_MakeAvailable(dark_spirv_headers)
set(SPIRV-Headers_SOURCE_DIR "${dark_spirv_headers_SOURCE_DIR}")
FetchContent_MakeAvailable(dark_spirv_tools dark_glslang dark_spirv_cross dark_vulkan_headers)

add_library(DarkVulkan STATIC engine_preview_vulkan.cpp shader_translation_vulkan.cpp)
target_compile_features(DarkVulkan PUBLIC cxx_std_20)
# ENABLE_HLSL exposes glslang's HLSL entry points in its public headers.
target_compile_definitions(DarkVulkan PRIVATE ENABLE_HLSL=1 DARK_VULKAN_SPIRV_VALIDATE=1)
# Translation cache key: the translator source and this file (which pins the
# glslang/SPIRV-Tools versions). Either changing re-translates every shader.
file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/shader_translation_vulkan.cpp" dark_translator_source_hash)
file(SHA256 "${CMAKE_CURRENT_LIST_FILE}" dark_translator_pins_hash)
string(SHA256 dark_translator_hash "${dark_translator_source_hash}${dark_translator_pins_hash}")
string(SUBSTRING "${dark_translator_hash}" 0 16 dark_translator_hash)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS shader_translation_vulkan.cpp)
target_compile_definitions(DarkVulkan PRIVATE DARK_SHADER_TRANSLATOR_HASH="${dark_translator_hash}")
target_include_directories(DarkVulkan PUBLIC "${PROJECT_SOURCE_DIR}" PRIVATE "${CMAKE_BINARY_DIR}/native_shaders")
target_link_libraries(DarkVulkan PRIVATE glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits
    spirv-cross-core SPIRV-Tools-static)
if(ANDROID)
    # The NDK sysroot ships libvulkan; headers come from the pinned
    # Vulkan-Headers so 1.3 dynamic rendering is declared on API 29.
    target_link_libraries(DarkVulkan PRIVATE Vulkan::Headers vulkan android)
else()
    find_package(Vulkan REQUIRED)
    target_link_libraries(DarkVulkan PRIVATE Vulkan::Headers Vulkan::Vulkan)
endif()
target_link_libraries(DarkVulkan PUBLIC DarkRuntime)
if(DEFINED DARK_SHADER_HEADERS)
    target_sources(DarkVulkan PRIVATE ${DARK_SHADER_HEADERS})
endif()
if(TARGET NativeShaders)
    add_dependencies(DarkVulkan NativeShaders)
endif()

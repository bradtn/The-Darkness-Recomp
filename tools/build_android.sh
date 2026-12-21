#!/bin/bash
# Build the PowerPC translation and the native arm64 Android libraries on a Linux host.
# Requires: clang, CMake 3.24+, Ninja, Python 3.11+, Rust with the aarch64-linux-android
# target, and ANDROID_NDK_HOME pointing at NDK r27 or newer. The supported game dump
# must already be in Darkness/ (default.xex, Content, System).
set -euo pipefail
project_root="$(cd "$(dirname "$0")/.." && pwd)"
cd "$project_root"

jobs=$(( $(nproc) / 2 > 1 ? $(nproc) / 2 : 1 ))
build_type=Release
generate_only=0
runtime_only=1
while [[ $# -gt 0 ]]; do
    case "$1" in
        --jobs) jobs="${2:?--jobs requires a positive integer}"; shift 2 ;;
        --debug) build_type=Debug; shift ;;
        --generate-only) generate_only=1; shift ;;
        --with-app) runtime_only=0; shift ;;
        --help)
            echo "Usage: tools/build_android.sh [--jobs N] [--debug] [--generate-only] [--with-app]"
            exit 0 ;;
        *) echo "Unknown option: $1" >&2; exit 2 ;;
    esac
done
: "${ANDROID_NDK_HOME:?Set ANDROID_NDK_HOME to the NDK root}"
toolchain="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake"
[[ -f "$toolchain" ]] || { echo "No NDK toolchain file at $toolchain" >&2; exit 1; }
python=$(command -v python3)
"$python" -c 'import sys; sys.exit(sys.version_info < (3, 11))' || { echo "Python 3.11+ required" >&2; exit 1; }

build="$project_root/build_android"
generator_root="$project_root/refs/UnleashedRecomp/tools/XenonRecomp"
host_options=(-G Ninja -DCMAKE_POLICY_VERSION_MINIMUM=3.5 "-DCMAKE_BUILD_TYPE=$build_type"
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)

echo "== host generator"
"$python" tools/setup_generator.py
cmake -S "$generator_root" -B "$build/generator" "${host_options[@]}" >/dev/null
cmake --build "$build/generator" --target XenonRecomp --parallel "$jobs"

echo "== translation (android profile)"
DARK_HOST_PROFILE=android "$python" tools/recompile.py --output "$build/generated" \
    --generator "$build/generator/XenonRecomp/XenonRecomp"
[[ "$generate_only" == 1 ]] && exit 0

echo "== XMA codec (arm64 Android)"
DARK_ANDROID_NDK="$ANDROID_NDK_HOME" "$python" tools/build_xma_codec.py

echo "== arm64 configure + build"
cmake -S "$project_root" -B "$build/arm64" -G Ninja "-DCMAKE_BUILD_TYPE=$build_type" \
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-29 \
    -DANDROID_STL=c++_static "-DPython3_EXECUTABLE=$python" "-DDARK_GENERATED_DIR=$build/generated" \
    "-DDARK_ANDROID_RUNTIME_ONLY=$([[ $runtime_only == 1 ]] && echo ON || echo OFF)"
cmake --build "$build/arm64" --parallel "$jobs"

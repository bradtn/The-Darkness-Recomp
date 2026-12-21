#!/bin/bash
# Compile the smoke shaders to SPIR-V (glslangValidator), embed them, and cross-compile
# vulkan_smoke for arm64 Android. Output: build_android/vulkan_smoke/vulkan_smoke
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
out="$root/build_android/vulkan_smoke"; mkdir -p "$out"
: "${ANDROID_NDK_HOME:?}"
glslangValidator -V "$root/tools/android/smoke.vert" -o "$out/smoke.vert.spv"
glslangValidator -V "$root/tools/android/smoke.frag" -o "$out/smoke.frag.spv"
python3 - "$out" <<'PY'
import sys, pathlib, struct
out = pathlib.Path(sys.argv[1]); lines = ["#pragma once", "#include <cstdint>"]
for name in ("vert", "frag"):
    data = (out / f"smoke.{name}.spv").read_bytes()
    words = struct.unpack(f"<{len(data)//4}I", data)
    lines.append(f"static const uint32_t smoke_{name}_spv[] = {{" + ",".join(f"0x{w:08x}" for w in words) + "};")
(out / "smoke_shaders.h").write_text("\n".join(lines) + "\n")
PY
"$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/clang++" --target=aarch64-linux-android29 -std=c++20 -O2 \
    -I "$out" "$root/tools/android/vulkan_smoke.cpp" -lvulkan -static-libstdc++ -o "$out/vulkan_smoke"
ls -l "$out/vulkan_smoke"

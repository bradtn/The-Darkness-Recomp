# Android (arm64) port plan

Goal: run The Darkness Recomp natively on 64-bit Android handhelds (first targets:
AYN Thor, Snapdragon 8 Gen 2 / Adreno 740, Android 13; AYN Odin Portal 3), using the
same statically recompiled PowerPC code as the Windows and macOS builds, a Vulkan
renderer, and Android services for memory, threads, files, audio and input.

The macOS Apple Silicon port is the template. It already proves two things the Android
port depends on: the translated game code compiles and runs correctly on AArch64
(SIMDe/NEON, FPCR rounding), and the renderer is a swappable backend behind the shared
`renderer/engine` layer.

## Status

| Step | State |
|---|---|
| 0. Tooling runs on a Linux host (XEX decrypt, host profile override, `[android]` generator profile) | done |
| 0. Patched XenonRecomp built on Linux x86-64 | done |
| 0. Generator instruction regression suite cross-compiled for arm64 Android and run on an AYN Thor | done, 486 checks pass |
| 1. Translation generated with the `android` profile and compiled for arm64 with the NDK | done, 94 files, 0 errors |
| 2. `platform/android`: POSIX/Linux stand-ins for the Windows APIs the runtime uses | done; headless `DarkRuntimeProbe` links |
| 3. XMA codec (pinned FFmpeg) cross-built for `aarch64-linux-android` | done (part of `tools/build_android.sh`) |
| 4. `renderer/vulkan`: Vulkan 1.1 backend mirroring `renderer/metal` | done, lavapipe pixel checks pass; Vulkan smoke test passes on the Thor (Adreno 740, BC textures native) |
| 5. `app/android`: NativeActivity shell, gamepad, APK (`tools/android/package_apk.sh`, no Gradle) | boots to the 3D title screen at ~60 fps on a Snapdragon 8 Elite Gen 5 (Adreno 840); gamepad play untested |

Adreno notes: the driver rejects pipelines whose vertex inputs carry glslang's
bracketed HLSL debug names (`input.tex[0]`) when they reach a varying, so the
Vulkan backend strips OpName/OpMemberName before module creation. Android also
reports `VK_SUBOPTIMAL_KHR` every frame on a rotated panel with an identity
pre-transform; the backend keeps the swapchain. `smoke=shaders` builds every
world pipeline; `DARK_VULKAN_SPIRV_TEST=<dir>` builds each `vs-*.spv` there.

Shader caches (`files/shader_cache` in app storage): HLSL->SPIR-V translations
keyed by translator hash and source text, and the driver's VkPipelineCache in a
file named by vendor, device and driver version. Boot warm-up translates all
742 programs and compiles 644 representative pipelines: 6.8 s on the first
launch per driver on the Fold (Adreno 840), 0.08 s once cached.
`DARK_SKIP_SHADER_WARMUP=1` skips it.
| 6. Bundled Turnip driver option for Adreno (as UnleashedRecomp-Android does) | later |

## Layout

```
cmake/Android.cmake          Android target, included from the root CMakeLists when
                             CMAKE_SYSTEM_NAME is Android (mirrors cmake/MacOS.cmake)
platform/android/            windows.h-compatible shim for Bionic/Linux: memory, threads,
                             events, files, time, crypto (AES-128-CBC, SHA-256), input bridge,
                             AAudio audio driver behind the XAudio2 stand-in
renderer/vulkan/             EnginePreviewVulkan, same public surface as EnginePreviewMetal;
                             HLSL -> SPIR-V through glslang (no SPIRV-Cross stage needed)
app/android/                 NativeActivity entry, Gradle project, assets
tools/build_android.sh       host generator + translation + NDK cross build + APK
```

## Generator profile

The Android build uses the default profile in `config/darkness.toml`, with PPC
registers in C++ locals as on Windows. (Until build 49 it copied the macOS profile,
which keeps every register in `PPCContext`.) `[[android.extra_register_sync]]` adds
the VdSwap call, where the POSIX frame witness reads r25/r31. `tools/recompile.py` honours `DARK_HOST_PROFILE=android` so a Linux
host can generate for Android. The manifest records the profile; a build for one
profile never consumes another profile's output.

## Platform layer

`platform/macos/native_shim.mm` is a Windows-API-on-POSIX layer with a thin Apple
coating. The Android version keeps the same contract (`platform/macos/windows.h`,
`winternl.h`, `bcrypt.h`, `psapi.h`, `Xinput.h`, `xaudio2.h` are reused as-is or moved
to a shared `platform/posix` include directory) and replaces:

| macOS | Android |
|---|---|
| `mach_vm_*`, `mach_task_self`, `vm_region` | `mmap`/`mprotect`/`madvise`, `/proc/self/maps` only for diagnostics |
| `mach_absolute_time` | `clock_gettime(CLOCK_MONOTONIC)` |
| `thread_policy_set`, `pthread_set_qos_class_self_np` | `sched_setaffinity`/`setpriority`, big-core affinity for the engine threads |
| `pthread_threadid_np` | `gettid()` |
| CommonCrypto `CCCrypt` AES | vendored public-domain AES-128-CBC (tiny-AES-c) |
| `CC_SHA256` | vendored SHA-256 |
| `GCController` | `AInputEvent` gamepad bridge fed from the NativeActivity input queue, with XInput mapping |
| `AudioQueue` | AAudio (low-latency stream, 48 kHz, stereo; fall back to OpenSL ES below API 26) |
| `NSLocale` | `AConfiguration_getLanguage` |
| `_dyld_get_image_name` | `/proc/self/exe`, package data directory from the activity |

Guest memory: the runtime reserves the 4 GB guest address space with
`VirtualAlloc(MEM_RESERVE)`; on Android this is `mmap(PROT_NONE, MAP_NORESERVE)` and
Android 10+ allows it. The physical-alias path (`VirtualAlloc2`/`MapViewOfFile3`) is
Windows-only; Android takes the macOS path.

Files: the game folder is user-selected. Phase 5 uses the app's external files
directory (`Android/data/<package>/files/Darkness`) or a SAF tree copied in by the
launcher, the same approach UnleashedRecomp-Android takes. The runtime only sees POSIX
paths.

## Renderer

`renderer/metal/engine_preview_metal.mm` (about 7k lines) encodes the engine's
captured draws (`WorldDraw`, `SimpleMesh`, clears, resolves, textures) into Metal.
The Vulkan backend implements the same class surface (`render`, `copyToDisplay`,
`resizeRenderTarget`, `preloadImage`, `readPixels`, `timings`, `submitToGpu`,
`waitForGpu`, ...) on Vulkan 1.1 with dynamic rendering where available:

- Shaders: the existing HLSL templates (`tools/compile_*_template.py`) go through
  glslang to SPIR-V directly. The Metal path's SPIRV-Cross MSL stage and its
  "contract-off helpers" lowering are not needed.
- Textures: Adreno 740 samples BC1/BC3 natively (checked on the Thor); keep the CPU RGBA8 decode (as the
  Metal path already can) as the fallback for GPUs without BC support.
- Depth/stencil: `D24S8` or `D32S8` by capability.
- Present: `VK_KHR_android_surface` swapchain on the NativeActivity window, triple
  buffered, FIFO.
- Driver: stock `vulkan.adreno.so` first. A bundled Turnip loaded through
  libadrenotools is an option once the game renders.

## Audio

`runtime/native/xma_raw_decoder.cpp` links the pinned, patched FFmpeg
(`tools/build_xma_codec.py`). Add an Android configure branch:
`--target-os=android --arch=aarch64 --cc=<ndk clang> --enable-cross-compile` with the
same decoder-only feature set, static libs.

## App shell

NativeActivity + a minimal Kotlin launcher activity for the folder picker, settings INI
and driver choice. `android:extractNativeLibs` on, arm64-v8a only, minSdk 29. Gamepad
only at first; touch controls are out of scope.

## Build host

Everything builds in a Linux container with NDK r27, clang, CMake 3.31, Ninja,
Python 3.11 and Rust (`aarch64-linux-android` target for `runtime/movement`). The
translation step runs on the x86-64 host; only the generated C++ and the runtime are
cross-compiled. Expect the first full arm64 compile of the translation to take a while
and a lot of RAM; use `-j` below the core count.

## References

- [UnleashedRecomp-Android](https://github.com/SansNope/UnleashedRecomp-Android): Android
  platform layer, bundled Turnip profiles, SDL gamepad, APK project (GPL-3.0).
- [XRecomp](https://github.com/MisterAlex95/Xrecomp): generic console runtime on Android
  handhelds, Xbox 360 kernel HLE notes (MIT).
- [ForzaHorizon2Recomp-Android](https://github.com/deivid22srk/ForzaHorizon2Recomp-Android):
  XenosRecomp to SPIR-V shader path, AAudio (MIT).

# Vulkan renderer (Android arm64)

`EnginePreviewVulkan` is the Vulkan port of `renderer/metal/EnginePreviewMetal`.
It has the same public surface, the same diagnostic structs (`preview_types.h`,
still named `Metal*` so callers stay shared) and the same pixel semantics. The
original HLSL world shaders go through glslang to SPIR-V and straight to the
driver; SPIRV-Cross is used only for reflection.

Requirements: Vulkan 1.3 (dynamic rendering, extended dynamic state).
Optional features are used when present: `textureCompressionBC`,
`samplerAnisotropy`, `shaderClipDistance`, `occlusionQueryPrecise`,
`samplerMirrorClampToEdge`. The 1.3 entry points are loaded with
`vkGetDeviceProcAddr`, because Android's `libvulkan.so` exports only the 1.1
core to API 29 binaries.

## Files

| File | Purpose |
|---|---|
| `engine_preview_vulkan.{h,cpp}` | Renderer: device, allocator, frames, passes, world/simple draws, present |
| `shader_translation_vulkan.{h,cpp}` | HLSL to SPIR-V, reflection, decoration patching |
| `native_shaders_glsl.h` | GLSL 450 ports of the Metal `nativeShaders` library |
| `preview_types.h` | Diagnostic structs shared with the Metal API |

## Metal to Vulkan mapping

| Metal | Vulkan |
|---|---|
| Render command encoder | `vkCmdBeginRendering` instance (`Pass`), reused for matching attachments |
| Load/store actions | `loadOp` CLEAR/LOAD/DONT_CARE, `storeOp` STORE |
| Depth/stencil state objects | Extended dynamic state, set only when changed |
| `setCullMode`, `setFrontFacingWinding`, `setDepthBias` | Dynamic state; winding names map directly |
| Viewport (y down, clip y up) | Negative-height viewport: clip space and `SV_Position` match Metal |
| `setVertexBytes`/`setFragmentBytes` | Per-frame host-visible ring, dynamic uniform offsets |
| Visibility result buffer | Occlusion query pool, one query per pass segment, summed at retirement |
| `CAMetalLayer` drawable | `VK_KHR_android_surface` swapchain; headless: offscreen RGBA8 image |
| Blit encoder | Upload command buffer submitted ahead of the frame (copies, mip blits) |
| `MTLPixelFormatRGBA16Float` / `Depth32Float_Stencil8` | `R16G16B16A16_SFLOAT` / `D32_SFLOAT_S8_UINT` (fallback `D24_UNORM_S8_UINT`) |
| `RGB10A2Unorm` | `A2B10G10R10_UNORM_PACK32` (red in the low bits, same packing) |
| `RGBA16Unorm` (resolve format 26) | `R16G16B16A16_UNORM` if renderable and filterable, else SFLOAT |
| `BC1_RGBA` / `BC3_RGBA` | `BC1_RGBA_UNORM_BLOCK` / `BC3_UNORM_BLOCK` |

## Bindings

HLSL registers are shifted by glslang so vertex and fragment cbuffers (both
start at `b0`) do not collide, then sampled resources move to set 1.

| HLSL | Stage | Set | Binding |
|---|---|---|---|
| `b0` bank `c[256]` | vertex | 0 | 0 |
| `b1` refs `uint4[9]` | vertex | 0 | 1 |
| `b2` depth range / prompt | vertex | 0 | 2 |
| `b3` user clip planes | vertex | 0 | 3 |
| `b4` cull first index | vertex | 0 | 4 |
| `b0` env `float4[256]` | fragment | 0 | 8 |
| `b1` sample scales | fragment | 0 | 9 |
| `b2` alpha test | fragment | 0 | 10 |
| `b3` color lookup / blur copy | fragment | 0 | 11 |
| `b4` bloom control | fragment | 0 | 12 |
| `b5` shadow control | fragment | 0 | 13 |
| `b6` LOD bias `float4[4]` | fragment | 0 | 14 |
| `t0..t15` | fragment | 1 | 16..31 (sampled images) |
| `t16`, `t17` (USER_CLIP 2) | vertex | 1 | 32, 33 (storage buffers) |
| `s0..s15` | fragment | 1 | 48..63 (samplers) |

Set 0 holds the twelve uniform buffers as `UNIFORM_BUFFER_DYNAMIC`, one set per
2 MB ring chunk, so a draw only passes twelve offsets. Devices with fewer than
twelve dynamic uniform buffers per set fall back to plain uniform buffers and a
set per draw. Set 1 is written only when a texture, sampler or cull buffer
changes. Unused slots hold a 1x1 black image and the default sampler.

Varyings: the vertex wrapper always writes `float4 tex[8] : TEXCOORD0` (unused
slots are zero) plus `COLOR0` when a fragment reads it, so the types match the
fragment `Fragment` struct location for location (tex 0..7, color 8).

Native passes use one layout: set 0 binding 0/1 combined image samplers,
binding 2 the display gamma ramp; 64 bytes of push constants replace
`setVertexBytes`/`setFragmentBytes` index 0.

## Frame model

- Two frames in flight (Metal allowed three). Each frame owns a fence, a main
  and an upload command buffer, descriptor pools, the uniform and staging
  rings, its query pools and a destruction list.
- `submit()` sends the upload buffer and the main buffer in one
  `vkQueueSubmit`; `retire()` reads fences, occlusion samples (divided by
  scale squared, as Metal) and GPU timestamps, then frees deferred objects.
- Image layouts and last access are tracked per image in recording order. A
  barrier is recorded only on a layout change or a write hazard, and always
  outside a render pass, so all sampled inputs are transitioned before a draw
  begins its pass.
- Memory comes from a block suballocator (64 MB blocks, separate pools for
  buffers and images, dedicated allocations above 16 MB) because Android
  drivers cap live allocations at a few thousand.
- Swapchain: render-size extent with identity transform (the compositor
  scales and rotates), FIFO with vertical sync, MAILBOX without it when
  available. SUBOPTIMAL/OUT_OF_DATE recreate the swapchain; an unacquirable
  image submits the frame without presenting, like Metal's nil drawable.

## Not ported (Metal experiments and diagnostics)

Uniform activity tracking, vertex bank prefixes, the compact fragment bank,
inactive helper binds, present lineage and integrity epochs (`frameIntegrity()`
returns an unknown proof), the logical bloom dirty-rectangle policy, preclear
and in-encoder stencil clears, display MRT/fetch variants, adjacent clear
fusion, the command timeline, the GPU profiler, texture optimization and the
inspection captures. Their `*Info()` accessors return default structs.

Behavioural differences:

- Native BC upload defaults on when the device supports BC
  (`DARK_VULKAN_NATIVE_BC=0` disables it); Metal defaults it off.
- Logical bloom falls back to RGBA16F when RGBA32F is not filterable (common
  on mobile) instead of throwing.
- `MIRROR_CLAMP_TO_EDGE` without the feature becomes `MIRRORED_REPEAT`.
- User clip planes (`USER_CLIP 1`) need `shaderClipDistance`; without it those
  draws are rejected and logged.

## Environment

| Variable | Effect |
|---|---|
| `DARK_VULKAN_NATIVE_BC=0` | Upload BC textures as RGBA8 |
| `DARK_VULKAN_ALPHA_ALWAYS=1` | Specialize alpha-to-coverage draws (Metal's `nativeAlphaAlways`) |
| `DARK_VULKAN_VALIDATION=1` | Enable `VK_LAYER_KHRONOS_validation` if installed |
| `DARK_VULKAN_VALIDATE_SPIRV=1` | Run spirv-val on every translated shader |
| `DARK_VULKAN_DUMP_SHADERS=1` | Print the HLSL of a shader that fails to translate |

## App integration

1. Construct `EnginePreviewVulkan(window, width, height, scale)` with the
   `ANativeWindow*` (or `nullptr` for headless).
2. On `surfaceDestroyed` call `setWindow(nullptr)`; on `surfaceCreated` call
   `setWindow(newWindow)`. On size or rotation changes call
   `layoutPresentation()`.
3. Per frame: `render(meshes, part)` for each part, then `copyToDisplay()`
   (or `submitToGpu()` when not presenting). Drain `takeCompletedTimings()`.
4. Call `waitForGpu()` before shutdown, and from the render thread only.

## Smoke test

`EnginePreviewVulkan::validateShaders()` compiles every original fragment
permutation and vertex descriptor on the device, headless, and returns the
number of programs. It creates shader modules only, not pipelines. Run it
once on a new GPU/driver before playing; with `DARK_VULKAN_VALIDATION=1` and
the validation layer pushed to the device the layer also validates each module. `tools/android/vulkan_smoke.cpp` checks the device
itself.

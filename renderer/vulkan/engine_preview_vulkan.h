#pragma once
#include "renderer/engine/simple_mesh.h"
#include "runtime/native/frame_integrity.h"
#include "preview_types.h"
#include <array>
#include <filesystem>
#include <functional>
#include <memory>
#include <vector>

namespace DarkRecomp {
// Vulkan twin of EnginePreviewMetal for the Android arm64 host. The opaque
// window is an ANativeWindow*; nullptr renders headless into an offscreen
// display image. All calls, including destruction, belong to one thread.
class EnginePreviewVulkan {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    EnginePreviewVulkan(void *window, uint32_t width, uint32_t height, uint32_t scale = 1,
                        const std::function<void()> &startup = {},
                        MetalDisplayPrecision precision = MetalDisplayPrecision::Compatibility8);
    ~EnginePreviewVulkan();
    EnginePreviewVulkan(const EnginePreviewVulkan &) = delete;
    EnginePreviewVulkan &operator=(const EnginePreviewVulkan &) = delete;
    bool resizeRenderTarget(uint32_t width, uint32_t height, uint32_t scale);
    // Window size/rotation changes recreate only the swapchain. Native
    // targets, internal scale and swapchain pixel dimensions stay fixed.
    void layoutPresentation() noexcept;
    // The surface was destroyed (Android onPause/surfaceDestroyed) or replaced.
    // nullptr drops presentation; frames still render and read back.
    void setWindow(void *window);
    uint32_t renderWidth() const;
    uint32_t renderHeight() const;
    uint32_t renderScale() const;
    void render(const std::vector<SimpleMesh> &meshes, Native::PreviewFramePart part = {});
    void copyToDisplay();
    bool frameInProgress() const;
    bool worldPresented() const;
    // Integrity epochs are a Metal diagnostic; this returns an unknown proof.
    Native::FrameIntegrityProof frameIntegrity() const noexcept;
    bool preloadImage(const std::shared_ptr<const ColorImage> &image);
    MetalImageInfo imageInfo(const std::shared_ptr<const ColorImage> &image) const noexcept;
    uint64_t textureOptimizationCount() const noexcept;
    MetalQueryInfo queryInfo() const noexcept;
    MetalAttachmentInfo attachmentInfo() const noexcept;
    MetalStateLookupInfo stateLookupInfo() const noexcept;
    MetalCalibrationInfo calibrationInfo() const noexcept;
    MetalAdjacentClearInfo adjacentClearInfo() const noexcept;
    MetalVertexConstantArenaInfo constantArenaInfo() const noexcept;
    MetalFragmentBankInfo fragmentBankInfo() const noexcept;
    MetalVertexPrefixInfo vertexPrefixInfo() const noexcept;
    MetalVertexPrefixInfo vertexPrefix128Info() const noexcept;
    MetalLogicalBloomDirtyInfo logicalBloomDirtyInfo() const noexcept;
    MetalNativeDisplayMrtInfo nativeDisplayMrtInfo() const noexcept;
    MetalDisplayFetchInfo displayFetchInfo() const noexcept;
    MetalOriginal10DisplayMrtInfo original10DisplayMrtInfo() const noexcept;
    MetalPreclearStencilInfo preclearStencilInfo() const noexcept;
    MetalInEncoderStencilInfo inEncoderStencilInfo() const noexcept;
    MetalInEncoderPartialStencilInfo inEncoderPartialStencilInfo() const noexcept;
    MetalDisplayPrecisionInfo displayPrecisionInfo() const noexcept;
    MetalPresentBlitInfo presentBlitInfo() const noexcept;
    MetalInactiveHelperBindInfo inactiveHelperBindInfo() const noexcept;
    // Logical RGBA8 view of the gamma-calibrated intermediate. Call only
    // outside an unfinished frame.
    std::vector<uint8_t> readCalibrationPixels();
    void poisonCalibration(std::array<uint8_t, 4> color);
    size_t textureBudget() const;
    // Pre-gamma target, RGBA8 little-endian (red in the low byte).
    uint32_t readPixel(uint32_t x, uint32_t y);
    std::vector<uint8_t> readPixels();
    void saveBmp(const std::filesystem::path &path);
    // The ramp in effect; commands carry one only when it changes.
    std::shared_ptr<const Native::DisplayGamma> displayGamma() const;
    void printPerformance() const;
    MetalFrameTimings timings() const noexcept;
    void takeCompletedTimings(std::vector<MetalFrameTimings> &output);
    // Submit a complete guest frame without presenting. Completion remains
    // asynchronous and uses the same ordered retirement as display.
    void submitToGpu();
    void waitForGpu();
    void setDiagnostics(bool enabled);
    void inspectNextWorldFrame();
    // Compile every native material wrapper and the original vertex
    // permutations on this GPU. Returns the number of compiled programs.
    static uint32_t validateShaders();
    // Disk caches for HLSL->SPIR-V translations and the driver's pipeline
    // cache. Set before constructing a renderer; empty disables them.
    static void setCacheDirectory(const std::filesystem::path &directory);
    // Translate every world program and compile representative pipelines so
    // play does not stall on first use; near-instant once the caches are warm.
    struct ShaderWarmup {
        uint32_t programs = 0, cachedPrograms = 0, pipelines = 0;
        double translateSeconds = 0, pipelineSeconds = 0;
    };
    ShaderWarmup warmShaders();
    struct ShaderCacheState {
        size_t translations = 0;      // translated programs loaded from disk
        bool pipelinesLoaded = false; // driver cache matched this GPU and driver
        bool warm = false;            // both present: warm-up is near-instant
    };
    ShaderCacheState shaderCacheState() const;
    // Write the driver's pipeline cache if anything new was compiled.
    void savePipelineCache();
    // Diagnostics: build a world pipeline from every vs-*.spv (optionally with
    // the fs-*.spv of the same suffix) in a directory and log PASS/FAIL per file.
    static void testSpirvDirectory(const char *directory);
};
} // namespace DarkRecomp

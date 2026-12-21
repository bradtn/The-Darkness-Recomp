// Headless runtime probe for Android arm64: boots the translated game with no
// renderer, drains the frames it publishes and reports what they contain. It
// proves the runtime links, loads the dump and runs guest code on the device
// before the Vulkan backend and app shell exist. Usage:
//   runtime_probe <game dir with default.xex> <data dir> [seconds]
#include "runtime/native/runtime.h"
#include "runtime/native/audio_driver.h"
#include "runtime/native/developer_tools.h"
#include "runtime/native/display_mode.h"
#include "runtime/native/draw_distance.h"
#include "runtime/native/fov_settings.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/language_settings.h"
#include "runtime/native/menu_pointer.h"
#include "runtime/native/movement_settings.h"
#include "runtime/native/storage.h"
#include "runtime/native/user_data_paths.h"
#include "runtime/native/video_settings_menu.h"
#include "renderer/engine/scene_work.h"
#include "renderer/engine/simple_mesh.h"
#include "renderer/engine/world_mesh.h"
#include "app/windows/display_settings.h"
#include "android_shim.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

using namespace DarkRecomp;
using namespace DarkRecomp::Native;

int main(int argc, char **argv) {
    if (argc < 3) {
        std::fprintf(stderr, "usage: %s <game dir> <data dir> [seconds]\n", argv[0]);
        return 2;
    }
    const std::filesystem::path game = std::filesystem::absolute(argv[1]);
    const std::filesystem::path dataRoot = std::filesystem::absolute(argv[2]);
    const int seconds = argc > 3 ? std::atoi(argv[3]) : 30;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    DarkAndroidSetModulePath((dataRoot / "runtime_probe").c_str());
    DarkAndroidSetDataDirectory(dataRoot.c_str());
    try {
        if (!std::filesystem::is_regular_file(game / "default.xex"))
            throw std::runtime_error("Game directory must contain original default.xex.");
        const auto paths = resolveUserDataPaths(game, dataRoot);
        prepareUserDataDirectory(paths);
        Storage::SetSaveRootOverride(paths.saves);
        std::printf("[Probe] game=%s data=%s\n", game.c_str(), paths.root.c_str());
        initializeGameLanguageSetting(loadGameLanguage(paths.settings));
        setFieldOfViewSetting(loadFieldOfView(paths.settings));
        setDrawDistanceSetting(loadDrawDistance(paths.settings));
        setMovementStyle(loadMovementStyle(paths.settings));
        auto graphics = loadGraphicsSettings(paths.settings);
        graphics.renderHeight = 720;
        setGraphicsSettings(graphics);
        initializeVideoSettingsMenu();
        initializeMenuPointer();
        initializeDeveloperTools();
        if (!setNativeVideoMode(1280, 720))
            throw std::runtime_error("Cannot set the guest video mode.");
        if (!AudioRenderDriver::instance().setMuted(true))
            std::puts("[Probe] audio mute not applied");
        enableEnginePreview();
        setPreviewTextureBudget(size_t(512) << 20);
        setPreviewFrameBackpressure(true, true);
        initializeSceneWorkers(0);
        auto *addressSpace = new Memory;
        memory = addressSpace;
        const auto loadStart = std::chrono::steady_clock::now();
        addressSpace->load(game, paths.root);
        std::printf("[Probe] loaded in %.1f s\n", std::chrono::duration<double>(std::chrono::steady_clock::now() - loadStart).count());
        auto *context = new PPCContext{};
        addressSpace->initThread(*context);
        initializeKernel();
        struct GuestStart { Memory *addressSpace; PPCContext *context; };
        auto *start = new GuestStart{addressSpace, context};
        HANDLE guest = CreateThread(nullptr, 64 * 1024 * 1024, +[](void *raw) -> DWORD {
            const auto entry = std::unique_ptr<GuestStart>(static_cast<GuestStart *>(raw));
            currentContext = entry->context;
            const int status = runGuest(*entry->context, entry->addressSpace->base());
            std::fprintf(stderr, "[STOP] Guest execution ended: %d\n", status);
            std::fflush(nullptr);
            std::_Exit(status ? status : 4);
        }, start, 0, nullptr);
        if (!guest) throw std::runtime_error("Cannot create the guest thread.");
        CloseHandle(guest);
        std::puts("[Probe] guest thread started");
        std::vector<SimpleMesh> meshes;
        uint64_t parts = 0, frames = 0, world = 0, clears = 0, resolves = 0, presents = 0, simple = 0, video = 0;
        const auto epoch = std::chrono::steady_clock::now();
        auto nextReport = epoch + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() - epoch < std::chrono::seconds(seconds)) {
            PreviewFramePart part;
            if (takePreviewFrame(meshes, 20, &part)) {
                ++parts;
                if (part.last) ++frames;
                for (const auto &m : meshes) {
                    if (m.world) ++world;
                    else if (m.worldClear) ++clears;
                    else if (m.worldResolve) ++resolves;
                    else if (m.worldPresent) ++presents;
                    else if (m.video) ++video;
                    else ++simple;
                }
            }
            if (std::chrono::steady_clock::now() >= nextReport) {
                std::printf("[Probe] t=%llds frames=%llu parts=%llu world=%llu clears=%llu resolves=%llu presents=%llu simple=%llu video=%llu\n",
                    (long long)std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - epoch).count(),
                    (unsigned long long)frames, (unsigned long long)parts, (unsigned long long)world, (unsigned long long)clears,
                    (unsigned long long)resolves, (unsigned long long)presents, (unsigned long long)simple, (unsigned long long)video);
                nextReport += std::chrono::seconds(2);
            }
        }
        std::printf("[Probe] DONE frames=%llu world=%llu\n", (unsigned long long)frames, (unsigned long long)world);
        std::fflush(nullptr);
        std::_Exit(frames ? 0 : 3);
    } catch (const std::exception &error) {
        std::fprintf(stderr, "[Fatal] %s\n", error.what());
        return 1;
    }
}

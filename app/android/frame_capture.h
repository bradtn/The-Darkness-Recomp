#pragma once
// Saves complete renderer input (every command of a few consecutive frames,
// with the geometry and images they use) and loads it back, so a frame can be
// inspected and replayed without the game. One gzip file, for this build's
// structure layout only; not an exchange format.
#include "renderer/engine/simple_mesh.h"
#include <filesystem>
#include <memory>
#include <vector>

namespace DarkRecomp {
using CapturedFrame = std::vector<SimpleMesh>;
// Throws std::runtime_error. saveFrames only reads the immutable commands, so
// it may run on another thread than the renderer.
void saveFrames(const std::filesystem::path &path, const std::vector<CapturedFrame> &frames);
std::vector<CapturedFrame> loadFrames(const std::filesystem::path &path);
}

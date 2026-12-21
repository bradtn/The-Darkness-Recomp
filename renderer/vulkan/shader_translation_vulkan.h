#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace DarkRecomp::Vulkan {
// Register spaces stay disjoint inside the two world descriptor sets:
//   set 0: vertex cbuffers b0..b4 -> 0..4, fragment cbuffers b0..b6 -> 8..14
//   set 1: tN -> 16+N (StructuredBuffer tN too), sN -> 48+N, uN -> 16+N / 64+N
// A sampled slot is therefore binding - textureBinding.
inline constexpr uint32_t uniformSet = 0, resourceSet = 1;
inline constexpr uint32_t vertexUniformBinding = 0, fragmentUniformBinding = 8;
inline constexpr uint32_t textureBinding = 16, samplerBinding = 48, storageBinding = 16, imageBinding = 64;
struct VertexAttribute {
    uint32_t location;
    std::string name;
    uint32_t count = 1; // Array inputs consume consecutive locations.
};
struct TranslatedShader {
    std::vector<uint32_t> spirv;
    std::string entry;
    std::vector<VertexAttribute> attributes;
    uint32_t textures = 0, cubes = 0; // Live fragment sampled slots 0..15.
    uint16_t varyingMask = 0;         // tex0..7 and color8, from active fragment inputs.
    bool mayDiscard = false;
};
// Compile original native HLSL to Vulkan SPIR-V. Varyings get the fixed
// locations tex0..7 -> 0..7 and color -> 8, the vertex position becomes
// invariant, and sampled resources move to set 1. Compiler failures carry the
// complete glslang diagnostic.
TranslatedShader translateHlsl(std::string_view source, std::string_view entry, bool vertex);
// Compile one of the renderer's own GLSL 450 shaders.
std::vector<uint32_t> compileGlsl(std::string_view source, bool vertex);
namespace Detail {
// Decoration patcher, exposed for regression tests on malformed modules.
struct SpirvPatch {
    std::vector<std::pair<uint32_t, uint32_t>> locations, sets; // id -> value
    std::vector<uint32_t> invariantIds;
    std::vector<std::pair<uint32_t, uint32_t>> invariantMembers; // struct id, member
};
void applySpirvPatch(std::vector<uint32_t> &words, const SpirvPatch &patch);
bool spirvMayDiscard(const std::vector<uint32_t> &words);
} // namespace Detail
} // namespace DarkRecomp::Vulkan

#include "shader_translation_vulkan.h"
#include <SPIRV/GlslangToSpv.h>
#include <glslang/Public/ResourceLimits.h>
#include <glslang/Public/ShaderLang.h>
#include <spirv_cross.hpp>
#if DARK_VULKAN_SPIRV_VALIDATE
#include <spirv-tools/libspirv.hpp>
#endif
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <optional>
#include <stdexcept>

namespace DarkRecomp::Vulkan {
namespace {
constexpr uint32_t opDecorate = 71, opMemberDecorate = 72, opKill = 252, opTerminateInvocation = 4416,
                   opDemoteToHelperInvocation = 5380;
constexpr uint32_t decorationInvariant = 18, decorationLocation = 30, decorationDescriptorSet = 34;

void initializeGlslang() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (!glslang::InitializeProcess())
            throw std::runtime_error("glslang initialization failed");
    });
}
// Stable locations are shared across independently compiled stages. Vulkan
// wrappers emit tex as one float4[8] array; sparse names texN stay accepted.
std::optional<unsigned> varyingLocation(std::string_view name) {
    if (name == "color" || name.ends_with(".color") || name.ends_with("_color"))
        return 8;
    const auto tex = name.rfind("tex");
    if (tex == std::string_view::npos || (tex && name[tex - 1] != '.' && name[tex - 1] != '_'))
        return {};
    size_t begin = tex + 3;
    if (begin == name.size())
        return 0;
    const bool bracket = name[begin] == '[';
    if (bracket)
        ++begin;
    size_t end = begin;
    unsigned index = 0;
    while (end < name.size() && std::isdigit(static_cast<unsigned char>(name[end]))) {
        index = index * 10 + unsigned(name[end++] - '0');
        if (index > 7)
            return {};
    }
    if (end == begin || end + (bracket ? 1 : 0) != name.size() || (bracket && name[end] != ']'))
        return {};
    return index;
}
std::vector<uint32_t> emit(glslang::TProgram &program, EShLanguage stage, bool optimize) {
    std::vector<uint32_t> spirv;
    glslang::SpvOptions options;
    // HLSL legalization includes precise-safe dead-code elimination. Unused
    // optional fetches must disappear before reflection, matching the
    // optimized executable bindings that D3D11 and Metal reflect.
    options.disableOptimizer = !optimize;
    options.validate = false;
    glslang::GlslangToSpv(*program.getIntermediate(stage), spirv, &options);
    if (spirv.size() < 5 || spirv[0] != 0x07230203)
        throw std::runtime_error("glslang produced no SPIR-V module");
    return spirv;
}
void validate(const std::vector<uint32_t> &words, std::string_view what) {
#if DARK_VULKAN_SPIRV_VALIDATE
    static const bool enabled = [] {
        const char *value = std::getenv("DARK_VULKAN_VALIDATE_SPIRV");
        return value && *value == '1';
    }();
    if (!enabled)
        return;
    spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_1);
    std::string messages;
    tools.SetMessageConsumer([&](spv_message_level_t, const char *, const spv_position_t &, const char *text) {
        messages += text;
        messages += '\n';
    });
    if (!tools.Validate(words))
        throw std::runtime_error("Invalid SPIR-V for " + std::string(what) + ": " + messages);
#else
    (void)words;
    (void)what;
#endif
}
} // namespace

void Detail::applySpirvPatch(std::vector<uint32_t> &words, const SpirvPatch &patch) {
    if (words.size() < 5 || words[0] != 0x07230203)
        throw std::runtime_error("Not a SPIR-V module");
    const auto find = [](const auto &list, uint32_t id) -> const uint32_t * {
        for (const auto &[key, value] : list)
            if (key == id)
                return &value;
        return nullptr;
    };
    std::vector<uint32_t> hasInvariant;
    std::vector<std::pair<uint32_t, uint32_t>> hasInvariantMember;
    size_t firstAnnotation = 0;
    for (size_t at = 5; at < words.size();) {
        const uint32_t count = words[at] >> 16, op = words[at] & 0xffff;
        if (!count || at + count > words.size())
            throw std::runtime_error("Truncated SPIR-V instruction");
        if (op == opDecorate && count >= 3) {
            if (!firstAnnotation)
                firstAnnotation = at;
            const uint32_t id = words[at + 1], decoration = words[at + 2];
            if (decoration == decorationLocation && count == 4) {
                if (const auto *value = find(patch.locations, id))
                    words[at + 3] = *value;
            } else if (decoration == decorationDescriptorSet && count == 4) {
                if (const auto *value = find(patch.sets, id))
                    words[at + 3] = *value;
            } else if (decoration == decorationInvariant)
                hasInvariant.push_back(id);
        } else if (op == opMemberDecorate && count >= 4) {
            if (!firstAnnotation)
                firstAnnotation = at;
            if (words[at + 3] == decorationInvariant)
                hasInvariantMember.emplace_back(words[at + 1], words[at + 2]);
        }
        at += count;
    }
    std::vector<uint32_t> inserted;
    for (const auto id : patch.invariantIds)
        if (std::find(hasInvariant.begin(), hasInvariant.end(), id) == hasInvariant.end())
            inserted.insert(inserted.end(), {(3u << 16) | opDecorate, id, decorationInvariant});
    for (const auto &member : patch.invariantMembers)
        if (std::find(hasInvariantMember.begin(), hasInvariantMember.end(), member) == hasInvariantMember.end())
            inserted.insert(inserted.end(), {(4u << 16) | opMemberDecorate, member.first, member.second,
                                             decorationInvariant});
    if (inserted.empty())
        return;
    // Any position inside the annotation section is valid; its first
    // instruction is always preceded by debug names and followed by types.
    if (!firstAnnotation)
        throw std::runtime_error("SPIR-V module has no annotation section for an invariant position");
    words.insert(words.begin() + std::ptrdiff_t(firstAnnotation), inserted.begin(), inserted.end());
}
bool Detail::spirvMayDiscard(const std::vector<uint32_t> &words) {
    for (size_t at = 5; at < words.size();) {
        const uint32_t count = words[at] >> 16, op = words[at] & 0xffff;
        if (!count)
            break;
        if (op == opKill || op == opTerminateInvocation || op == opDemoteToHelperInvocation)
            return true;
        at += count;
    }
    return false;
}

TranslatedShader translateHlsl(std::string_view source, std::string_view entry, bool vertex) {
    initializeGlslang();
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    glslang::TShader shader(stage);
    const char *text = source.data();
    const int size = int(source.size());
    shader.setStringsWithLengths(&text, &size, 1);
    const std::string selectedEntry(entry);
    shader.setEntryPoint(selectedEntry.c_str());
    shader.setSourceEntryPoint(selectedEntry.c_str());
    shader.setEnvInput(glslang::EShSourceHlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    shader.setAutoMapBindings(true);
    shader.setAutoMapLocations(true);
    shader.setHlslIoMapping(true);
    // Vertex and fragment cbuffers both start at b0 but carry different data;
    // Vulkan has one binding namespace per set, so offset the fragment ones.
    shader.setShiftBinding(glslang::EResUbo, vertex ? vertexUniformBinding : fragmentUniformBinding);
    shader.setShiftBinding(glslang::EResTexture, textureBinding);
    shader.setShiftBinding(glslang::EResSampler, samplerBinding);
    shader.setShiftBinding(glslang::EResSsbo, storageBinding);
    shader.setShiftBinding(glslang::EResImage, imageBinding);
    shader.setShiftBinding(glslang::EResUav, imageBinding);
    constexpr auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules | EShMsgReadHlsl);
    if (!shader.parse(GetDefaultResources(), 100, false, messages))
        throw std::runtime_error("HLSL parse failed: " + std::string(shader.getInfoLog()));
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages))
        throw std::runtime_error("HLSL link failed: " + std::string(program.getInfoLog()));
    // Register shifts and automatic locations are applied only by mapIO.
    if (!program.mapIO())
        throw std::runtime_error("HLSL resource mapping failed: " + std::string(program.getInfoLog()));
    TranslatedShader result;
    result.spirv = emit(program, stage, true);

    Detail::SpirvPatch patch;
    {
        spirv_cross::Compiler compiler(result.spirv);
        const auto resources = compiler.get_shader_resources();
        const auto entries = compiler.get_entry_points_and_stages();
        if (entries.size() != 1)
            throw std::runtime_error("Translated shader must have exactly one entry point");
        result.entry = entries.front().name;
        for (const auto *list : {&resources.separate_images, &resources.separate_samplers,
                                 &resources.sampled_images, &resources.storage_buffers, &resources.storage_images})
            for (const auto &resource : *list)
                patch.sets.emplace_back(uint32_t(resource.id), resourceSet);
        for (const auto &resource : resources.uniform_buffers)
            if (compiler.get_decoration(resource.id, spv::DecorationDescriptorSet) != uniformSet)
                throw std::runtime_error("Translated cbuffer outside the uniform descriptor set");
        if (!vertex) {
            // Executable reflection only: unused declarations are not live.
            const auto active = compiler.get_shader_resources(compiler.get_active_interface_variables());
            for (const auto &resource : active.separate_images) {
                const auto binding = compiler.get_decoration(resource.id, spv::DecorationBinding);
                if (binding < textureBinding || binding >= textureBinding + 16)
                    throw std::runtime_error("Original texture binding " + std::to_string(binding) + " exceeds native slot budget");
                const auto slot = binding - textureBinding;
                result.textures |= 1u << slot;
                if (compiler.get_type(resource.type_id).image.dim == spv::DimCube)
                    result.cubes |= 1u << slot;
            }
            if (!active.sampled_images.empty())
                throw std::runtime_error("Translated fragment uses combined samplers");
        }
        if (vertex)
            for (const auto &input : resources.stage_inputs) {
                const auto &type = compiler.get_type(input.type_id);
                uint32_t count = 1;
                for (size_t axis = 0; axis < type.array.size(); ++axis)
                    count *= std::max<uint32_t>(1, type.array[axis]);
                result.attributes.push_back(
                    {compiler.get_decoration(input.id, spv::DecorationLocation), input.name, count});
            }
        if (vertex) {
            bool position = false;
            for (const auto &builtin : resources.builtin_outputs) {
                if (builtin.builtin != spv::BuiltInPosition)
                    continue;
                const auto &resource = builtin.resource;
                const auto &type = compiler.get_type(resource.base_type_id);
                if (type.basetype == spirv_cross::SPIRType::Struct) {
                    for (uint32_t member = 0; member < type.member_types.size(); ++member)
                        if (compiler.has_member_decoration(resource.base_type_id, member, spv::DecorationBuiltIn) &&
                            compiler.get_member_decoration(resource.base_type_id, member, spv::DecorationBuiltIn) ==
                                spv::BuiltInPosition) {
                            patch.invariantMembers.emplace_back(uint32_t(resource.base_type_id), member);
                            position = true;
                        }
                } else {
                    patch.invariantIds.push_back(uint32_t(resource.id));
                    position = true;
                }
            }
            if (!position)
                throw std::runtime_error("Translated vertex shader has no position output to make invariant");
        }
        for (const auto &resource : vertex ? resources.stage_outputs : resources.stage_inputs)
            if (const auto location = varyingLocation(resource.name))
                patch.locations.emplace_back(uint32_t(resource.id), *location);
        if (!vertex) {
            const auto active = compiler.get_shader_resources(compiler.get_active_interface_variables());
            for (const auto &input : active.stage_inputs) {
                const auto location = varyingLocation(input.name);
                if (!location) {
                    result.varyingMask = 0x1ff;
                    break;
                }
                const auto &type = compiler.get_type(input.type_id);
                unsigned count = 1;
                for (size_t axis = 0; axis < type.array.size(); ++axis) {
                    if (!type.array_size_literal[axis] || !type.array[axis] || type.array[axis] > 8 ||
                        count > 9 / type.array[axis]) {
                        count = 10;
                        break;
                    }
                    count *= type.array[axis];
                }
                if (*location + count > 9) {
                    result.varyingMask = 0x1ff;
                    break;
                }
                result.varyingMask |= uint16_t(((1u << count) - 1) << *location);
            }
        }
    }
    Detail::applySpirvPatch(result.spirv, patch);
    result.mayDiscard = !vertex && Detail::spirvMayDiscard(result.spirv);
    validate(result.spirv, selectedEntry);
    return result;
}

std::vector<uint32_t> compileGlsl(std::string_view source, bool vertex) {
    initializeGlslang();
    const EShLanguage stage = vertex ? EShLangVertex : EShLangFragment;
    glslang::TShader shader(stage);
    const char *text = source.data();
    const int size = int(source.size());
    shader.setStringsWithLengths(&text, &size, 1);
    shader.setEntryPoint("main");
    shader.setEnvInput(glslang::EShSourceGlsl, stage, glslang::EShClientVulkan, 100);
    shader.setEnvClient(glslang::EShClientVulkan, glslang::EShTargetVulkan_1_1);
    shader.setEnvTarget(glslang::EShTargetSpv, glslang::EShTargetSpv_1_3);
    constexpr auto messages = EShMessages(EShMsgSpvRules | EShMsgVulkanRules);
    if (!shader.parse(GetDefaultResources(), 450, false, messages))
        throw std::runtime_error("GLSL parse failed: " + std::string(shader.getInfoLog()));
    glslang::TProgram program;
    program.addShader(&shader);
    if (!program.link(messages))
        throw std::runtime_error("GLSL link failed: " + std::string(program.getInfoLog()));
    // The renderer's own shaders are written to be exact; no optimizer pass.
    auto spirv = emit(program, stage, false);
    validate(spirv, "native GLSL");
    return spirv;
}
} // namespace DarkRecomp::Vulkan

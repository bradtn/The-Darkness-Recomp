#include "engine_preview_vulkan.h"
#include "engine_world_fragments.generated.h"
#include "engine_world_template.generated.h"
#include "native_shaders_glsl.h"
#include "shader_translation_vulkan.h"
#include "renderer/engine/display_gamma.h"
#include "renderer/engine/engine_vertex_descriptor.h"
#include "renderer/engine/scaled_post_filters.h"
#include "renderer/engine/subtitle_font.h"
#include "renderer/engine/world_mesh.h"
#include "renderer/d3d11/world_constant_ranges.h"
#include "renderer/metal/geometry_lru.h"
#include "runtime/native/graphics_settings.h"
#include "runtime/native/input.h"
#if defined(__ANDROID__)
#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <android/native_window.h>
#endif
#include <vulkan/vulkan.h>
#include <algorithm>
#include <array>
#include <bitset>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#if defined(__ANDROID__)
#include "platform/android/ab_switch.h"
#endif
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <utility>

namespace DarkRecomp {
using namespace ScaledPostFilters;
namespace {
std::runtime_error failure(const char *operation, VkResult result) {
    return std::runtime_error(std::string(operation) + ": VkResult " + std::to_string(int(result)));
}
void check(VkResult result, const char *operation) {
    if (result != VK_SUCCESS)
        throw failure(operation, result);
}
#ifndef DARK_SHADER_TRANSLATOR_HASH
#define DARK_SHADER_TRANSLATOR_HASH "unversioned"
#endif
std::filesystem::path &cacheDirectory() {
    static std::filesystem::path directory;
    return directory;
}
uint64_t fnv1a(uint64_t hash, const void *data, size_t size) {
    const auto *bytes = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i)
        hash = (hash ^ bytes[i]) * 0x100000001b3ull;
    return hash;
}
// HLSL -> SPIR-V results keyed by translator build and full source text. The
// translation is identical on every device; only the driver compile is not.
// Append-only record file; a torn tail from a killed process is cut off.
class TranslationCache {
  public:
    void open(const std::filesystem::path &file) {
        std::lock_guard lock(mutex);
        path = file;
        entries.clear();
        std::vector<char> bytes;
        if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            bytes.resize(size_t(std::max(0L, std::ftell(f))));
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size())
                bytes.clear();
            std::fclose(f);
        }
        const std::string header = headerBytes();
        size_t good = 0;
        if (bytes.size() >= header.size() && std::equal(header.begin(), header.end(), bytes.begin())) {
            good = header.size();
            while (good < bytes.size()) {
                Reader reader{bytes.data() + good, bytes.size() - good};
                uint64_t key = 0;
                uint32_t length = 0;
                if (!reader.get(key) || !reader.get(length) || reader.remaining() < length)
                    break;
                Reader record{reader.data + reader.offset, length};
                Vulkan::TranslatedShader shader;
                if (!decode(record, shader))
                    break;
                entries.emplace(key, std::move(shader));
                good += reader.offset + length;
            }
        }
        writable = true;
        std::error_code error;
        if (!good) {
            if (std::FILE *f = std::fopen(path.c_str(), "wb")) {
                std::fwrite(header.data(), 1, header.size(), f);
                std::fclose(f);
            } else {
                writable = false;
            }
        } else if (good != bytes.size()) {
            std::filesystem::resize_file(path, good, error);
        }
        std::fprintf(stderr, "[VulkanCache] translations loaded=%zu file=%s\n", entries.size(), path.c_str());
    }
    size_t size() const {
        std::lock_guard lock(mutex);
        return entries.size();
    }
    bool find(uint64_t key, Vulkan::TranslatedShader &out) const {
        std::lock_guard lock(mutex);
        const auto it = entries.find(key);
        if (it == entries.end())
            return false;
        out = it->second;
        return true;
    }
    void store(uint64_t key, const Vulkan::TranslatedShader &shader) {
        std::lock_guard lock(mutex);
        if (!writable || entries.count(key))
            return;
        std::string payload;
        encode(payload, shader);
        std::string record;
        put(record, key);
        put(record, uint32_t(payload.size()));
        record += payload;
        if (std::FILE *f = std::fopen(path.c_str(), "ab")) {
            std::fwrite(record.data(), 1, record.size(), f);
            std::fclose(f);
        }
        entries.emplace(key, shader);
    }

  private:
    struct Reader {
        const char *data;
        size_t size, offset = 0;
        size_t remaining() const { return size - offset; }
        template <typename T> bool get(T &value) {
            if (remaining() < sizeof(T))
                return false;
            std::memcpy(&value, data + offset, sizeof(T));
            offset += sizeof(T);
            return true;
        }
        bool get(std::string &value) {
            uint32_t length = 0;
            if (!get(length) || remaining() < length)
                return false;
            value.assign(data + offset, length);
            offset += length;
            return true;
        }
    };
    template <typename T> static void put(std::string &out, const T &value) {
        out.append(reinterpret_cast<const char *>(&value), sizeof(T));
    }
    static void put(std::string &out, const std::string &value) {
        put(out, uint32_t(value.size()));
        out += value;
    }
    static std::string headerBytes() {
        std::string header = "DKVTC001";
        put(header, std::string(DARK_SHADER_TRANSLATOR_HASH));
        return header;
    }
    static void encode(std::string &out, const Vulkan::TranslatedShader &shader) {
        put(out, shader.entry);
        put(out, uint32_t(shader.attributes.size()));
        for (const auto &a : shader.attributes) {
            put(out, a.location);
            put(out, a.count);
            put(out, a.name);
        }
        put(out, shader.textures);
        put(out, shader.cubes);
        put(out, uint32_t(shader.varyingMask));
        put(out, uint32_t(shader.mayDiscard));
        put(out, uint32_t(shader.spirv.size()));
        out.append(reinterpret_cast<const char *>(shader.spirv.data()), shader.spirv.size() * 4);
    }
    static bool decode(Reader &in, Vulkan::TranslatedShader &shader) {
        uint32_t count = 0, mask = 0, discard = 0, words = 0;
        if (!in.get(shader.entry) || !in.get(count) || count > 64)
            return false;
        shader.attributes.resize(count);
        for (auto &a : shader.attributes)
            if (!in.get(a.location) || !in.get(a.count) || !in.get(a.name))
                return false;
        if (!in.get(shader.textures) || !in.get(shader.cubes) || !in.get(mask) || !in.get(discard) ||
            !in.get(words) || in.remaining() != size_t(words) * 4 || !words)
            return false;
        shader.varyingMask = uint16_t(mask);
        shader.mayDiscard = discard != 0;
        shader.spirv.resize(words);
        std::memcpy(shader.spirv.data(), in.data + in.offset, size_t(words) * 4);
        return true;
    }
    mutable std::mutex mutex;
    std::filesystem::path path;
    std::unordered_map<uint64_t, Vulkan::TranslatedShader> entries;
    bool writable = false;
};
bool envFlag(const char *name, bool fallback = false) {
    const char *value = std::getenv(name);
    return value && *value ? *value == '1' : fallback;
}
uint32_t word(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}
// Match the Windows logical readback API. Raw RGB10A2 stays in GPU storage;
// this conversion is exclusively a CPU readback. Vulkan's A2B10G10R10 packs
// red in the low bits, exactly like Metal's RGB10A2Unorm.
uint32_t rgba8From10(uint32_t value) {
    const auto channel = [&](unsigned shift) { return (((value >> shift) & 1023) * 255 + 511) / 1023; };
    return channel(0) | (channel(10) << 8) | (channel(20) << 16) | ((value >> 30) * 85 << 24);
}
void decodeDisplayRow(uint8_t *destination, const uint8_t *source, size_t width, VkFormat format) {
    if (format == VK_FORMAT_R8G8B8A8_UNORM) {
        if (destination != source)
            std::memcpy(destination, source, width * 4);
        return;
    }
    if (format != VK_FORMAT_A2B10G10R10_UNORM_PACK32)
        throw std::logic_error("Unsupported native display readback format");
    for (size_t x = 0; x != width; ++x) {
        uint32_t packed;
        std::memcpy(&packed, source + x * 4, 4);
        const auto rgba = rgba8From10(packed);
        std::memcpy(destination + x * 4, &rgba, 4);
    }
}
// Xenos state tables. Vulkan's compare and stencil enums share Metal's
// numbering, so the original index arithmetic carries over unchanged.
VkCompareOp depthCompare(unsigned c) {
    constexpr VkCompareOp table[]{VK_COMPARE_OP_NEVER,   VK_COMPARE_OP_NEVER,     VK_COMPARE_OP_GREATER,
                                  VK_COMPARE_OP_EQUAL,   VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_LESS,
                                  VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS_OR_EQUAL, VK_COMPARE_OP_ALWAYS};
    return table[c <= 8 ? c : 0];
}
VkCompareOp stencilCompare(unsigned c) {
    return c >= 1 && c <= 8 ? VkCompareOp(c - 1) : VK_COMPARE_OP_NEVER;
}
VkStencilOp stencilOperation(unsigned c) {
    constexpr VkStencilOp table[]{VK_STENCIL_OP_KEEP,
                                  VK_STENCIL_OP_ZERO,
                                  VK_STENCIL_OP_REPLACE,
                                  VK_STENCIL_OP_INCREMENT_AND_CLAMP,
                                  VK_STENCIL_OP_DECREMENT_AND_CLAMP,
                                  VK_STENCIL_OP_INVERT,
                                  VK_STENCIL_OP_INCREMENT_AND_WRAP,
                                  VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return table[c & 7];
}
VkBlendFactor blendFactor(unsigned c, bool alpha = false) {
    constexpr VkBlendFactor table[]{VK_BLEND_FACTOR_ZERO,
                                    VK_BLEND_FACTOR_ZERO,
                                    VK_BLEND_FACTOR_ONE,
                                    VK_BLEND_FACTOR_SRC_COLOR,
                                    VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,
                                    VK_BLEND_FACTOR_SRC_ALPHA,
                                    VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
                                    VK_BLEND_FACTOR_DST_ALPHA,
                                    VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
                                    VK_BLEND_FACTOR_DST_COLOR,
                                    VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,
                                    VK_BLEND_FACTOR_SRC_ALPHA_SATURATE};
    auto f = table[c < 12 ? c : 0];
    if (alpha) {
        if (c == 3)
            f = VK_BLEND_FACTOR_SRC_ALPHA;
        if (c == 4)
            f = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        if (c == 9)
            f = VK_BLEND_FACTOR_DST_ALPHA;
        if (c == 10)
            f = VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    }
    return f;
}
VkSamplerAddressMode addressMode(unsigned c, bool mirrorClamp) {
    constexpr VkSamplerAddressMode table[]{VK_SAMPLER_ADDRESS_MODE_REPEAT,
                                           VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,
                                           VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER};
    const auto mode = table[c & 7];
    // Without the feature, a mirrored repeat at least keeps the near tile.
    return mode == VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE && !mirrorClamp
               ? VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT : mode;
}
std::string vertexDefines(const Native::WorldVertexOptions &o) {
    std::string s = "#define MWCOMP " + std::to_string(o.weights) + "\n#define POSITION_TRANS " +
                    std::to_string(o.positionConversion) + "\n#define USE_NORMAL " +
                    std::to_string(o.normal) + "\n#define USE_TANGENTS " + std::to_string(o.tangents) +
                    "\n#define NORMALIZE_NORMAL " + std::to_string(o.normalizeNormal) +
                    "\n#define VERTEX_COLOR " + std::to_string(o.vertexColor) + "\n";
    for (unsigned i = 0; i < 8; ++i) {
        auto n = std::to_string(i);
        s += "#define MODE_" + n + " " + std::to_string(o.modes[i]) + "\n#define COORD_" + n + " " +
             std::to_string(o.coordinates[i]) + "\n#define CONVERT_" + n + " " +
             std::to_string(o.conversions[i]) + "\n#define MATRIX_" + n + " " +
             std::to_string(o.matrices[i]) + "\n";
    }
    return s;
}
using VertexKey = std::array<uint8_t, 41>;
struct ByteKeyHash {
    template <size_t N> size_t operator()(const std::array<uint8_t, N> &key) const noexcept {
        return std::hash<std::string_view>{}({reinterpret_cast<const char *>(key.data()), key.size()});
    }
};
VertexKey vertexKey(const Native::WorldVertexOptions &o, unsigned clip, uint16_t varyingMask) {
    VertexKey key{};
    size_t i = 0;
    for (unsigned value : {o.weights, unsigned(o.positionConversion), unsigned(o.normal),
                           unsigned(o.tangents), unsigned(o.normalizeNormal), unsigned(o.vertexColor)})
        key[i++] = uint8_t(value);
    for (unsigned stage = 0; stage < 8; ++stage) {
        key[i++] = o.modes[stage];
        key[i++] = o.coordinates[stage];
        key[i++] = o.conversions[stage];
        key[i++] = o.matrices[stage];
    }
    key[i++] = uint8_t(clip);
    key[i++] = uint8_t(varyingMask);
    key[i] = uint8_t(varyingMask >> 8);
    return key;
}
struct FragmentKey {
    std::string_view name;
    unsigned flags;
    bool alphaAlways = false;
    bool operator==(const FragmentKey &) const = default;
};
struct FragmentHash {
    size_t operator()(const FragmentKey &k) const noexcept {
        return std::hash<std::string_view>{}(k.name) ^ (size_t(k.flags) * 0x9e3779b97f4a7c15ull) ^
               (size_t(k.alphaAlways) * 0x85ebca6bu);
    }
};
struct PipelineKey {
    uintptr_t vertex = 0, fragment = 0;
    uint32_t color = 0, depth = 0, flags = 0;
    uint8_t source = 0, destination = 0;
    bool simpleBlend = false, attributes = false;
    bool operator==(const PipelineKey &) const = default;
};
struct PipelineHash {
    size_t operator()(const PipelineKey &k) const noexcept {
        size_t h = 0;
        for (auto v : {uint64_t(k.vertex), uint64_t(k.fragment), uint64_t(k.color), uint64_t(k.depth),
                       uint64_t(k.flags), uint64_t(k.source), uint64_t(k.destination),
                       uint64_t(k.simpleBlend), uint64_t(k.attributes)})
            h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
        return h;
    }
};
VkDeviceSize alignUp(VkDeviceSize value, VkDeviceSize alignment) {
    return alignment ? (value + alignment - 1) / alignment * alignment : value;
}

// Block suballocator. Android drivers cap vkAllocateMemory at a few thousand
// live allocations, while the first level alone uploads 6,000+ geometry
// resources. Linear (buffer) and optimal (image) resources use separate
// blocks so bufferImageGranularity never needs to be considered.
class Allocator {
  public:
    struct Allocation {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize offset = 0, size = 0;
        uint8_t *mapped = nullptr;
        uint32_t pool = UINT32_MAX, block = 0;
    };
    static constexpr VkDeviceSize blockSize = 64ull * 1024 * 1024, dedicatedThreshold = 16ull * 1024 * 1024;
    VkDevice device = VK_NULL_HANDLE;
    VkPhysicalDeviceMemoryProperties properties{};
    VkDeviceSize allocatedBytes = 0, blockBytes = 0;
    uint64_t dedicatedCount = 0;

    void initialize(VkPhysicalDevice physical, VkDevice logical) {
        device = logical;
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    }
    Allocator() = default;
    Allocator(const Allocator &) = delete;
    Allocator &operator=(const Allocator &) = delete;
    ~Allocator() {
        for (auto &pool : pools)
            for (auto &block : pool.blocks)
                if (block.memory)
                    vkFreeMemory(device, block.memory, nullptr);
    }
    uint32_t memoryType(uint32_t bits, VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const {
        for (uint32_t pass = 0; pass < 2; ++pass)
            for (uint32_t i = 0; i < properties.memoryTypeCount; ++i) {
                const auto flags = properties.memoryTypes[i].propertyFlags;
                const auto want = pass == 0 ? required | preferred : required;
                if ((bits & (1u << i)) && (flags & want) == want)
                    return i;
            }
        throw std::runtime_error("No compatible Vulkan memory type");
    }
    Allocation allocate(const VkMemoryRequirements &requirements, VkMemoryPropertyFlags required,
                        VkMemoryPropertyFlags preferred, bool linear) {
        const uint32_t type = memoryType(requirements.memoryTypeBits, required, preferred);
        const bool host = properties.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        Allocation result;
        result.size = requirements.size;
        if (requirements.size > dedicatedThreshold) {
            result.memory = newMemory(type, requirements.size, host ? &result.mapped : nullptr);
            allocatedBytes += requirements.size;
            ++dedicatedCount;
            return result;
        }
        auto &pool = poolFor(type, linear);
        const uint32_t poolIndex = uint32_t(&pool - pools.data());
        for (uint32_t b = 0; b <= pool.blocks.size(); ++b) {
            if (b == pool.blocks.size()) {
                Block block;
                block.size = blockSize;
                block.memory = newMemory(type, blockSize, host ? &block.mapped : nullptr);
                block.addFree(0, blockSize);
                blockBytes += blockSize;
                pool.blocks.push_back(std::move(block));
            }
            auto &block = pool.blocks[b];
            if (!block.memory)
                continue;
            // Best fit by size: O(log n) instead of a first-fit walk over every
            // free range (fragmented blocks reached thousands of ranges and
            // allocation dominated the render thread on handhelds).
            const VkDeviceSize alignment = std::max<VkDeviceSize>(requirements.alignment, 1);
            auto fit = block.bySize.lower_bound(requirements.size);
            unsigned probes = 0;
            for (; fit != block.bySize.end(); ++fit) {
                const auto aligned = alignUp(fit->second, alignment);
                if (aligned + requirements.size <= fit->second + fit->first)
                    break;
                // A range at least size+alignment-1 long always fits; jump there.
                if (++probes == 4) {
                    fit = block.bySize.lower_bound(requirements.size + alignment - 1);
                    break;
                }
            }
            if (fit != block.bySize.end()) {
                const auto start = fit->second, end = fit->second + fit->first;
                const auto aligned = alignUp(start, alignment);
                block.removeFree(start);
                if (aligned > start)
                    block.addFree(start, aligned - start);
                if (aligned + requirements.size < end)
                    block.addFree(aligned + requirements.size, end - aligned - requirements.size);
                result.memory = block.memory;
                result.offset = aligned;
                result.mapped = block.mapped ? block.mapped + aligned : nullptr;
                result.pool = poolIndex;
                result.block = b;
                allocatedBytes += requirements.size;
                return result;
            }
        }
        throw std::logic_error("Vulkan suballocation unexpectedly failed");
    }
    void release(const Allocation &a) noexcept {
        if (!a.memory)
            return;
        allocatedBytes -= a.size;
        if (a.pool == UINT32_MAX) {
            vkFreeMemory(device, a.memory, nullptr);
            --dedicatedCount;
            return;
        }
        auto &block = pools[a.pool].blocks[a.block];
        auto start = a.offset, size = a.size;
        auto next = block.free.lower_bound(start);
        if (next != block.free.end() && next->first == start + size) {
            size += next->second;
            const auto merged = next->first;
            ++next;
            block.removeFree(merged);
        }
        if (next != block.free.begin()) {
            auto previous = std::prev(next);
            if (previous->first + previous->second == start) {
                start = previous->first;
                size += previous->second;
                block.removeFree(start);
            }
        }
        block.addFree(start, size);
    }

  private:
    struct Block {
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize size = 0;
        uint8_t *mapped = nullptr;
        std::map<VkDeviceSize, VkDeviceSize> free;           // offset -> size
        std::multimap<VkDeviceSize, VkDeviceSize> bySize;   // size -> offset
        void addFree(VkDeviceSize offset, VkDeviceSize size) {
            free.emplace(offset, size);
            bySize.emplace(size, offset);
        }
        void removeFree(VkDeviceSize offset) {
            const auto found = free.find(offset);
            for (auto [it, end] = bySize.equal_range(found->second); it != end; ++it)
                if (it->second == offset) { bySize.erase(it); break; }
            free.erase(found);
        }
    };
    struct Pool {
        uint32_t type = 0;
        bool linear = false;
        std::vector<Block> blocks;
    };
    std::vector<Pool> pools;
    Pool &poolFor(uint32_t type, bool linear) {
        for (auto &pool : pools)
            if (pool.type == type && pool.linear == linear)
                return pool;
        pools.push_back({type, linear, {}});
        return pools.back();
    }
    VkDeviceMemory newMemory(uint32_t type, VkDeviceSize size, uint8_t **mapped) {
        VkMemoryAllocateInfo info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        info.allocationSize = size;
        info.memoryTypeIndex = type;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        check(vkAllocateMemory(device, &info, nullptr, &memory), "Allocate Vulkan memory");
        if (mapped) {
            void *pointer = nullptr;
            const auto result = vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &pointer);
            if (result != VK_SUCCESS) {
                vkFreeMemory(device, memory, nullptr);
                throw failure("Map Vulkan memory", result);
            }
            *mapped = static_cast<uint8_t *>(pointer);
        }
        return memory;
    }
};

// Destruction is deferred until every submission that could reference the
// object has retired, as a Metal command buffer retains its resources.
class Graveyard {
  public:
    struct Entry {
        uint64_t serial = 0;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkImage image = VK_NULL_HANDLE;
        std::vector<VkImageView> views;
        Allocator::Allocation memory;
    };
    VkDevice device = VK_NULL_HANDLE;
    Allocator *allocator = nullptr;
    uint64_t recordingSerial = 1; // The submission currently being recorded.
    bool immediate = false;
    std::deque<Entry> entries;
    Graveyard() = default;
    Graveyard(const Graveyard &) = delete;
    Graveyard &operator=(const Graveyard &) = delete;
    ~Graveyard() { collect(UINT64_MAX); }
    void bury(Entry entry) noexcept {
        if (immediate || !device) {
            destroy(entry);
            return;
        }
        entry.serial = recordingSerial;
        try {
            entries.push_back(std::move(entry));
        } catch (...) {
            // Out of host memory while unwinding: leaking is safer than a
            // use-after-free on the GPU.
        }
    }
    void collect(uint64_t completedSerial) noexcept {
        while (!entries.empty() && entries.front().serial <= completedSerial) {
            destroy(entries.front());
            entries.pop_front();
        }
    }

  private:
    void destroy(Entry &entry) noexcept {
        if (!device)
            return;
        for (auto view : entry.views)
            if (view)
                vkDestroyImageView(device, view, nullptr);
        if (entry.buffer)
            vkDestroyBuffer(device, entry.buffer, nullptr);
        if (entry.image)
            vkDestroyImage(device, entry.image, nullptr);
        if (allocator)
            allocator->release(entry.memory);
    }
};

struct GpuBuffer {
    Graveyard *owner = nullptr;
    VkBuffer buffer = VK_NULL_HANDLE;
    Allocator::Allocation memory;
    VkDeviceSize size = 0;
    GpuBuffer() = default;
    GpuBuffer(const GpuBuffer &) = delete;
    GpuBuffer &operator=(const GpuBuffer &) = delete;
    ~GpuBuffer() {
        if (owner && buffer)
            owner->bury({0, buffer, VK_NULL_HANDLE, {}, memory});
    }
    uint8_t *mapped() const noexcept { return memory.mapped; }
};
// One owned image and its views. Layout and last-access state follow
// recording order on the single queue; barriers are derived from them.
struct GpuImage {
    Graveyard *owner = nullptr;
    VkImage image = VK_NULL_HANDLE;
    Allocator::Allocation memory;
    VkImageView view = VK_NULL_HANDLE;      // Sampling: 2D/cube, depth aspect only for depth formats.
    std::vector<VkImageView> layerViews;    // Attachment: one 2D view per layer, all aspects.
    VkFormat format = VK_FORMAT_UNDEFINED;
    uint32_t width = 0, height = 0, layers = 1, levels = 1;
    bool cube = false, depth = false, external = false;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkPipelineStageFlags stages = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkAccessFlags access = 0;
    bool written = false;
    // A full clear not yet recorded: the next pass on layer 0 folds it into its
    // load op (free on tiled GPUs); any other use records it first.
    bool clearPending = false;
    VkAttachmentLoadOp pendingDepthLoad = VK_ATTACHMENT_LOAD_OP_LOAD, pendingStencilLoad = VK_ATTACHMENT_LOAD_OP_LOAD;
    VkClearValue pendingClear{};
    size_t allocatedBytes = 0;
    GpuImage() = default;
    GpuImage(const GpuImage &) = delete;
    GpuImage &operator=(const GpuImage &) = delete;
    ~GpuImage() {
        if (!owner)
            return;
        Graveyard::Entry entry;
        entry.views = layerViews;
        entry.views.push_back(view);
        if (!external) {
            entry.image = image;
            entry.memory = memory;
        }
        owner->bury(std::move(entry));
    }
    VkImageAspectFlags aspects() const noexcept {
        return depth ? VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    }
};
using ImagePtr = std::shared_ptr<GpuImage>;
using BufferPtr = std::shared_ptr<GpuBuffer>;
} // namespace

struct EnginePreviewVulkan::Impl {
    // Declaration order is destruction order in reverse: the device outlives
    // the allocator, which outlives every deferred destruction.
    struct Core {
        VkInstance instance = VK_NULL_HANDLE;
        VkPhysicalDevice physical = VK_NULL_HANDLE;
        VkDevice device = VK_NULL_HANDLE;
        Core() = default;
        Core(const Core &) = delete;
        Core &operator=(const Core &) = delete;
        ~Core() {
            if (device)
                vkDestroyDevice(device, nullptr);
            if (instance)
                vkDestroyInstance(instance, nullptr);
        }
    } core;
    Allocator allocator;
    Graveyard graveyard;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    // Android's libvulkan exports only the 1.1 core for API 29 binaries;
    // 1.3 dynamic rendering and dynamic state come from the device.
    struct Vulkan13 {
        PFN_vkCmdBeginRendering CmdBeginRendering = nullptr;
        PFN_vkCmdEndRendering CmdEndRendering = nullptr;
        PFN_vkCmdSetCullMode CmdSetCullMode = nullptr;
        PFN_vkCmdSetDepthBoundsTestEnable CmdSetDepthBoundsTestEnable = nullptr;
        PFN_vkCmdSetDepthCompareOp CmdSetDepthCompareOp = nullptr;
        PFN_vkCmdSetDepthTestEnable CmdSetDepthTestEnable = nullptr;
        PFN_vkCmdSetDepthWriteEnable CmdSetDepthWriteEnable = nullptr;
        PFN_vkCmdSetFrontFace CmdSetFrontFace = nullptr;
        PFN_vkCmdSetPrimitiveTopology CmdSetPrimitiveTopology = nullptr;
        PFN_vkCmdSetStencilOp CmdSetStencilOp = nullptr;
        PFN_vkCmdSetStencilTestEnable CmdSetStencilTestEnable = nullptr;
    } vk13;
    uint32_t family = 0;
    VkPhysicalDeviceProperties properties{};
    bool nativeBcSupported = false, nativeBcRequested = true, mirrorClamp = false, anisotropySupported = false;
    bool preciseOcclusion = false, clipDistance = false, timestampsSupported = false;
    bool dynamicUniforms = true, logicalBloomSupported = false, nativeAlphaAlways = false;
    float maxAnisotropy = 1;
    VkFormat depthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT, rgba16Format = VK_FORMAT_R16G16B16A16_UNORM;
    VkPipelineCache pipelineCache = VK_NULL_HANDLE;
    VkDescriptorSetLayout uniformSetLayout = VK_NULL_HANDLE, resourceSetLayout = VK_NULL_HANDLE,
                          nativeSetLayout = VK_NULL_HANDLE;
    VkPipelineLayout worldLayout = VK_NULL_HANDLE, nativeLayout = VK_NULL_HANDLE;
    bool keepSpirv = false;
    TranslationCache translationCache;
    uint64_t translationHits = 0, savedPipelineCompiles = 0;
    size_t savedPipelineCacheBytes = 0;
    std::filesystem::path pipelineCachePath;
    std::vector<VkDescriptorPool> uniformPools;
    std::vector<VkShaderModule> modules;

    // World cbuffer slots, in descriptor binding order (dynamic offset order).
    enum Uniform : unsigned { vBank, vRefs, vViewport, vClip, vCull, fEnv, fScales, fAlpha, fColorLookup,
                              fBloom, fShadow, fLodBias, uniformCount };
    static constexpr std::array<uint32_t, uniformCount> uniformBindings{0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 13, 14};
    static constexpr std::array<uint32_t, uniformCount> uniformRanges{4096, 144, 32, 112, 16, 4096,
                                                                      256,  16,  16, 16,  16, 64};
    static constexpr VkDeviceSize uniformChunkBytes = 2ull * 1024 * 1024, streamChunkBytes = 4ull * 1024 * 1024;
    static constexpr uint32_t querySlotLimit = 8192;
    static constexpr size_t maximumFramesInFlight = 2;
    static constexpr size_t imageBudget = 512ull * 1024 * 1024;

    struct UniformChunk {
        BufferPtr buffer;
        VkDescriptorSet set = VK_NULL_HANDLE; // Dynamic-offset set over this chunk.
    };
    struct Query {
        std::shared_ptr<Native::WorldQuery> query;
        std::vector<uint32_t> segments; // Occlusion pool slots, one per render pass.
    };
    // Everything one submission needs until its fence signals.
    struct Frame {
        // Resource descriptor sets written this frame, by content: draws that
        // share textures reuse one set instead of allocating and writing anew.
        std::unordered_map<uint64_t, std::vector<std::pair<std::array<uint64_t, 34>, VkDescriptorSet>>> resourceSets;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
        bool uploadOpen = false, timestamped = false, presented = false;
        VkFence fence = VK_NULL_HANDLE;
        VkSemaphore acquire = VK_NULL_HANDLE;
        VkQueryPool occlusion = VK_NULL_HANDLE, timestamps = VK_NULL_HANDLE;
        // DARK_VULKAN_PASS_PROFILE=1: a timestamp around every pass.
        VkQueryPool passStamps = VK_NULL_HANDLE;
        struct PassRecord {
            uint32_t width, height, colorFormat, flags, draws;
        };
        std::vector<PassRecord> passRecords;
        std::vector<VkDescriptorPool> descriptorPools;
        size_t descriptorPool = 0;
        std::vector<UniformChunk> uniforms;
        size_t uniformChunk = 0;
        VkDeviceSize uniformOffset = 0;
        std::vector<BufferPtr> streams;
        size_t stream = 0;
        VkDeviceSize streamOffset = 0;
        std::vector<Query> queries;
        MetalFrameTimings timing;
        uint32_t scale = 1;
        uint64_t serial = 0;
    };
    std::unique_ptr<Frame> current;
    std::deque<std::unique_ptr<Frame>> submitted;
    std::vector<std::unique_ptr<Frame>> spareFrames;

    struct Shader {
        VkShaderModule module = VK_NULL_HANDLE;
        std::string entry = "main";
        std::vector<VkVertexInputAttributeDescription> attributes;
        uint32_t stride = 0, textures = 0, cubes = 0;
        uint16_t varyingMask = 0x1ff;
        bool mayDiscard = false, world = false;
        std::string label; // for pipeline failure reports
        std::vector<uint32_t> spirv; // kept only while validating
    };
    std::unordered_map<VertexKey, Shader, ByteKeyHash> vertexShaders;
    std::unordered_map<FragmentKey, Shader, FragmentHash> fragmentShaders;
    struct NativeShaders {
        Shader simpleVertex, alphaFragment, colorFragment, videoFragment, screenVertex, transferColor,
            transferDepth, maskedColor, maskedColorDepth, logicalBloom, clearVertex, clearFragment, display, displayTexel, fxaa;
    } native;
    struct Pipeline {
        VkPipeline state = VK_NULL_HANDLE;
        uint32_t textures = 0, cubes = 0;
    };
    std::unordered_map<PipelineKey, Pipeline, PipelineHash> pipelines;
    std::unordered_map<std::array<uint8_t, 10>, VkSampler, ByteKeyHash> samplers;
    struct SamplerMemo {
        uint64_t low = 0;
        uint16_t high = 0;
        VkSampler state = VK_NULL_HANDLE;
    };
    std::array<SamplerMemo, 128> samplerMemo{};
    // Read once per render() call; DARK_ANDROID_AB_ONLY=draw alternates it.
    bool drawShortcuts = true;
    // Metal depth/stencil state objects become dynamic state on Vulkan 1.3.
    struct DepthState {
        VkBool32 write = VK_FALSE, stencil = VK_FALSE;
        VkCompareOp compare = VK_COMPARE_OP_ALWAYS;
        std::array<VkStencilOp, 3> front{}, back{}; // fail, pass, depthFail
        VkCompareOp frontCompare = VK_COMPARE_OP_ALWAYS, backCompare = VK_COMPARE_OP_ALWAYS;
        uint32_t readMask = 0xff, writeMask = 0xff;
        bool operator==(const DepthState &) const = default;
    };

    struct Texture {
        std::shared_ptr<const ColorImage> image;
        ImagePtr texture;
        uint64_t used = 0;
        size_t allocatedBytes = 0;
        uint32_t bcFormat = 0;
    };
    std::unordered_map<const ColorImage *, Texture> images;
    struct AlphaTexture {
        std::shared_ptr<const AlphaImage> image;
        ImagePtr texture;
    };
    std::unordered_map<const AlphaImage *, AlphaTexture> alphaImages;
    size_t imageBytes = 0, imageAllocatedBytes = 0, bcAllocatedBytes = 0;
    struct Geometry {
        std::shared_ptr<const Native::StoredGeometry> source;
        BufferPtr buffer, cullIndices;
        VkDeviceSize offset = 0; // Nonzero only for transient (stream ring) geometry.
        uint32_t count = 0;
        uint16_t maximumIndex = 0;
        uint64_t used = 0;
        size_t bytes = 0;
        std::array<std::array<float, 2>, 8> indexBounds{};
    };
    Metal::GeometryLruCache<const Native::StoredGeometry *, Geometry> vertices{256ull * 1024 * 1024};
    Metal::GeometryLruCache<const Native::StoredGeometry *, Geometry> indices{64ull * 1024 * 1024};
    // Immediate geometry (address 0, id 0) is rebuilt by the title every draw
    // and never hits the cache. It goes through the per-frame stream ring.
    std::deque<Geometry> transientGeometry;
    uint64_t transientUploads = 0;
    struct Surface {
        ImagePtr texture;
        uint32_t width = 0, height = 0;
        bool depth = false;
        ImagePtr logicalTexture;
        bool logicalValid = false;
        BlurRect logicalBlurRegion{};
    };
    std::unordered_map<uint64_t, Surface> surfaces, resolved;

    // Open dynamic-rendering instance; the Metal render encoder equivalent.
    struct Pass {
        bool open = false, query = false, general = false, profiled = false;
        uint32_t querySlot = 0;
        ImagePtr color, depth;
        uint32_t layer = 0;
        VkExtent2D extent{};
    } pass;
    // Bound world state, reset at every pass boundary like Metal's encoder.
    VkPipeline boundPipeline = VK_NULL_HANDLE;
    bool worldStateValid = false, depthStateValid = false;
    DepthState boundDepth;
    uint32_t boundStencil = 0;
    VkCullModeFlags boundCull = VK_CULL_MODE_NONE;
    VkFrontFace boundWinding = VK_FRONT_FACE_CLOCKWISE;
    std::array<float, 2> boundBias{};
    VkViewport boundViewport{};
    VkRect2D boundScissor{};
    VkBuffer boundVertex = VK_NULL_HANDLE;
    VkDeviceSize boundVertexOffset = 0;
    struct UniformCache {
        std::array<uint8_t, 4096> bytes{};
        size_t size = 0;
        uint32_t offset = 0;
        bool valid = false;
        // Rows of the bound block that hold real data. A sparse bank upload
        // writes only the rows its shader reads; the rest are stale.
        std::bitset<256> written;
    };
    std::array<UniformCache, uniformCount> uniformCache;
    const bool sparseBankUploads = [] {
        const char *value = std::getenv("DARK_VULKAN_SPARSE_BANK");
        return !value || std::strcmp(value, "0") != 0;
    }();
    WorldConstantRanges bankPlan = WorldConstantRanges::full();
    Native::WorldVertexOptions planOptions{};
    std::array<std::array<uint32_t, 4>, 9> planReferences{};
    std::array<uint32_t, uniformCount> uniformOffsets{}, boundOffsets{};
    VkDescriptorSet boundUniformSet = VK_NULL_HANDLE;
    struct ResourceKey {
        std::array<VkImageView, 16> views{};
        std::array<VkSampler, 16> samplers{};
        std::array<VkBuffer, 2> storage{};
        bool operator==(const ResourceKey &) const = default;
    } boundResources;
    bool resourcesBound = false;

    // Presentation.
    VkSurfaceKHR windowSurface = VK_NULL_HANDLE;
    void *window = nullptr;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D swapchainExtent{};
    VkPresentModeKHR swapchainMode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<ImagePtr> swapchainImages;
    std::vector<VkSemaphore> presentSemaphores;
    bool swapchainDirty = false, swapchainVsync = true;
    // Frame pacing: with a frame limit, each present asks for a time on a fixed
    // grid (VK_GOOGLE_display_timing), so frames stay evenly spaced on a panel
    // refreshing faster than the limit. DARK_ANDROID_PACING=0 disables it.
    bool framePacing = false;
    PFN_vkGetRefreshCycleDurationGOOGLE getRefreshCycle = nullptr;
    uint64_t refreshNanoseconds = 0, lastDesiredPresent = 0, pacedPresents = 0, pacingResyncs = 0;
    uint32_t presentId = 0;
    // The panel's refreshes drift against our grid. A request that lands on a
    // refresh edge shows one refresh early or late at random, so steer requests
    // to the middle of a refresh, measured from the latest actual present.
    // Off by default: on the Thor it changed neither late frames nor power.
    // DARK_ANDROID_PHASE_LOCK=1 enables it.
    PFN_vkGetPastPresentationTimingGOOGLE getPastTiming = nullptr;
    uint64_t lastActualPresent = 0, phaseSamples = 0;
    int64_t lastPhaseError = 0;
    void readPastPresents() {
        if (!getPastTiming)
            getPastTiming = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
                vkGetDeviceProcAddr(device, "vkGetPastPresentationTimingGOOGLE"));
        if (!getPastTiming)
            return;
        std::array<VkPastPresentationTimingGOOGLE, 16> past{};
        uint32_t count = uint32_t(past.size());
        const auto result = getPastTiming(device, swapchain, &count, past.data());
        if (result != VK_SUCCESS && result != VK_INCOMPLETE)
            return;
        for (uint32_t i = 0; i < count; ++i)
            if (past[i].actualPresentTime > lastActualPresent) {
                lastActualPresent = past[i].actualPresentTime;
                ++phaseSamples;
            }
    }
    uint64_t lockPhase(uint64_t desired, uint64_t now, bool restart) {
        static const bool enabled = [] {
            const char *value = std::getenv("DARK_ANDROID_PHASE_LOCK");
            return value && std::strcmp(value, "1") == 0;
        }();
        if (!enabled)
            return desired;
        readPastPresents();
        // An actual present older than half a second says nothing useful.
        if (!lastActualPresent || lastActualPresent > desired || now > lastActualPresent + 500000000ull)
            return desired;
#if defined(__ANDROID__)
        if (darkAndroidPhaseLockOff.load(std::memory_order_relaxed))
            return desired;
#endif
        const int64_t refresh = int64_t(refreshNanoseconds);
        const int64_t error = refresh / 2 - int64_t((desired - lastActualPresent) % refreshNanoseconds);
        lastPhaseError = error;
        const int64_t step = restart ? refresh : refresh / 32;
        return uint64_t(int64_t(desired) + std::clamp(error, -step, step));
    }
    // Whether the frame limit can be paced on this panel. Until the refresh is
    // known, assume it can; present() recreates the swapchain if that changes.
    bool pacingWanted() const {
        const auto limit = frameSettings.frameRateLimit;
        if (!framePacing || !limit)
            return false;
        if (!refreshNanoseconds)
            return true;
        const double wanted = 1e9 / double(limit);
        const double cycles = std::max(1.0, std::round(wanted / double(refreshNanoseconds)));
        return std::abs(cycles * double(refreshNanoseconds) - wanted) <= wanted * 0.02;
    }
    bool swapchainPaced = false;
    uint64_t nextPresentTime() {
        const auto limit = frameSettings.frameRateLimit;
#if defined(__ANDROID__)
        if (darkAndroidOldPaths.load(std::memory_order_relaxed)) {
            lastDesiredPresent = 0;
            return 0;
        }
#endif
        if (!framePacing || !limit || !refreshNanoseconds)
            return 0;
        const double wanted = 1e9 / double(limit);
        const auto cycles = std::max<uint64_t>(1, uint64_t(std::llround(wanted / double(refreshNanoseconds))));
        const uint64_t period = cycles * refreshNanoseconds;
        // A limit the panel cannot divide evenly is left to the frame limiter.
        if (std::abs(double(period) - wanted) > wanted * 0.02)
            return 0;
        timespec clock{};
        clock_gettime(CLOCK_MONOTONIC, &clock);
        const uint64_t now = uint64_t(clock.tv_sec) * 1000000000ull + uint64_t(clock.tv_nsec);
        uint64_t desired = lastDesiredPresent + period;
        bool restart = false;
        // Two periods ahead covers the GPU time of the frame being submitted.
        // Outside that window the grid restarts from now.
        if (!lastDesiredPresent || desired < now + period / 2 || desired > now + 3 * period) {
            desired = now + 2 * period;
            ++pacingResyncs;
            restart = true;
        }
        desired = lockPhase(desired, now, restart);
        lastDesiredPresent = desired;
        ++pacedPresents;
        return desired;
    }
    int32_t windowWidth = 0, windowHeight = 0;
    struct PresentRequest {
        uint32_t image = 0;
    };

    ImagePtr target, calibrated, displayImage, white, black, blackCube;
    BufferPtr gammaBuffer, dummyStorage, readback;
    std::shared_ptr<const Native::DisplayGamma> gamma;
    uint32_t width, height, scale;
    MetalDisplayPrecision displayPrecision;
    std::vector<Query> queries;
    size_t activeQuery = SIZE_MAX;
    uint32_t querySlots = 0;
    MetalFrameTimings timing;
    std::array<MetalFrameTimings, 256> completedTimings{};
    size_t completionHead = 0, completionCount = 0;
    uint64_t commandFrameId = 0;
    bool frameOpen = false, worldPresented = false, diagnostics = false, inspect = false;
    Native::GraphicsSettings frameSettings;
    Native::PromptRenderSource promptSource = Native::PromptRenderSource::KeyboardMouse;
    uint64_t frames = 0, draws = 0, rejected = 0, shaderCompiles = 0, uploads = 0, bc1Uploads = 0,
             bc3Uploads = 0, bcUploadBytes = 0, constantUploads = 0, constantBytes = 0, constantSkips = 0,
             textureBinds = 0, stateBindings = 0, pipelineCompiles = 0, calibrationPasses = 0;
    uint64_t calibrationFrameId = 0;
    bool calibrationInitialized = false;
    MetalQueryInfo queryCounters;
    // Why render passes restart: each restart stores and reloads the
    // attachments on a tiled GPU.
    struct FragmentIndexHash {
        size_t operator()(const std::pair<std::string_view, unsigned> &key) const noexcept {
            return std::hash<std::string_view>{}(key.first) * 31 + key.second;
        }
    };
    std::unordered_map<std::pair<std::string_view, unsigned>, const WorldFragmentSource *, FragmentIndexHash> fragmentIndex;
    uint64_t resourceSetReuses = 0;
    struct PassBreaks { uint64_t barrier = 0, target = 0, query = 0, reopen = 0, foldedClears = 0, flushedClears = 0, inPassClears = 0; } passBreaks;
    bool attachingForPass = false; // openPass is transitioning its own attachments.
    std::vector<ImagePtr> pendingClears; // Images with clearPending, flushed at submit.
    MetalDisplayPrecisionInfo displayPrecisionCounters;
    std::set<std::string> rejectionReports;

    VkPipelineStageFlags shaderStages() const noexcept {
        return VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    VkFormat displayFormat() const noexcept {
        return displayPrecision == MetalDisplayPrecision::Original10 ? VK_FORMAT_A2B10G10R10_UNORM_PACK32
                                                                    : VK_FORMAT_R8G8B8A8_UNORM;
    }
    VkFormatFeatureFlags formatFeatures(VkFormat format) const {
        VkFormatProperties p{};
        vkGetPhysicalDeviceFormatProperties(core.physical, format, &p);
        return p.optimalTilingFeatures;
    }

    Impl(void *nativeWindow, uint32_t w, uint32_t h, uint32_t s, MetalDisplayPrecision precision)
        : width(w), height(h), scale(s), displayPrecision(precision) {
        if (!w || !h || s < 1 || s > 3 ||
            (precision != MetalDisplayPrecision::Compatibility8 && precision != MetalDisplayPrecision::Original10))
            throw std::invalid_argument("Invalid native Vulkan display");
        window = nativeWindow;
        nativeBcRequested = envFlag("DARK_VULKAN_NATIVE_BC", true);
        nativeAlphaAlways = envFlag("DARK_VULKAN_ALPHA_ALWAYS");
        createDevice();
        if (!cacheDirectory().empty())
            translationCache.open(cacheDirectory() / "vulkan_translations.bin");
        createLayouts();
        createNativeShaders();
        const auto sampledTarget = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        calibrated = createImage(w, h, displayFormat(), sampledTarget);
        target = createImage(w, h, displayFormat(), sampledTarget);
        if (!window)
            displayImage = createImage(w, h, VK_FORMAT_R8G8B8A8_UNORM, sampledTarget);
        white = createImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        black = createImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        blackCube = createImage(1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, 6, 1, true);
        const uint32_t one = ~0u, zero = 0;
        uploadPixels(*white, &one, 4);
        uploadPixels(*black, &zero, 4);
        const std::array<uint32_t, 6> zeros{};
        uploadPixels(*blackCube, zeros.data(), sizeof(zeros));
        dummyStorage = createBuffer(256, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        std::memset(dummyStorage->mapped(), 0, 256);
        gammaBuffer = createBuffer(sizeof(Native::DisplayGamma::entries), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        std::memset(gammaBuffer->mapped(), 0, sizeof(Native::DisplayGamma::entries));
        if (window)
            createSwapchain();
        submit(true);
        std::fprintf(stderr,
                     "[Vulkan] device=%s api=%u.%u.%u resolution=%ux%u scale=%u displayPrecision=%s "
                     "targetFormat=%u depthFormat=%u nativeBC=%u dynamicUniforms=%u window=%u\n",
                     properties.deviceName, VK_VERSION_MAJOR(properties.apiVersion),
                     VK_VERSION_MINOR(properties.apiVersion), VK_VERSION_PATCH(properties.apiVersion), w, h, s,
                     precision == MetalDisplayPrecision::Original10 ? "original10" : "compatibility8",
                     unsigned(displayFormat()), unsigned(depthFormat),
                     unsigned(nativeBcRequested && nativeBcSupported), unsigned(dynamicUniforms),
                     unsigned(window != nullptr));
    }
    ~Impl() {
        if (device)
            vkDeviceWaitIdle(device);
        try {
            retire(true);
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[VulkanShutdown] %s\n", e.what());
        }
        // Drop every owner before the device goes away; nothing is in flight.
        graveyard.immediate = true;
        pass = {};
        images.clear();
        alphaImages.clear();
        vertices.clear();
        indices.clear();
        surfaces.clear();
        resolved.clear();
        target.reset();
        calibrated.reset();
        displayImage.reset();
        white.reset();
        black.reset();
        blackCube.reset();
        gammaBuffer.reset();
        dummyStorage.reset();
        readback.reset();
        destroySwapchain();
        if (windowSurface)
            vkDestroySurfaceKHR(core.instance, windowSurface, nullptr);
        auto destroyFrame = [&](std::unique_ptr<Frame> &frame) {
            if (!frame)
                return;
            frame->uniforms.clear();
            frame->streams.clear();
            for (auto pool : frame->descriptorPools)
                vkDestroyDescriptorPool(device, pool, nullptr);
            if (frame->occlusion)
                vkDestroyQueryPool(device, frame->occlusion, nullptr);
            if (frame->timestamps)
                vkDestroyQueryPool(device, frame->timestamps, nullptr);
            if (frame->passStamps)
                vkDestroyQueryPool(device, frame->passStamps, nullptr);
            if (frame->fence)
                vkDestroyFence(device, frame->fence, nullptr);
            if (frame->acquire)
                vkDestroySemaphore(device, frame->acquire, nullptr);
            if (frame->pool)
                vkDestroyCommandPool(device, frame->pool, nullptr);
            frame.reset();
        };
        destroyFrame(current);
        for (auto &frame : submitted)
            destroyFrame(frame);
        for (auto &frame : spareFrames)
            destroyFrame(frame);
        graveyard.collect(UINT64_MAX);
        if (!device)
            return;
        for (auto &[key, p] : pipelines)
            vkDestroyPipeline(device, p.state, nullptr);
        for (auto &[key, s] : samplers)
            vkDestroySampler(device, s, nullptr);
        for (auto m : modules)
            vkDestroyShaderModule(device, m, nullptr);
        for (auto pool : uniformPools)
            vkDestroyDescriptorPool(device, pool, nullptr);
        vkDestroyPipelineLayout(device, worldLayout, nullptr);
        vkDestroyPipelineLayout(device, nativeLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, uniformSetLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, resourceSetLayout, nullptr);
        vkDestroyDescriptorSetLayout(device, nativeSetLayout, nullptr);
        vkDestroyPipelineCache(device, pipelineCache, nullptr);
    }

    void createDevice() {
        std::vector<const char *> instanceExtensions, layers;
#if defined(__ANDROID__)
        // Always enabled, so a headless start can still attach a window later.
        instanceExtensions.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
        instanceExtensions.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#else
        if (window)
            throw std::invalid_argument("Vulkan window presentation is implemented for Android only");
#endif
        if (envFlag("DARK_VULKAN_VALIDATION")) {
            uint32_t count = 0;
            vkEnumerateInstanceLayerProperties(&count, nullptr);
            std::vector<VkLayerProperties> available(count);
            vkEnumerateInstanceLayerProperties(&count, available.data());
            for (const auto &layer : available)
                if (!std::strcmp(layer.layerName, "VK_LAYER_KHRONOS_validation"))
                    layers.push_back("VK_LAYER_KHRONOS_validation");
            std::fprintf(stderr, "[Vulkan] validation=%u\n", unsigned(!layers.empty()));
        }
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "DarkRecomp";
        app.pEngineName = "DarkRecomp";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo instanceInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        instanceInfo.pApplicationInfo = &app;
        instanceInfo.enabledExtensionCount = uint32_t(instanceExtensions.size());
        instanceInfo.ppEnabledExtensionNames = instanceExtensions.data();
        instanceInfo.enabledLayerCount = uint32_t(layers.size());
        instanceInfo.ppEnabledLayerNames = layers.data();
        check(vkCreateInstance(&instanceInfo, nullptr, &core.instance), "Create Vulkan instance");
        createWindowSurface();
        uint32_t count = 0;
        vkEnumeratePhysicalDevices(core.instance, &count, nullptr);
        std::vector<VkPhysicalDevice> gpus(count);
        vkEnumeratePhysicalDevices(core.instance, &count, gpus.data());
        for (auto gpu : gpus) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties(gpu, &p);
            if (p.apiVersion < VK_API_VERSION_1_3)
                continue;
            uint32_t families = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, nullptr);
            std::vector<VkQueueFamilyProperties> list(families);
            vkGetPhysicalDeviceQueueFamilyProperties(gpu, &families, list.data());
            for (uint32_t i = 0; i < families; ++i) {
                if (!(list[i].queueFlags & VK_QUEUE_GRAPHICS_BIT))
                    continue;
                VkBool32 present = VK_TRUE;
                if (windowSurface)
                    vkGetPhysicalDeviceSurfaceSupportKHR(gpu, i, windowSurface, &present);
                if (!present)
                    continue;
                core.physical = gpu;
                family = i;
                properties = p;
                timestampsSupported = list[i].timestampValidBits > 0 && p.limits.timestampPeriod > 0;
                break;
            }
            if (core.physical)
                break;
        }
        if (!core.physical)
            throw std::runtime_error("No Vulkan 1.3 device with a graphics queue");
        VkPhysicalDeviceVulkan13Features supported13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        VkPhysicalDeviceVulkan12Features supported12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        supported12.pNext = &supported13;
        VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        supported.pNext = &supported12;
        vkGetPhysicalDeviceFeatures2(core.physical, &supported);
        if (!supported13.dynamicRendering)
            throw std::runtime_error("Vulkan dynamic rendering is required");
        VkPhysicalDeviceVulkan13Features enabled13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
        enabled13.dynamicRendering = VK_TRUE;
        VkPhysicalDeviceVulkan12Features enabled12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        enabled12.pNext = &enabled13;
        enabled12.samplerMirrorClampToEdge = supported12.samplerMirrorClampToEdge;
        VkPhysicalDeviceFeatures2 enabled{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
        enabled.pNext = &enabled12;
        const auto &f = supported.features;
        enabled.features.shaderClipDistance = f.shaderClipDistance;
        enabled.features.samplerAnisotropy = f.samplerAnisotropy;
        enabled.features.textureCompressionBC = f.textureCompressionBC;
        enabled.features.occlusionQueryPrecise = f.occlusionQueryPrecise;
        mirrorClamp = supported12.samplerMirrorClampToEdge;
        anisotropySupported = f.samplerAnisotropy;
        maxAnisotropy = properties.limits.maxSamplerAnisotropy;
        preciseOcclusion = f.occlusionQueryPrecise;
        clipDistance = f.shaderClipDistance;
        if (!clipDistance)
            std::fprintf(stderr, "[Vulkan] shaderClipDistance unsupported; user clip planes will reject\n");
        const float priority = 1;
        VkDeviceQueueCreateInfo queueInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfo.queueFamilyIndex = family;
        queueInfo.queueCount = 1;
        queueInfo.pQueuePriorities = &priority;
        std::vector<const char *> deviceExtensions;
#if defined(__ANDROID__)
        deviceExtensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
        {
            uint32_t count = 0;
            vkEnumerateDeviceExtensionProperties(core.physical, nullptr, &count, nullptr);
            std::vector<VkExtensionProperties> available(count);
            vkEnumerateDeviceExtensionProperties(core.physical, nullptr, &count, available.data());
            const char *value = std::getenv("DARK_ANDROID_PACING");
            if (!value || std::strcmp(value, "0") != 0)
                for (const auto &e : available)
                    framePacing = framePacing || !std::strcmp(e.extensionName, VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
            if (framePacing)
                deviceExtensions.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        }
#endif
        VkDeviceCreateInfo deviceInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        deviceInfo.pNext = &enabled;
        deviceInfo.queueCreateInfoCount = 1;
        deviceInfo.pQueueCreateInfos = &queueInfo;
        deviceInfo.enabledExtensionCount = uint32_t(deviceExtensions.size());
        deviceInfo.ppEnabledExtensionNames = deviceExtensions.data();
        check(vkCreateDevice(core.physical, &deviceInfo, nullptr, &core.device), "Create Vulkan device");
        device = core.device;
        vkGetDeviceQueue(device, family, 0, &queue);
        vk13.CmdBeginRendering = reinterpret_cast<PFN_vkCmdBeginRendering>(vkGetDeviceProcAddr(device, "vkCmdBeginRendering"));
        vk13.CmdEndRendering = reinterpret_cast<PFN_vkCmdEndRendering>(vkGetDeviceProcAddr(device, "vkCmdEndRendering"));
        vk13.CmdSetCullMode = reinterpret_cast<PFN_vkCmdSetCullMode>(vkGetDeviceProcAddr(device, "vkCmdSetCullMode"));
        vk13.CmdSetDepthBoundsTestEnable = reinterpret_cast<PFN_vkCmdSetDepthBoundsTestEnable>(vkGetDeviceProcAddr(device, "vkCmdSetDepthBoundsTestEnable"));
        vk13.CmdSetDepthCompareOp = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(vkGetDeviceProcAddr(device, "vkCmdSetDepthCompareOp"));
        vk13.CmdSetDepthTestEnable = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(vkGetDeviceProcAddr(device, "vkCmdSetDepthTestEnable"));
        vk13.CmdSetDepthWriteEnable = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(vkGetDeviceProcAddr(device, "vkCmdSetDepthWriteEnable"));
        vk13.CmdSetFrontFace = reinterpret_cast<PFN_vkCmdSetFrontFace>(vkGetDeviceProcAddr(device, "vkCmdSetFrontFace"));
        vk13.CmdSetPrimitiveTopology = reinterpret_cast<PFN_vkCmdSetPrimitiveTopology>(vkGetDeviceProcAddr(device, "vkCmdSetPrimitiveTopology"));
        vk13.CmdSetStencilOp = reinterpret_cast<PFN_vkCmdSetStencilOp>(vkGetDeviceProcAddr(device, "vkCmdSetStencilOp"));
        vk13.CmdSetStencilTestEnable = reinterpret_cast<PFN_vkCmdSetStencilTestEnable>(vkGetDeviceProcAddr(device, "vkCmdSetStencilTestEnable"));
        for (auto entry : {reinterpret_cast<void *>(vk13.CmdBeginRendering),
                           reinterpret_cast<void *>(vk13.CmdEndRendering),
                           reinterpret_cast<void *>(vk13.CmdSetCullMode),
                           reinterpret_cast<void *>(vk13.CmdSetDepthBoundsTestEnable),
                           reinterpret_cast<void *>(vk13.CmdSetDepthCompareOp),
                           reinterpret_cast<void *>(vk13.CmdSetDepthTestEnable),
                           reinterpret_cast<void *>(vk13.CmdSetDepthWriteEnable),
                           reinterpret_cast<void *>(vk13.CmdSetFrontFace),
                           reinterpret_cast<void *>(vk13.CmdSetPrimitiveTopology),
                           reinterpret_cast<void *>(vk13.CmdSetStencilOp),
                           reinterpret_cast<void *>(vk13.CmdSetStencilTestEnable)})
            if (!entry)
                throw std::runtime_error("Vulkan 1.3 device entry points are missing");
        allocator.initialize(core.physical, device);
        graveyard.device = device;
        graveyard.allocator = &allocator;

        const auto depthNeeds = VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
        // D24S8 as the D3D11 renderer uses: depth and stencil share one word,
        // which stencil shadow volumes hit on every covered pixel.
        const char *depth32 = std::getenv("DARK_VULKAN_DEPTH32");
        const bool preferDepth32 = depth32 && std::strcmp(depth32, "1") == 0;
        const bool hasDepth24 = (formatFeatures(VK_FORMAT_D24_UNORM_S8_UINT) & depthNeeds) == depthNeeds;
        if (hasDepth24 && !preferDepth32)
            depthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
        else if ((formatFeatures(VK_FORMAT_D32_SFLOAT_S8_UINT) & depthNeeds) == depthNeeds)
            depthFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
        else if (hasDepth24)
            depthFormat = VK_FORMAT_D24_UNORM_S8_UINT;
        else
            throw std::runtime_error("No sampleable Vulkan depth/stencil format");
        const auto colorNeeds = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                                VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        rgba16Format = (formatFeatures(VK_FORMAT_R16G16B16A16_UNORM) & colorNeeds) == colorNeeds
                           ? VK_FORMAT_R16G16B16A16_UNORM : VK_FORMAT_R16G16B16A16_SFLOAT;
        for (auto format : {VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_FORMAT_A2B10G10R10_UNORM_PACK32})
            if ((formatFeatures(format) & colorNeeds) != colorNeeds)
                throw std::runtime_error("Vulkan color format " + std::to_string(int(format)) + " lacks render/filter support");
        if (!(formatFeatures(VK_FORMAT_R32_SFLOAT) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT))
            throw std::runtime_error("Vulkan R32_SFLOAT cannot be rendered");
        logicalBloomSupported =
            (formatFeatures(VK_FORMAT_R32G32B32A32_SFLOAT) & colorNeeds) == colorNeeds;
        const auto bcNeeds = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                             VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        nativeBcSupported = f.textureCompressionBC &&
                            (formatFeatures(VK_FORMAT_BC1_RGBA_UNORM_BLOCK) & bcNeeds) == bcNeeds &&
                            (formatFeatures(VK_FORMAT_BC3_UNORM_BLOCK) & bcNeeds) == bcNeeds;
        dynamicUniforms = properties.limits.maxDescriptorSetUniformBuffersDynamic >= uniformCount;
        VkPipelineCacheCreateInfo cacheInfo{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
        const auto initial = loadPipelineCache();
        cacheInfo.initialDataSize = initial.size();
        cacheInfo.pInitialData = initial.empty() ? nullptr : initial.data();
        check(vkCreatePipelineCache(device, &cacheInfo, nullptr, &pipelineCache), "Create Vulkan pipeline cache");
    }
    // The driver's compiled pipelines, one file per GPU and driver build: a
    // driver update or another device starts over (Vulkan's cache header
    // carries vendor, device and the driver's pipelineCacheUUID).
    std::vector<char> loadPipelineCache() {
        if (cacheDirectory().empty())
            return {};
        char name[96];
        std::snprintf(name, sizeof name, "vulkan_pipelines_%04x_%04x_%08x.bin", properties.vendorID,
                      properties.deviceID, properties.driverVersion);
        pipelineCachePath = cacheDirectory() / name;
        std::error_code error;
        for (const auto &entry : std::filesystem::directory_iterator(cacheDirectory(), error)) {
            const auto file = entry.path().filename().string();
            if (file.rfind("vulkan_pipelines_", 0) == 0 && entry.path() != pipelineCachePath)
                std::filesystem::remove(entry.path(), error);
        }
        std::vector<char> bytes;
        if (std::FILE *f = std::fopen(pipelineCachePath.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            bytes.resize(size_t(std::max(0L, std::ftell(f))));
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size())
                bytes.clear();
            std::fclose(f);
        }
        uint32_t header[4]{};
        if (bytes.size() >= 16 + VK_UUID_SIZE)
            std::memcpy(header, bytes.data(), sizeof header);
        const bool valid = bytes.size() >= 16 + VK_UUID_SIZE && header[0] >= 16 + VK_UUID_SIZE &&
                           header[1] == VK_PIPELINE_CACHE_HEADER_VERSION_ONE && header[2] == properties.vendorID &&
                           header[3] == properties.deviceID &&
                           !std::memcmp(bytes.data() + 16, properties.pipelineCacheUUID, VK_UUID_SIZE);
        std::fprintf(stderr, "[VulkanCache] pipelines %s (%zu bytes) %s\n", valid ? "loaded" : "new",
                     valid ? bytes.size() : size_t(0), pipelineCachePath.c_str());
        if (!valid)
            bytes.clear();
        savedPipelineCacheBytes = bytes.size();
        return bytes;
    }
    void savePipelineCache() {
        if (pipelineCachePath.empty() || !pipelineCache || pipelineCompiles == savedPipelineCompiles)
            return;
        size_t size = 0;
        if (vkGetPipelineCacheData(device, pipelineCache, &size, nullptr) != VK_SUCCESS || !size)
            return;
        // Compiles that all hit the loaded cache leave it unchanged: skip the rewrite.
        if (size == savedPipelineCacheBytes) {
            savedPipelineCompiles = pipelineCompiles;
            return;
        }
        std::vector<char> bytes(size);
        if (vkGetPipelineCacheData(device, pipelineCache, &size, bytes.data()) != VK_SUCCESS)
            return;
        const auto temporary = pipelineCachePath.string() + ".tmp";
        std::FILE *f = std::fopen(temporary.c_str(), "wb");
        if (!f)
            return;
        const bool written = std::fwrite(bytes.data(), 1, size, f) == size;
        std::fclose(f);
        std::error_code error;
        if (written)
            std::filesystem::rename(temporary, pipelineCachePath, error);
        if (!written || error)
            return;
        savedPipelineCompiles = pipelineCompiles;
        savedPipelineCacheBytes = size;
        std::fprintf(stderr, "[VulkanCache] pipelines saved (%zu bytes, %llu compiled)\n", size,
                     (unsigned long long)pipelineCompiles);
    }
    void createWindowSurface() {
#if defined(__ANDROID__)
        if (!window)
            return;
        VkAndroidSurfaceCreateInfoKHR info{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
        info.window = static_cast<ANativeWindow *>(window);
        check(vkCreateAndroidSurfaceKHR(core.instance, &info, nullptr, &windowSurface), "Create Android surface");
#endif
    }
    void createLayouts() {
        const auto stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        auto layout = [&](const std::vector<VkDescriptorSetLayoutBinding> &bindings) {
            VkDescriptorSetLayoutCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
            info.bindingCount = uint32_t(bindings.size());
            info.pBindings = bindings.data();
            VkDescriptorSetLayout result = VK_NULL_HANDLE;
            check(vkCreateDescriptorSetLayout(device, &info, nullptr, &result), "Create Vulkan set layout");
            return result;
        };
        std::vector<VkDescriptorSetLayoutBinding> bindings;
        for (auto binding : uniformBindings)
            bindings.push_back({binding, dynamicUniforms ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC
                                                         : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, stages, nullptr});
        uniformSetLayout = layout(bindings);
        bindings.clear();
        for (uint32_t slot = 0; slot < 16; ++slot) {
            bindings.push_back({Vulkan::textureBinding + slot, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, stages, nullptr});
            bindings.push_back({Vulkan::samplerBinding + slot, VK_DESCRIPTOR_TYPE_SAMPLER, 1, stages, nullptr});
        }
        // USER_CLIP 2 fetches the immutable vertices and expanded indices.
        for (uint32_t slot = 16; slot < 18; ++slot)
            bindings.push_back({Vulkan::storageBinding + slot, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, stages, nullptr});
        resourceSetLayout = layout(bindings);
        nativeSetLayout = layout({{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr},
                                  {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr}});
        const std::array<VkDescriptorSetLayout, 2> worldSets{uniformSetLayout, resourceSetLayout};
        VkPipelineLayoutCreateInfo info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        info.setLayoutCount = 2;
        info.pSetLayouts = worldSets.data();
        check(vkCreatePipelineLayout(device, &info, nullptr, &worldLayout), "Create Vulkan world layout");
        const VkPushConstantRange push{stages, 0, 64};
        info.setLayoutCount = 1;
        info.pSetLayouts = &nativeSetLayout;
        info.pushConstantRangeCount = 1;
        info.pPushConstantRanges = &push;
        check(vkCreatePipelineLayout(device, &info, nullptr, &nativeLayout), "Create Vulkan native layout");
    }
    // Debug names carry no semantics, but Adreno's compiler (Adreno 840, driver
    // 0842.19) fails pipeline creation with VK_ERROR_UNKNOWN when a vertex input
    // that reaches a varying is named like glslang's HLSL flattening, e.g.
    // "input.tex[0]". Reflection reads the names before this, so drop
    // OpName/OpMemberName from every module handed to the driver.
    static std::vector<uint32_t> stripDebugNames(const std::vector<uint32_t> &words) {
        if (words.size() < 5)
            return words;
        std::vector<uint32_t> out(words.begin(), words.begin() + 5);
        out.reserve(words.size());
        for (size_t i = 5; i < words.size();) {
            const uint32_t count = words[i] >> 16, opcode = words[i] & 0xffff;
            if (!count || i + count > words.size())
                return words; // malformed: let the driver report it
            if (opcode != 5 /* OpName */ && opcode != 6 /* OpMemberName */)
                out.insert(out.end(), words.begin() + i, words.begin() + i + count);
            i += count;
        }
        return out;
    }
    VkShaderModule createModule(const std::vector<uint32_t> &source) {
        const auto words = stripDebugNames(source);
        VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        info.codeSize = words.size() * sizeof(uint32_t);
        info.pCode = words.data();
        VkShaderModule module = VK_NULL_HANDLE;
        check(vkCreateShaderModule(device, &info, nullptr, &module), "Create Vulkan shader module");
        modules.push_back(module);
        return module;
    }
    Shader glsl(const char *source, bool vertex) {
        Shader shader;
        try {
            shader.module = createModule(Vulkan::compileGlsl(source, vertex));
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[VulkanShader] native GLSL:\n%s\n", source);
            throw;
        }
        return shader;
    }
    void createNativeShaders() {
        namespace G = Vulkan::NativeGlsl;
        native.simpleVertex = glsl(G::simpleVertex, true);
        native.simpleVertex.stride = sizeof(SimpleVertex);
        native.simpleVertex.attributes = {{0, 0, VK_FORMAT_R32G32B32_SFLOAT, uint32_t(offsetof(SimpleVertex, position))},
                                          {1, 0, VK_FORMAT_R32G32_SFLOAT, uint32_t(offsetof(SimpleVertex, uv))},
                                          {2, 0, VK_FORMAT_R32G32B32A32_SFLOAT, uint32_t(offsetof(SimpleVertex, color))}};
        native.alphaFragment = glsl(G::alphaFragment, false);
        native.colorFragment = glsl(G::colorFragment, false);
        native.videoFragment = glsl(G::videoFragment, false);
        native.screenVertex = glsl(G::screenVertex, true);
        native.transferColor = glsl(G::transferColor, false);
        native.transferDepth = glsl(G::transferDepth, false);
        native.maskedColor = glsl(G::maskedColor, false);
        native.maskedColorDepth = glsl(G::maskedColorDepth, false);
        native.logicalBloom = glsl(G::logicalBloomFragment, false);
        native.clearVertex = glsl(G::clearVertex, true);
        native.clearFragment = glsl(G::clearFragment, false);
        native.display = glsl(G::displayFragment, false);
        native.displayTexel = glsl(G::displayTexelFragment, false);
        native.fxaa = glsl(G::fxaaFragment, false);
    }

    BufferPtr createBuffer(VkDeviceSize size, VkBufferUsageFlags usage, bool host,
                           VkMemoryPropertyFlags preferred = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) {
        auto result = std::make_shared<GpuBuffer>();
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = std::max<VkDeviceSize>(size, 4);
        info.usage = usage;
        check(vkCreateBuffer(device, &info, nullptr, &result->buffer), "Create Vulkan buffer");
        result->owner = &graveyard; // From here the destructor releases the handle.
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, result->buffer, &requirements);
        const auto required = host ? VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                   : VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        result->memory = allocator.allocate(requirements, required, host ? preferred : 0, true);
        check(vkBindBufferMemory(device, result->buffer, result->memory.memory, result->memory.offset),
              "Bind Vulkan buffer memory");
        result->size = info.size;
        return result;
    }
    ImagePtr createImage(uint32_t w, uint32_t h, VkFormat format, VkImageUsageFlags usage, uint32_t layers = 1,
                         uint32_t levels = 1, bool cube = false) {
        if (!w || !h || w > 16384 || h > 16384)
            throw std::invalid_argument("Unsupported Vulkan texture extent");
        auto result = std::make_shared<GpuImage>();
        VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        info.flags = cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0;
        info.imageType = VK_IMAGE_TYPE_2D;
        info.format = format;
        info.extent = {w, h, 1};
        info.mipLevels = levels;
        info.arrayLayers = layers;
        info.samples = VK_SAMPLE_COUNT_1_BIT;
        info.tiling = VK_IMAGE_TILING_OPTIMAL;
        info.usage = usage;
        info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        check(vkCreateImage(device, &info, nullptr, &result->image), "Create Vulkan image");
        result->owner = &graveyard;
        result->format = format;
        result->width = w;
        result->height = h;
        result->layers = layers;
        result->levels = levels;
        result->cube = cube;
        result->depth = format == VK_FORMAT_D32_SFLOAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT;
        VkMemoryRequirements requirements{};
        vkGetImageMemoryRequirements(device, result->image, &requirements);
        result->memory = allocator.allocate(requirements, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, 0, false);
        result->allocatedBytes = size_t(requirements.size);
        check(vkBindImageMemory(device, result->image, result->memory.memory, result->memory.offset),
              "Bind Vulkan image memory");
        createViews(*result, usage);
        return result;
    }
    void createViews(GpuImage &image, VkImageUsageFlags usage) {
        VkImageViewCreateInfo view{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        view.image = image.image;
        view.format = image.format;
        if (usage & VK_IMAGE_USAGE_SAMPLED_BIT) {
            view.viewType = image.cube ? VK_IMAGE_VIEW_TYPE_CUBE : VK_IMAGE_VIEW_TYPE_2D;
            // A sampled depth/stencil view may expose only one aspect.
            view.subresourceRange = {image.depth ? VkImageAspectFlags(VK_IMAGE_ASPECT_DEPTH_BIT)
                                                 : VkImageAspectFlags(VK_IMAGE_ASPECT_COLOR_BIT),
                                     0, image.levels, 0, image.layers};
            check(vkCreateImageView(device, &view, nullptr, &image.view), "Create Vulkan image view");
        }
        if (usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))
            for (uint32_t layer = 0; layer < image.layers; ++layer) {
                view.viewType = VK_IMAGE_VIEW_TYPE_2D;
                view.subresourceRange = {image.aspects(), 0, 1, layer, 1};
                VkImageView attachment = VK_NULL_HANDLE;
                check(vkCreateImageView(device, &view, nullptr, &attachment), "Create Vulkan attachment view");
                image.layerViews.push_back(attachment);
            }
    }

    // Frames and command recording.
    std::unique_ptr<Frame> newFrame() {
        auto frame = std::make_unique<Frame>();
        VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        poolInfo.flags = 0; // Buffers are reused every frame, not short-lived.
        poolInfo.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &poolInfo, nullptr, &frame->pool), "Create Vulkan command pool");
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = frame->pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 2;
        std::array<VkCommandBuffer, 2> buffers{};
        check(vkAllocateCommandBuffers(device, &allocate, buffers.data()), "Allocate Vulkan command buffers");
        frame->command = buffers[0];
        frame->upload = buffers[1];
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(device, &fenceInfo, nullptr, &frame->fence), "Create Vulkan fence");
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &frame->acquire), "Create Vulkan semaphore");
        VkQueryPoolCreateInfo queryInfo{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        queryInfo.queryType = VK_QUERY_TYPE_OCCLUSION;
        queryInfo.queryCount = querySlotLimit;
        check(vkCreateQueryPool(device, &queryInfo, nullptr, &frame->occlusion), "Create Vulkan occlusion queries");
        if (timestampsSupported) {
            queryInfo.queryType = VK_QUERY_TYPE_TIMESTAMP;
            queryInfo.queryCount = 2;
            check(vkCreateQueryPool(device, &queryInfo, nullptr, &frame->timestamps), "Create Vulkan timestamps");
            if (passProfile) {
                queryInfo.queryCount = passProfileLimit * 2;
                check(vkCreateQueryPool(device, &queryInfo, nullptr, &frame->passStamps), "Create Vulkan pass timestamps");
            }
        }
        return frame;
    }
    void ensureCommand() {
        if (current)
            return;
        retire(false);
        while (submitted.size() >= maximumFramesInFlight)
            retire(true, true);
        std::unique_ptr<Frame> frame;
        if (!spareFrames.empty()) {
            frame = std::move(spareFrames.back());
            spareFrames.pop_back();
        } else
            frame = newFrame();
        check(vkResetFences(device, 1, &frame->fence), "Reset Vulkan fence");
        check(vkResetCommandPool(device, frame->pool, 0), "Reset Vulkan command pool");
        for (auto pool : frame->descriptorPools)
            vkResetDescriptorPool(device, pool, 0);
        frame->resourceSets.clear();
        frame->descriptorPool = frame->uniformChunk = frame->stream = 0;
        frame->uniformOffset = frame->streamOffset = 0;
        frame->queries.clear();
        frame->uploadOpen = frame->timestamped = frame->presented = false;
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(frame->command, &begin), "Begin Vulkan command buffer");
        vkCmdResetQueryPool(frame->command, frame->occlusion, 0, querySlotLimit);
        if (frame->timestamps) {
            vkCmdResetQueryPool(frame->command, frame->timestamps, 0, 2);
            vkCmdWriteTimestamp(frame->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, frame->timestamps, 0);
            frame->timestamped = true;
        }
        if (frame->passStamps)
            vkCmdResetQueryPool(frame->command, frame->passStamps, 0, passProfileLimit * 2);
        frame->passRecords.clear();
        frame->serial = graveyard.recordingSerial;
        current = std::move(frame);
        commandFrameId = 0;
        querySlots = 0;
        for (auto &cache : uniformCache)
            cache.valid = false;
        invalidateBindings();
    }
    VkCommandBuffer command() {
        ensureCommand();
        return current->command;
    }
    // Uploads run in a second command buffer submitted ahead of the frame, so
    // a new texture never splits the render pass that is about to sample it.
    VkCommandBuffer uploadCommand() {
        ensureCommand();
        if (!current->uploadOpen) {
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            check(vkBeginCommandBuffer(current->upload, &begin), "Begin Vulkan upload buffer");
            current->uploadOpen = true;
        }
        return current->upload;
    }
    struct StreamSlice {
        BufferPtr owner;
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        uint8_t *data = nullptr;
    };
    // Per-frame host-visible ring for staging, immediate geometry and
    // readback-free transient data. Reused once the frame's fence signals.
    StreamSlice stream(VkDeviceSize size, VkDeviceSize alignment = 16) {
        ensureCommand();
        constexpr auto usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                               VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (size > streamChunkBytes / 2) {
            auto dedicated = createBuffer(size, usage, true);
            return {dedicated, dedicated->buffer, 0, dedicated->mapped()};
        }
        auto &f = *current;
        auto offset = alignUp(f.streamOffset, alignment);
        if (f.stream < f.streams.size() && offset + size > streamChunkBytes) {
            ++f.stream;
            offset = 0;
        }
        if (f.stream == f.streams.size())
            f.streams.push_back(createBuffer(streamChunkBytes, usage, true));
        auto &chunk = f.streams[f.stream];
        f.streamOffset = offset + size;
        return {chunk, chunk->buffer, offset, chunk->mapped() + offset};
    }
    VkDescriptorSet allocateSet(VkDescriptorSetLayout layout) {
        ensureCommand();
        auto &f = *current;
        for (;;) {
            if (f.descriptorPool == f.descriptorPools.size()) {
                const std::array<VkDescriptorPoolSize, 5> sizes{{{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 12 * 512},
                                                                {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 16 * 1024},
                                                                {VK_DESCRIPTOR_TYPE_SAMPLER, 16 * 1024},
                                                                {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * 1024},
                                                                {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2 * 1024}}};
                VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                info.maxSets = 1024;
                info.poolSizeCount = uint32_t(sizes.size());
                info.pPoolSizes = sizes.data();
                VkDescriptorPool pool = VK_NULL_HANDLE;
                check(vkCreateDescriptorPool(device, &info, nullptr, &pool), "Create Vulkan descriptor pool");
                f.descriptorPools.push_back(pool);
            }
            VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            info.descriptorPool = f.descriptorPools[f.descriptorPool];
            info.descriptorSetCount = 1;
            info.pSetLayouts = &layout;
            VkDescriptorSet set = VK_NULL_HANDLE;
            const auto result = vkAllocateDescriptorSets(device, &info, &set);
            if (result == VK_SUCCESS)
                return set;
            if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL)
                throw failure("Allocate Vulkan descriptor set", result);
            ++f.descriptorPool;
        }
    }

    // Barriers follow each image's last use in recording order. Reads in the
    // same layout need none; layout changes and any write hazard need one.
    void transition(GpuImage &image, VkImageLayout layout, VkPipelineStageFlags stages, VkAccessFlags access,
                    bool write) {
        if (image.clearPending && !attachingForPass)
            flushClear(image);
        if (image.layout == layout && !image.written && !write) {
            image.stages |= stages;
            image.access |= access;
            return;
        }
        if (pass.open)
            ++passBreaks.barrier;
        endPass();
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = image.written ? image.access : 0;
        barrier.dstAccessMask = access;
        barrier.oldLayout = image.layout;
        barrier.newLayout = layout;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image.image;
        barrier.subresourceRange = {image.aspects(), 0, image.levels, 0, image.layers};
        vkCmdPipelineBarrier(command(), image.stages, stages, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        image.layout = layout;
        image.stages = stages;
        image.access = access;
        image.written = write;
    }
    void sampled(GpuImage &image, bool general = false) {
        transition(image, general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                   shaderStages(), VK_ACCESS_SHADER_READ_BIT, false);
    }
    struct Attachment {
        ImagePtr image;
        uint32_t layer = 0;
        VkAttachmentLoadOp load = VK_ATTACHMENT_LOAD_OP_LOAD;
        VkClearValue clear{};
    };
    void openPass(const Attachment &color, const Attachment &depth,
                  VkAttachmentLoadOp stencilLoad = VK_ATTACHMENT_LOAD_OP_LOAD, bool general = false,
                  bool allowQuery = false) {
        ensureCommand();
        endPass();
        VkRenderingAttachmentInfo colorInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingAttachmentInfo depthInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingAttachmentInfo stencilInfo{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
        VkExtent2D extent{UINT32_MAX, UINT32_MAX};
        // Pending clears fold into this pass only on layer 0; otherwise record them now.
        for (const auto *a : {&color, &depth})
            if (a->image && a->image->clearPending && a->layer != 0)
                flushClear(*a->image);
        struct Attaching {
            bool &flag;
            explicit Attaching(bool &value) : flag(value) { flag = true; }
            ~Attaching() { flag = false; }
        } attaching(attachingForPass);
        if (color.image) {
            auto &image = *color.image;
            const auto layout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            transition(image, layout, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                       VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, true);
            colorInfo.imageView = image.layerViews.at(color.layer);
            colorInfo.imageLayout = layout;
            colorInfo.loadOp = color.load;
            colorInfo.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            colorInfo.clearValue = color.clear;
            if (image.clearPending) {
                colorInfo.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                colorInfo.clearValue = image.pendingClear;
                image.clearPending = false;
                ++passBreaks.foldedClears;
            }
            info.colorAttachmentCount = 1;
            info.pColorAttachments = &colorInfo;
            extent = {std::min(extent.width, image.width), std::min(extent.height, image.height)};
        }
        if (depth.image) {
            auto &image = *depth.image;
            const auto layout = general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            transition(image, layout,
                       VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                       VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                       true);
            depthInfo.imageView = image.layerViews.at(depth.layer);
            depthInfo.imageLayout = layout;
            depthInfo.loadOp = depth.load;
            depthInfo.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            depthInfo.clearValue = depth.clear;
            stencilInfo = depthInfo;
            stencilInfo.loadOp = stencilLoad;
            if (image.clearPending) {
                if (image.pendingDepthLoad == VK_ATTACHMENT_LOAD_OP_CLEAR)
                    depthInfo.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                if (image.pendingStencilLoad == VK_ATTACHMENT_LOAD_OP_CLEAR)
                    stencilInfo.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                depthInfo.clearValue = stencilInfo.clearValue = image.pendingClear;
                image.clearPending = false;
                ++passBreaks.foldedClears;
            }
            info.pDepthAttachment = &depthInfo;
            info.pStencilAttachment = &stencilInfo;
            extent = {std::min(extent.width, image.width), std::min(extent.height, image.height)};
        }
        if (extent.width == UINT32_MAX)
            throw std::logic_error("Vulkan render pass without attachments");
        // transition() may have closed a previous pass; this one starts clean.
        info.renderArea = {{0, 0}, extent};
        info.layerCount = 1;
        if (current->passStamps && current->passRecords.size() < passProfileLimit) {
            const uint32_t flags = (color.image ? 1u : 0u) | (depth.image ? 2u : 0u) |
                                   (colorInfo.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? 4u : 0u) |
                                   (depthInfo.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD ? 8u : 0u) |
                                   (colorInfo.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? 16u : 0u) |
                                   (depthInfo.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR ? 32u : 0u);
            current->passRecords.push_back({extent.width, extent.height,
                                            color.image ? uint32_t(color.image->format) : 0u, flags, 0});
            if (passProfileFrames == 299 && current->passRecords.size() <= 80) {
                char text[160];
                std::snprintf(text, sizeof text, "%zu:%ux%u f%u x%x c%p d%p prev=%s:%u\n", current->passRecords.size(),
                              extent.width, extent.height, color.image ? uint32_t(color.image->format) : 0u, flags,
                              (void *)color.image.get(), (void *)depth.image.get(), lastCloser, lastCloserLine);
                passSequence += text;
            }
            vkCmdWriteTimestamp(current->command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, current->passStamps,
                                uint32_t(current->passRecords.size() - 1) * 2);
            pass.profiled = true;
        }
        vk13.CmdBeginRendering(current->command, &info);
        pass.open = true;
        pass.color = color.image;
        pass.depth = depth.image;
        pass.layer = color.image ? color.layer : depth.layer;
        pass.extent = extent;
        pass.general = general;
        ++queryCounters.renderEncoders;
        if (allowQuery)
            beginQuerySegment();
    }
    // Occlusion queries begin and end inside an open pass: Vulkan, unlike
    // Metal encoders, needs no pass break, and on tiled GPUs each break
    // stores and reloads the attachments.
    void beginQuerySegment() {
        if (!pass.open || pass.query || activeQuery == SIZE_MAX)
            return;
        if (querySlots >= querySlotLimit)
            throw std::runtime_error("Vulkan occlusion query budget exceeded");
        vkCmdBeginQuery(current->command, current->occlusion, querySlots,
                        preciseOcclusion ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
        pass.querySlot = querySlots;
        queries[activeQuery].segments.push_back(querySlots++);
        ++queryCounters.segments;
        pass.query = true;
    }
    void endQuerySegment() {
        if (!pass.open || !pass.query)
            return;
        vkCmdEndQuery(current->command, current->occlusion, pass.querySlot);
        pass.query = false;
    }
    // Record a deferred full clear as its own pass (the image is about to be
    // read, copied, or attached at another layer).
    void flushClear(GpuImage &image) {
        if (!image.clearPending)
            return;
        ++passBreaks.flushedClears;
        image.clearPending = false; // Before openPass, which would fold it again.
        const ImagePtr *owner = nullptr;
        for (const auto &p : pendingClears)
            if (p.get() == &image)
                owner = &p;
        if (!owner)
            return;
        const ImagePtr keep = *owner;
        Attachment attachment{keep, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, image.pendingClear};
        if (image.depth) {
            attachment.load = image.pendingDepthLoad;
            openPass({}, attachment, image.pendingStencilLoad);
        } else
            openPass(attachment, {});
        endPass();
    }
    void flushAllClears() {
        auto list = std::move(pendingClears);
        pendingClears.clear();
        for (auto &image : list)
            if (image && image->clearPending) {
                pendingClears.push_back(image); // flushClear looks the owner up here.
                flushClear(*image);
                pendingClears.clear();
            }
    }
    // DARK_VULKAN_COST_PROBE=1 rotates through reduced renders, 120 frames
    // each, and logs the GPU time of every one. 0 normal, 1 merged with shader
    // depth, 2 merged without it (shadows break), 3 stencil volumes and 4 color
    // draws and 5 all world draws scissored to a few pixels.
    static constexpr uint64_t probeFrames = 120, probePhases = 6;
    const bool costProbe = [] {
        const char *value = std::getenv("DARK_VULKAN_COST_PROBE");
        return value && std::strcmp(value, "1") == 0;
    }();
    unsigned probePhase = 0;
    struct ProbeTotal {
        double ms = 0;
        uint64_t frames = 0;
    };
    std::array<ProbeTotal, probePhases> probeTotals{};
    static unsigned probePhaseOf(uint64_t frame) { return unsigned(frame / probeFrames % probePhases); }
    void recordProbe(uint64_t frame, double ms) {
        const auto phase = probePhaseOf(frame);
        const auto position = frame % probeFrames;
        if (position >= 30 && ms >= 0) { // Skip the switch and the clock ramp.
            probeTotals[phase].ms += ms;
            ++probeTotals[phase].frames;
        }
        if (position != probeFrames - 1)
            return;
        const auto now = std::chrono::duration<double>(std::chrono::system_clock::now().time_since_epoch()).count();
        const auto &t = probeTotals[phase];
        std::fprintf(stderr, "[CostProbe] t=%.1f phase=%u gpu=%.2fms frames=%llu\n", now, phase,
                     t.frames ? t.ms / double(t.frames) : 0.0, (unsigned long long)t.frames);
        probeTotals[phase] = {};
    }
    int mergeDepthOnlyDraws = [] {
        // Off by default: it broke textures and froze gameplay on the Thor.
        // 1 gives merged draws a constant fragment shader; 2 leaves the
        // pipeline without a fragment stage, as the broken build did; 3 also
        // writes the depth from the fragment shader. The merged draws are
        // stencil shadow volumes, whose depth-fail counts a coarse (LRZ)
        // depth reject would lose.
        const char *value = std::getenv("DARK_VULKAN_MERGE_DEPTH_ONLY");
        return value ? std::atoi(value) : 0;
    }();
    // Diagnostic bitmask of merged draws to leave in their own pass: 1 stencil,
    // 2 game fragment shader, 4 attachments of different sizes, 8 depth writes,
    // 16 inside a visibility query. 32 merges but rebinds all state around it.
    const unsigned mergeSkip = [] {
        const char *value = std::getenv("DARK_VULKAN_MERGE_SKIP");
        return value ? unsigned(std::atoi(value)) : 0u;
    }();
    std::array<uint64_t, 5> mergeKinds{};
    uint64_t mergedDepthOnlyDraws = 0, lostQueries = 0;
    static constexpr uint32_t passProfileLimit = 256;
    const bool passProfile = [] {
        const char *value = std::getenv("DARK_VULKAN_PASS_PROFILE");
        return value && std::strcmp(value, "1") == 0;
    }();
    struct PassTotal {
        double ms = 0;
        uint64_t count = 0, draws = 0;
    };
    std::map<std::array<uint32_t, 4>, PassTotal> passTotals;
    uint64_t passProfileFrames = 0;
    const char *lastCloser = "";
    unsigned lastCloserLine = 0;
    std::string passSequence;
    double passProfileFrameMs = 0;
    void collectPassProfile(Frame &f) {
        const auto n = uint32_t(f.passRecords.size());
        std::vector<uint64_t> stamps(size_t(n) * 2);
        if (vkGetQueryPoolResults(device, f.passStamps, 0, n * 2, stamps.size() * sizeof(uint64_t), stamps.data(),
                                  sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
            return;
        for (uint32_t i = 0; i < n; ++i) {
            const auto &r = f.passRecords[i];
            if (stamps[i * 2 + 1] < stamps[i * 2])
                continue;
            auto &t = passTotals[{r.width, r.height, r.colorFormat, r.flags}];
            t.ms += double(stamps[i * 2 + 1] - stamps[i * 2]) * properties.limits.timestampPeriod / 1e6;
            ++t.count;
            t.draws += r.draws;
        }
        passProfileFrameMs += f.timing.gpuMilliseconds > 0 ? f.timing.gpuMilliseconds : 0;
        if (++passProfileFrames < 300)
            return;
        std::vector<std::pair<std::array<uint32_t, 4>, PassTotal>> sorted(passTotals.begin(), passTotals.end());
        std::sort(sorted.begin(), sorted.end(), [](auto &a, auto &b) { return a.second.ms > b.second.ms; });
        double total = 0;
        for (auto &e : sorted)
            total += e.second.ms;
        std::fprintf(stderr, "[PassProfile] frames=%llu gpuFrame=%.2fms passes=%.2fms/frame kinds=%zu\n",
                     (unsigned long long)passProfileFrames, passProfileFrameMs / passProfileFrames,
                     total / passProfileFrames, sorted.size());
        for (size_t i = 0; i < sorted.size() && i < 16; ++i) {
            const auto &[k, t] = sorted[i];
            std::fprintf(stderr,
                         "[PassProfile] %ux%u fmt=%u flags=0x%x perFrame=%.2f ms=%.3f/frame draws=%.1f/pass\n", k[0],
                         k[1], k[2], k[3], double(t.count) / passProfileFrames, t.ms / passProfileFrames,
                         t.count ? double(t.draws) / t.count : 0.0);
        }
        for (size_t start = 0; start < passSequence.size();) {
            auto end = passSequence.find('\n', start);
            std::fprintf(stderr, "[PassSeq] %s\n", passSequence.substr(start, end - start).c_str());
            start = end + 1;
        }
        passSequence.clear();
        passTotals.clear();
        passProfileFrames = 0;
        passProfileFrameMs = 0;
    }
    void endPass(const char *closer = __builtin_FUNCTION(), unsigned line = __builtin_LINE()) {
        if (!pass.open)
            return;
        lastCloser = closer;
        lastCloserLine = line;
        if (pass.query)
            vkCmdEndQuery(current->command, current->occlusion, pass.querySlot);
        vk13.CmdEndRendering(current->command);
        if (pass.profiled)
            vkCmdWriteTimestamp(current->command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, current->passStamps,
                                uint32_t(current->passRecords.size() - 1) * 2 + 1);
        pass = {};
        invalidateBindings();
    }
    // Metal begin(): reuse the open pass for the same attachments, else load.
    void begin(const ImagePtr &color, const ImagePtr &depth, bool general = false) {
        ensureCommand();
        if (pass.open && pass.color == color && pass.depth == depth && pass.layer == 0 && pass.general == general) {
            if (activeQuery == SIZE_MAX)
                endQuerySegment();
            else
                beginQuerySegment();
            return;
        }
        ++(pass.open ? passBreaks.target : passBreaks.reopen);
        openPass({color, 0, VK_ATTACHMENT_LOAD_OP_LOAD, {}}, {depth, 0, VK_ATTACHMENT_LOAD_OP_LOAD, {}},
                 VK_ATTACHMENT_LOAD_OP_LOAD, general, true);
    }
    void invalidateBindings() {
        boundPipeline = VK_NULL_HANDLE;
        worldStateValid = depthStateValid = false;
        boundVertex = VK_NULL_HANDLE;
        boundUniformSet = VK_NULL_HANDLE;
        resourcesBound = false;
    }

    void submit(bool wait = true, const PresentRequest *present = nullptr) {
        if (current)
            flushAllClears();
        endPass();
        if (current) {
            auto &f = *current;
            if (f.timestamped)
                vkCmdWriteTimestamp(f.command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, f.timestamps, 1);
            if (f.uploadOpen)
                check(vkEndCommandBuffer(f.upload), "End Vulkan upload buffer");
            check(vkEndCommandBuffer(f.command), "End Vulkan command buffer");
            f.timing = timing;
            f.timing.submittedFrameId = commandFrameId;
            f.timing.completedFrameId = 0;
            f.timing.gpuSucceeded = false;
            f.timing.completedIntegrity = {};
            f.queries = std::move(queries);
            f.scale = scale;
            std::array<VkCommandBuffer, 2> buffers{};
            uint32_t bufferCount = 0;
            if (f.uploadOpen)
                buffers[bufferCount++] = f.upload;
            buffers[bufferCount++] = f.command;
            const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            VkSubmitInfo info{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            info.commandBufferCount = bufferCount;
            info.pCommandBuffers = buffers.data();
            if (present) {
                info.waitSemaphoreCount = 1;
                info.pWaitSemaphores = &f.acquire;
                info.pWaitDstStageMask = &waitStage;
                info.signalSemaphoreCount = 1;
                info.pSignalSemaphores = &presentSemaphores.at(present->image);
            }
            const auto result = vkQueueSubmit(queue, 1, &info, f.fence);
            queries.clear();
            querySlots = 0;
            activeQuery = SIZE_MAX;
            if (result != VK_SUCCESS) {
                // The buffers never reached the queue; recycle the frame.
                current.reset();
                throw failure("Submit Vulkan command buffer", result);
            }
            if (commandFrameId)
                timing.submittedFrameId = commandFrameId;
            submitted.push_back(std::move(current));
            ++graveyard.recordingSerial;
            commandFrameId = 0;
            if (present) {
                VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
                presentInfo.waitSemaphoreCount = 1;
                presentInfo.pWaitSemaphores = &presentSemaphores[present->image];
                presentInfo.swapchainCount = 1;
                presentInfo.pSwapchains = &swapchain;
                presentInfo.pImageIndices = &present->image;
                VkPresentTimeGOOGLE presentTime{++presentId, nextPresentTime()};
                VkPresentTimesInfoGOOGLE presentTimes{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE};
                presentTimes.swapchainCount = 1;
                presentTimes.pTimes = &presentTime;
                if (presentTime.desiredPresentTime)
                    presentInfo.pNext = &presentTimes;
                const auto presented = vkQueuePresentKHR(queue, &presentInfo);
                if (presented == VK_ERROR_OUT_OF_DATE_KHR || presented == VK_ERROR_SURFACE_LOST_KHR
#if !defined(__ANDROID__)
                    || presented == VK_SUBOPTIMAL_KHR
#endif
                    )
                    swapchainDirty = true;
                else if (presented != VK_SUCCESS && presented != VK_SUBOPTIMAL_KHR)
                    throw failure("Present Vulkan swapchain image", presented);
            }
        }
        retire(wait);
    }
    void retire(bool wait, bool one = false) {
        while (!submitted.empty()) {
            auto &f = *submitted.front();
            auto status = vkGetFenceStatus(device, f.fence);
            if (status == VK_NOT_READY) {
                if (!wait)
                    break;
                const auto start = std::chrono::steady_clock::now();
                status = vkWaitForFences(device, 1, &f.fence, VK_TRUE, UINT64_MAX);
                timing.cpuWaitMilliseconds +=
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            }
            if (status != VK_SUCCESS)
                throw failure("Vulkan command execution", status);
            const uint64_t frameId = f.timing.submittedFrameId;
            if (frameId) {
                f.timing.completedFrameId = frameId;
                f.timing.gpuSucceeded = true;
                f.timing.gpuMilliseconds = -1;
                if (f.timestamped) {
                    std::array<uint64_t, 2> stamps{};
                    if (vkGetQueryPoolResults(device, f.timestamps, 0, 2, sizeof(stamps), stamps.data(),
                                              sizeof(uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS &&
                        stamps[1] >= stamps[0])
                        f.timing.gpuMilliseconds =
                            double(stamps[1] - stamps[0]) * properties.limits.timestampPeriod / 1e6;
                }
                if (costProbe)
                    recordProbe(frameId, f.timing.gpuMilliseconds);
                if (f.passStamps && !f.passRecords.empty())
                    collectPassProfile(f);
                timing.completedFrameId = frameId;
                timing.gpuMilliseconds = f.timing.gpuMilliseconds;
                timing.completedIntegrity = {};
                timing.gpuSucceeded = true;
                if (completionCount == completedTimings.size()) {
                    ++timing.droppedCompletionRecords;
                    completionHead = (completionHead + 1) % completedTimings.size();
                    --completionCount;
                }
                f.timing.droppedCompletionRecords = timing.droppedCompletionRecords;
                completedTimings[(completionHead + completionCount) % completedTimings.size()] = f.timing;
                ++completionCount;
            }
            uint32_t used = 0;
            for (const auto &query : f.queries)
                for (auto slot : query.segments)
                    used = std::max(used, slot + 1);
            if (used) {
                // The fence has signalled, so results are ready. Never wait: a
                // query the driver lost would block the frame loop forever.
                std::vector<std::array<uint64_t, 2>> samples(used);
                const auto result = vkGetQueryPoolResults(device, f.occlusion, 0, used, used * sizeof(samples[0]),
                                                          samples.data(), sizeof(samples[0]),
                                                          VK_QUERY_RESULT_64_BIT |
                                                              VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
                const bool readable = result == VK_SUCCESS || result == VK_NOT_READY;
                for (auto &query : f.queries) {
                    uint64_t total = 0;
                    for (auto slot : query.segments) {
                        if (samples[slot][1]) {
                            total += samples[slot][0];
                            continue;
                        }
                        // Lost result: report the object as visible.
                        total += uint64_t(f.scale) * f.scale;
                        if (!lostQueries++)
                            std::fprintf(stderr, "[VulkanQuery] occlusion result missing after the fence\n");
                    }
                    // Samples count physical pixels; the engine expects logical ones.
                    if (readable && query.query && query.query->result)
                        query.query->result->samples.store(total / (uint64_t(f.scale) * f.scale),
                                                           std::memory_order_release);
                }
            }
            f.queries.clear();
            graveyard.collect(f.serial);
            spareFrames.push_back(std::move(submitted.front()));
            submitted.pop_front();
            if (one)
                break;
        }
    }

    // Shaders.
    Shader hlsl(const std::string &source, std::string_view entry, bool vertex) {
        Vulkan::TranslatedShader translated;
        uint64_t key = fnv1a(0xcbf29ce484222325ull, DARK_SHADER_TRANSLATOR_HASH, sizeof(DARK_SHADER_TRANSLATOR_HASH));
        key = fnv1a(key, entry.data(), entry.size());
        key = fnv1a(key, &vertex, 1);
        key = fnv1a(key, source.data(), source.size());
        if (translationCache.find(key, translated)) {
            ++translationHits;
        } else {
            try {
                translated = Vulkan::translateHlsl(source, entry, vertex);
            } catch (const std::exception &) {
                if (envFlag("DARK_VULKAN_DUMP_SHADERS"))
                    std::fprintf(stderr, "[VulkanShader] failed HLSL:\n%s\n", source.c_str());
                throw;
            }
            translationCache.store(key, translated);
        }
        Shader shader;
        shader.module = createModule(translated.spirv);
        if (keepSpirv)
            shader.spirv = translated.spirv;
        shader.entry = translated.entry;
        shader.textures = translated.textures;
        shader.cubes = translated.cubes;
        shader.varyingMask = translated.varyingMask;
        shader.mayDiscard = translated.mayDiscard;
        shader.world = true;
        if (vertex) {
            using V = Native::WorldVertex;
            shader.stride = sizeof(V);
            for (const auto &a : translated.attributes) {
                const auto &n = a.name;
                size_t offset = 0;
                unsigned first = 0;
                if (n.find("position") != std::string::npos)
                    offset = offsetof(V, position);
                else if (n.find("normal") != std::string::npos)
                    offset = offsetof(V, normal);
                else if (n.find("tex") != std::string::npos) {
                    if (const auto bracket = n.find('['); bracket != std::string::npos)
                        first = unsigned(std::stoul(n.substr(bracket + 1)));
                    offset = offsetof(V, tex) + first * 16;
                } else if (n.find("color") != std::string::npos)
                    offset = offsetof(V, color);
                else if (n.find("indices2") != std::string::npos)
                    offset = offsetof(V, indices2);
                else if (n.find("weights2") != std::string::npos)
                    offset = offsetof(V, weights2);
                else if (n.find("indices") != std::string::npos)
                    offset = offsetof(V, indices);
                else if (n.find("weights") != std::string::npos)
                    offset = offsetof(V, weights);
                else
                    throw std::runtime_error("Unknown translated vertex attribute: " + n);
                for (uint32_t i = 0; i < a.count; ++i)
                    shader.attributes.push_back(
                        {a.location + i, 0, VK_FORMAT_R32G32B32A32_SFLOAT, uint32_t(offset + i * 16)});
            }
        }
        ++shaderCompiles;
        return shader;
    }
    // The Metal wrapper with one interface change: Vulkan matches varyings by
    // location and type, so tex is always the TEXCOORD0 float4[8] array the
    // fragment Fragment struct declares. Slots no fragment reads are zero.
    std::string vertexSource(const Native::WorldVertexOptions &options, unsigned clip, uint16_t varyingMask) {
        std::string source = "#define USER_CLIP " + std::to_string(clip) + "\n#define NATIVE_VARYING_MASK " +
                             std::to_string(varyingMask) + "\n" + vertexDefines(options) +
                             engineWorldTemplateSource;
        source += R"(
cbuffer NativeViewport:register(b2){float4 nativeDepthRange;float4 nativePromptTransform;};
cbuffer NativeUserClip:register(b3){float4 nativeClipPlanes[6];uint4 nativeClipControl;};
struct NativeRasterOutput {float4 position:SV_Position;float4 tex[8]:TEXCOORD0;
#if NATIVE_VARYING_MASK & 256
float4 color:COLOR0;
#endif
#if USER_CLIP == 1
float4 distances0:SV_ClipDistance0;float2 distances1:SV_ClipDistance1;
#endif
};
#if USER_CLIP == 2
// No primitive cull-distance builtin is relied on. Fetch the same immutable
// triangle three times and run the original vertex template for its corners.
// Collapse only a triangle with all three positions outside an enabled plane.
StructuredBuffer<VertexInput> nativeCullVertices:register(t16);
StructuredBuffer<uint> nativeCullIndices:register(t17);
cbuffer NativeCullRange:register(b4){uint nativeCullFirstIndex;uint3 nativeCullPadding;};
NativeRasterOutput rasterMain(uint id:SV_VertexID){
    uint first=nativeCullFirstIndex+(id/3)*3;
    VertexOutput a=vertexMain(nativeCullVertices[nativeCullIndices[first]]);
    VertexOutput b=vertexMain(nativeCullVertices[nativeCullIndices[first+1]]);
    VertexOutput c0=vertexMain(nativeCullVertices[nativeCullIndices[first+2]]);
    VertexOutput v=vertexMain(nativeCullVertices[nativeCullIndices[nativeCullFirstIndex+id]]);
    bool culled=false;
    [unroll]for(uint p=0;p<6;++p)if(nativeClipControl.x&(1u<<p)){
        culled=culled||(dot(a.position,nativeClipPlanes[p])<0&&dot(b.position,nativeClipPlanes[p])<0&&dot(c0.position,nativeClipPlanes[p])<0);
    }
#else
NativeRasterOutput rasterMain(VertexInput input){
    VertexOutput v=vertexMain(input);
#endif
    NativeRasterOutput o;
#if USER_CLIP == 1
    float distances[6];
    [unroll]for(uint p=0;p<6;++p)distances[p]=(nativeClipControl.x&(1u<<p))?dot(v.position,nativeClipPlanes[p]):1.0;
    o.distances0=float4(distances[0],distances[1],distances[2],distances[3]);
    o.distances1=float2(distances[4],distances[5]);
#endif
    v.position.z=nativeDepthRange.x*v.position.w+(nativeDepthRange.y-nativeDepthRange.x)*v.position.z;
#if USER_CLIP == 2
    if(culled)v.position=float4(0,0,0,1);
#endif
    o.position=v.position;
)";
        for (unsigned slot = 0; slot < 8; ++slot)
            source += "    o.tex[" + std::to_string(slot) + "]=" +
                      ((varyingMask & (1u << slot)) ? "v.tex[" + std::to_string(slot) + "]" : std::string("0")) +
                      ";\n";
        source += R"(#if NATIVE_VARYING_MASK & 256
    o.color=v.color;
#endif
    return o;
})";
        return source;
    }
    Shader &vertexShader(const Native::WorldVertexOptions &options, unsigned clip, uint16_t varyingMask = 0x1ff) {
        const auto key = vertexKey(options, clip, varyingMask);
        if (auto found = vertexShaders.find(key); found != vertexShaders.end())
            return found->second;
        auto &made = vertexShaders.emplace(key, hlsl(vertexSource(options, clip, varyingMask), "rasterMain", true))
                         .first->second;
        made.label = "world:clip" + std::to_string(clip);
        return made;
    }
    Shader *fragmentShader(const Native::WorldDraw &draw, unsigned flags) {
        std::string_view name = draw.fragmentName;
        if (name.empty())
            name = draw.material == Native::WorldMaterial::motion ? "XRShader_MotionMap"
                   : draw.material == Native::WorldMaterial::ndsp ? "XRShader_FP20_NDSP"
                                                                  : "";
        if (name.empty())
            return nullptr;
        // Alpha-to-coverage forces the original wrapper comparison to Always.
        // Opt-in specialization, as on Metal; off keeps the runtime compare.
        const bool alphaAlways = nativeAlphaAlways && ((word(draw.attributes.data() + 92) & 1) || draw.attributes[97] == 8);
        // Indexed once: a linear scan of the generated table compared C
        // strings (strlen per entry) on every draw.
        if (fragmentIndex.empty())
            for (const auto &source : worldFragmentSources)
                fragmentIndex.emplace(std::pair<std::string_view, unsigned>{source.name, source.flags}, &source);
        const WorldFragmentSource *selected = nullptr;
        if (auto found = fragmentIndex.find({name, flags}); found != fragmentIndex.end())
            selected = found->second;
        if (!selected)
            throw std::runtime_error("Unsupported original fragment permutation " + std::string(name) + ":" +
                                     std::to_string(flags));
        const FragmentKey key{selected->name, selected->flags, alphaAlways};
        if (auto found = fragmentShaders.find(key); found != fragmentShaders.end())
            return &found->second;
        std::string source = "#define pixelMain originalPixelMain\n#define DARK_NATIVE_ALPHA_ALWAYS " +
                             std::to_string(alphaAlways) + "\n";
        source += "cbuffer NativeSamplerBias:register(b6){float4 nativeLodBias[4];};\n";
        source += selected->source;
        // Vulkan samplers do carry a LOD bias, but the D3D11 value changes per
        // draw while samplers are cached by state; keep Metal's explicit bias.
        for (unsigned slot = 0; slot < 16; ++slot) {
            const auto textureName = "texture" + std::to_string(slot);
            const auto call = textureName + ".Sample(";
            size_t next = 0;
            while ((next = source.find(call, next)) != std::string::npos) {
                const size_t opening = next + call.size() - 1;
                size_t close = opening + 1;
                unsigned depth = 1;
                for (; close < source.size() && depth; ++close) {
                    if (source[close] == '(')
                        ++depth;
                    else if (source[close] == ')')
                        --depth;
                }
                if (depth)
                    throw std::runtime_error("Unbalanced generated texture sample");
                const auto bias =
                    ",nativeLodBias[" + std::to_string(slot / 4) + "]." + std::string(1, "xyzw"[slot % 4]);
                source.insert(close - 1, bias);
                source.replace(next + textureName.size(), 7, ".SampleBias");
                next = close + bias.size() + 4;
            }
        }
        if (name == "MRenderXenon_Attrib_TexEnvMode01")
            source += R"(
cbuffer NativeBlurCopy:register(b3){float blurCopyInverseScale;uint blurCopyMask;uint2 blurCopySize;};
float4 blurCopyPixelMain(Fragment input){
    if(blurCopyMask&1u){float2 p=input.tex[0].xy*float2(blurCopySize)-0.5;
        input.tex[0].xy=(floor(p)+1.0+(frac(p)-0.5)*blurCopyInverseScale)/float2(blurCopySize);}
    return originalPixelMain(input);
}
#define originalPixelMain blurCopyPixelMain
)";
        if (name == "XRUtil_ShrinkTexture8" || name == "XREngine_GaussClamped")
            source += R"(
cbuffer NativeBloom:register(b4){float bloomRenderScale;uint bloomSnap;uint2 bloomPadding;};
float4 bloomPixelMain(Fragment input){
    float4 dx=ddx(input.tex[0]),dy=ddy(input.tex[0]);
    if(bloomSnap){float2 offset=(floor(input.position.xy/bloomRenderScale)+0.5)*bloomRenderScale-input.position.xy;
        input.tex[0]+=dx*offset.x+dy*offset.y;}
    return originalPixelMain(input);
}
#define originalPixelMain bloomPixelMain
)";
        source += R"(
#undef pixelMain
cbuffer NativeAlphaTest:register(b2){uint alphaFunction;float alphaReference;uint2 alphaPadding;};
float4 pixelMain(Fragment input):SV_Target {
float4 color=originalPixelMain(input);
#if !DARK_NATIVE_ALPHA_ALWAYS
bool passes=alphaFunction==8 ||(alphaFunction==2&&color.a<alphaReference)||(alphaFunction==3&&color.a==alphaReference)||
(alphaFunction==4&&color.a<=alphaReference)||(alphaFunction==5&&color.a>alphaReference)||
(alphaFunction==6&&color.a!=alphaReference)||(alphaFunction==7&&color.a>=alphaReference);
if(!passes)discard;
#endif
return color;
})";
        auto &made = fragmentShaders.emplace(key, hlsl(source, "pixelMain", false)).first->second;
        made.label = std::string(selected->name) + ":" + std::to_string(selected->flags) + (alphaAlways ? "/always" : "");
        return &made;
    }

    // Every world program the original title can request: each material
    // permutation (plus its alpha-always variant) and every vertex option in
    // the original program cache, with each live varying mask.
    void enumerateWorldShaders() {
        for (const auto &source : worldFragmentSources) {
            Native::WorldDraw draw;
            draw.fragmentName = source.name;
            draw.fragmentFlags = source.flags;
            fragmentShader(draw, source.flags);
            draw.attributes[97] = 8;
            fragmentShader(draw, source.flags);
        }
        for (const auto &key : engineWorldVertexDescriptorKeys) {
            std::array<uint8_t, 80> bytes{};
            std::copy(key.begin(), key.end(), bytes.begin());
            const auto options = Native::worldVertexOptions(Native::decodeEngineVertexDescriptor(bytes));
            vertexShader(options, 0);
            vertexShader(options, 0, 0);
        }
        if (clipDistance) {
            vertexShader(Native::WorldVertexOptions{}, 1);
            vertexShader(Native::WorldVertexOptions{}, 1, 0);
        }
        vertexShader(Native::WorldVertexOptions{}, 2);
        vertexShader(Native::WorldVertexOptions{}, 2, 0);
        std::set<uint16_t> liveMasks;
        for (const auto &[key, fragment] : fragmentShaders)
            liveMasks.insert(fragment.varyingMask);
        for (auto mask : liveMasks)
            vertexShader(Native::WorldVertexOptions{}, 0, mask);
    }
    // Driver compile of one opaque and one blended world pipeline per material
    // on the world targets, kept only in the pipeline cache: the game's own
    // pipelines then reuse the compiled shader binaries.
    void warmPipelines() {
        VkPipelineColorBlendAttachmentState opaque{};
        opaque.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                VK_COLOR_COMPONENT_A_BIT;
        auto blended = opaque;
        blended.blendEnable = VK_TRUE;
        blended.colorBlendOp = blended.alphaBlendOp = VK_BLEND_OP_ADD;
        blended.srcColorBlendFactor = blended.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blended.dstColorBlendFactor = blended.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        unsigned failed = 0;
        for (auto &[key, fragment] : fragmentShaders) {
            auto &vs = vertexShader(Native::WorldVertexOptions{}, 0, fragment.varyingMask);
            for (const auto *blend : {&opaque, &blended})
                try {
                    vkDestroyPipeline(device,
                                      createPipeline(vs, &fragment, worldLayout, VK_FORMAT_R16G16B16A16_SFLOAT,
                                                     depthFormat, *blend, false),
                                      nullptr);
                } catch (const std::exception &) {
                    ++failed;
                }
        }
        if (failed)
            std::fprintf(stderr, "[VulkanWarmup] %u warm pipelines failed\n", failed);
    }
    // Pipelines. Everything a Metal encoder sets per draw is dynamic state.
    VkPipeline createPipeline(const Shader &vs, const Shader *fs, VkPipelineLayout layout, VkFormat color,
                              VkFormat depth, const VkPipelineColorBlendAttachmentState &blend,
                              bool alphaToCoverage) {
        std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
        stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vs.module;
        stages[0].pName = vs.entry.c_str();
        if (fs) {
            stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs->module;
            stages[1].pName = fs->entry.c_str();
        }
        const VkVertexInputBindingDescription binding{0, vs.stride, VK_VERTEX_INPUT_RATE_VERTEX};
        VkPipelineVertexInputStateCreateInfo input{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        if (!vs.attributes.empty()) {
            input.vertexBindingDescriptionCount = 1;
            input.pVertexBindingDescriptions = &binding;
            input.vertexAttributeDescriptionCount = uint32_t(vs.attributes.size());
            input.pVertexAttributeDescriptions = vs.attributes.data();
        }
        VkPipelineInputAssemblyStateCreateInfo assembly{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo viewport{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        viewport.viewportCount = viewport.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo raster{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        raster.polygonMode = VK_POLYGON_MODE_FILL;
        raster.depthBiasEnable = depth != VK_FORMAT_UNDEFINED;
        raster.lineWidth = 1;
        VkPipelineMultisampleStateCreateInfo multisample{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        multisample.alphaToCoverageEnable = alphaToCoverage;
        VkPipelineDepthStencilStateCreateInfo depthStencil{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
        VkPipelineColorBlendStateCreateInfo blendState{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        blendState.attachmentCount = color != VK_FORMAT_UNDEFINED ? 1 : 0;
        blendState.pAttachments = &blend;
        constexpr std::array<VkDynamicState, 15> dynamics{
            VK_DYNAMIC_STATE_VIEWPORT,           VK_DYNAMIC_STATE_SCISSOR,
            VK_DYNAMIC_STATE_CULL_MODE,          VK_DYNAMIC_STATE_FRONT_FACE,
            VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,  VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
            VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,   VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE,
            VK_DYNAMIC_STATE_STENCIL_OP,         VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_DEPTH_BIAS,         VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
            VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY};
        VkPipelineDynamicStateCreateInfo dynamic{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dynamic.dynamicStateCount = uint32_t(dynamics.size());
        dynamic.pDynamicStates = dynamics.data();
        VkPipelineRenderingCreateInfo rendering{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
        rendering.colorAttachmentCount = color != VK_FORMAT_UNDEFINED ? 1 : 0;
        rendering.pColorAttachmentFormats = &color;
        rendering.depthAttachmentFormat = depth;
        rendering.stencilAttachmentFormat = depth;
        VkGraphicsPipelineCreateInfo info{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        info.pNext = &rendering;
        info.stageCount = fs ? 2 : 1;
        info.pStages = stages.data();
        info.pVertexInputState = &input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &raster;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depthStencil;
        info.pColorBlendState = &blendState;
        info.pDynamicState = &dynamic;
        info.layout = layout;
        VkPipeline pipeline = VK_NULL_HANDLE;
        if (const auto result = vkCreateGraphicsPipelines(device, pipelineCache, 1, &info, nullptr, &pipeline);
            result != VK_SUCCESS) {
            std::fprintf(stderr,
                         "[VulkanPipeline] FAILED result=%d vs=%s stride=%u attributes=%zu varyings=%03x fs=%s "
                         "fsVaryings=%03x textures=%u cubes=%u color=%u depth=%u blend=%u a2c=%u\n",
                         int(result), vs.label.empty() ? vs.entry.c_str() : vs.label.c_str(), vs.stride,
                         vs.attributes.size(), unsigned(vs.varyingMask),
                         fs ? (fs->label.empty() ? fs->entry.c_str() : fs->label.c_str()) : "-",
                         fs ? unsigned(fs->varyingMask) : 0u, fs ? fs->textures : 0u, fs ? fs->cubes : 0u,
                         unsigned(color), unsigned(depth), unsigned(blend.blendEnable), unsigned(alphaToCoverage));
            std::fflush(stderr);
            throw failure("Create Vulkan pipeline", result);
        }
        ++pipelineCompiles;
        return pipeline;
    }
    const Pipeline &pipeline(const Shader &vs, const Shader *fs, VkFormat color, VkFormat depth,
                             uint32_t flags = 0, const uint8_t *attributes = nullptr, bool simpleBlend = false,
                             bool unusedColor = false) {
        const PipelineKey key{reinterpret_cast<uintptr_t>(vs.module),
                              reinterpret_cast<uintptr_t>(fs ? fs->module : VK_NULL_HANDLE),
                              uint32_t(color),
                              uint32_t(depth),
                              (flags & 0x01100009u) | (unusedColor ? 0x80000000u : 0u),
                              attributes ? attributes[144] : uint8_t(0),
                              attributes ? attributes[145] : uint8_t(0),
                              simpleBlend,
                              attributes != nullptr};
        if (auto it = pipelines.find(key); it != pipelines.end())
            return it->second;
        VkPipelineColorBlendAttachmentState blend{};
        constexpr auto all = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                             VK_COLOR_COMPONENT_A_BIT;
        blend.colorWriteMask = attributes ? ((flags & 0x100000) ? VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                                      VK_COLOR_COMPONENT_B_BIT : 0) |
                                                ((flags & 0x1000000) ? VK_COLOR_COMPONENT_A_BIT : 0)
                                          : all;
        blend.blendEnable = simpleBlend || (flags & 8);
        blend.colorBlendOp = blend.alphaBlendOp = VK_BLEND_OP_ADD;
        blend.srcColorBlendFactor = blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor = blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
        if (!unusedColor && simpleBlend) {
            blend.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
            blend.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            blend.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            blend.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        } else if (!unusedColor && (flags & 8)) {
            blend.srcColorBlendFactor = blendFactor(attributes[144]);
            blend.dstColorBlendFactor = blendFactor(attributes[145]);
            blend.srcAlphaBlendFactor = blendFactor(attributes[144], true);
            blend.dstAlphaBlendFactor = blendFactor(attributes[145], true);
        }
        // A no-fragment depth pass may carry a color attachment only to keep
        // tile attachments compatible; it never writes logical color.
        if (unusedColor) {
            blend.colorWriteMask = 0;
            blend.blendEnable = VK_FALSE;
        }
        // Without a game fragment shader there is no alpha to derive coverage from;
        // an undefined one would drop the depth writes.
        Pipeline compiled;
        compiled.state = createPipeline(vs, fs, vs.world ? worldLayout : nativeLayout, color, depth, blend,
                                        (flags & 1) != 0 && !(unusedColor && (!fs || !fs->world)));
        // Executable reflection from the optimized SPIR-V, as Metal reflects
        // the compiled program: declared but dead samples are not required.
        if (fs && fs->world) {
            compiled.textures = fs->textures;
            compiled.cubes = fs->cubes;
        }
        return pipelines.emplace(key, compiled).first->second;
    }
    DepthState depthState(uint32_t flags, const uint8_t *a) const {
        DepthState state;
        state.compare = (flags & 2) ? depthCompare(a[96]) : VK_COMPARE_OP_ALWAYS;
        state.write = (flags & 4) != 0;
        if (flags & 0x4000) {
            state.stencil = VK_TRUE;
            auto face = [&](const uint8_t *p, std::array<VkStencilOp, 3> &ops, VkCompareOp &compare) {
                compare = stencilCompare(p[0] >> 4);
                ops = {stencilOperation(p[0]), stencilOperation(p[1]), stencilOperation(p[1] >> 4)};
            };
            face(a + 120, state.front, state.frontCompare);
            face(a + ((flags & 0x80) ? 122 : 120), state.back, state.backCompare);
            state.readMask = a[125];
            state.writeMask = a[126];
        }
        return state;
    }
    void applyDepthState(VkCommandBuffer c, const DepthState &s) {
        if (depthStateValid && boundDepth == s)
            return;
        // Metal always tests depth: Always+no write is the disabled state.
        vk13.CmdSetDepthTestEnable(c, VK_TRUE);
        vk13.CmdSetDepthWriteEnable(c, s.write);
        vk13.CmdSetDepthCompareOp(c, s.compare);
        vk13.CmdSetDepthBoundsTestEnable(c, VK_FALSE);
        vk13.CmdSetStencilTestEnable(c, s.stencil);
        vk13.CmdSetStencilOp(c, VK_STENCIL_FACE_FRONT_BIT, s.front[0], s.front[1], s.front[2], s.frontCompare);
        vk13.CmdSetStencilOp(c, VK_STENCIL_FACE_BACK_BIT, s.back[0], s.back[1], s.back[2], s.backCompare);
        vkCmdSetStencilCompareMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.readMask);
        vkCmdSetStencilWriteMask(c, VK_STENCIL_FACE_FRONT_AND_BACK, s.writeMask);
        boundDepth = s;
        depthStateValid = true;
        ++stateBindings;
    }
    // Metal's viewport/scissor in its own +y-down window space; a negative
    // height keeps clip space identical to Metal's.
    static VkViewport viewportOf(float x, float y, float w, float h) {
        return {x, y + h, w, -h, 0, 1};
    }
    void setNativeState(VkCommandBuffer c, uint32_t w, uint32_t h, VkRect2D scissor) {
        const auto viewport = viewportOf(0, 0, float(w), float(h));
        vkCmdSetViewport(c, 0, 1, &viewport);
        vkCmdSetScissor(c, 0, 1, &scissor);
        vk13.CmdSetCullMode(c, VK_CULL_MODE_NONE);
        vk13.CmdSetFrontFace(c, VK_FRONT_FACE_COUNTER_CLOCKWISE);
        vk13.CmdSetPrimitiveTopology(c, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
        vkCmdSetDepthBias(c, 0, 0, 0);
        applyDepthState(c, DepthState{});
        vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, 0);
        worldStateValid = false;
    }
    VkSampler sampler(Native::WorldSampler source, bool clamp = false, bool forcePoint = false) {
        if (!source.valid) {
            source.minLinear = source.magLinear = source.mipLinear = true;
            source.maxLevel = 15;
            source.anisotropy = 1;
            source.address.fill(clamp ? 2 : 0);
        }
        // Projector tfetch reads point depths before comparison.
        if (forcePoint) {
            source.minLinear = source.magLinear = source.mipLinear = false;
            source.anisotropy = 1;
        }
        const std::array<uint8_t, 10> key{uint8_t(source.minLinear),
                                          uint8_t(source.magLinear),
                                          uint8_t(source.mipLinear),
                                          source.address[0],
                                          source.address[1],
                                          source.address[2],
                                          source.anisotropy,
                                          source.minLevel,
                                          uint8_t(source.baseOnly ? source.minLevel : source.maxLevel),
                                          source.border};
        // A few dozen states cover the game: remember them by hash slot, so the
        // sixteen lookups of a draw skip the byte hash and the map.
        uint64_t low;
        uint16_t high;
        std::memcpy(&low, key.data(), 8);
        std::memcpy(&high, key.data() + 8, 2);
        auto &memo = samplerMemo[((low ^ (uint64_t(high) << 24)) * 0x9E3779B97F4A7C15ull) >> 57];
        if (drawShortcuts && memo.state && memo.low == low && memo.high == high)
            return memo.state;
        if (auto it = samplers.find(key); it != samplers.end()) {
            memo = {low, high, it->second};
            return it->second;
        }
        VkSamplerCreateInfo d{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        d.minFilter = source.minLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        d.magFilter = source.magLinear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        d.mipmapMode = source.mipLinear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        d.addressModeU = addressMode(source.address[0], mirrorClamp);
        d.addressModeV = addressMode(source.address[1], mirrorClamp);
        d.addressModeW = addressMode(source.address[2], mirrorClamp);
        const float anisotropy = std::min(float(std::clamp(unsigned(source.anisotropy), 1u, 16u)), maxAnisotropy);
        d.anisotropyEnable = anisotropySupported && anisotropy > 1;
        d.maxAnisotropy = d.anisotropyEnable ? anisotropy : 1;
        d.minLod = source.minLevel;
        d.maxLod = source.baseOnly ? source.minLevel : source.maxLevel;
        d.borderColor = source.border ? VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE : VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        VkSampler state = VK_NULL_HANDLE;
        check(vkCreateSampler(device, &d, nullptr, &state), "Create Vulkan sampler");
        samplers.emplace(key, state);
        return state;
    }

    // Uploads. Staging comes from the frame stream; the upload command
    // buffer leaves every image in SHADER_READ_ONLY_OPTIMAL for the frame.
    void uploadBarrier(VkCommandBuffer c, GpuImage &image, VkImageLayout from, VkImageLayout to,
                       VkPipelineStageFlags srcStage, VkAccessFlags srcAccess, VkPipelineStageFlags dstStage,
                       VkAccessFlags dstAccess, uint32_t level = 0, uint32_t levels = VK_REMAINING_MIP_LEVELS) {
        VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = from;
        barrier.newLayout = to;
        barrier.srcQueueFamilyIndex = barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image.image;
        barrier.subresourceRange = {image.aspects(), level, levels, 0, image.layers};
        vkCmdPipelineBarrier(c, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
    }
    struct UploadRegion {
        const void *data;
        size_t bytes;
        uint32_t level, layer, width, height;
    };
    void uploadImage(GpuImage &image, const std::vector<UploadRegion> &regions, bool generateMips = false) {
        if (image.layout != VK_IMAGE_LAYOUT_UNDEFINED)
            throw std::logic_error("Vulkan images are uploaded once, before first use");
        size_t total = 0;
        for (const auto &r : regions)
            total = size_t(alignUp(total, 16)) + r.bytes;
        auto staging = stream(total, 16);
        std::vector<VkBufferImageCopy> copies;
        size_t offset = 0;
        for (const auto &r : regions) {
            offset = size_t(alignUp(offset, 16));
            std::memcpy(staging.data + offset, r.data, r.bytes);
            VkBufferImageCopy copy{};
            copy.bufferOffset = staging.offset + offset;
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, r.level, r.layer, 1};
            copy.imageExtent = {r.width, r.height, 1};
            copies.push_back(copy);
            offset += r.bytes;
        }
        auto c = uploadCommand();
        uploadBarrier(c, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                      VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, 0, VK_PIPELINE_STAGE_TRANSFER_BIT,
                      VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdCopyBufferToImage(c, staging.buffer, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               uint32_t(copies.size()), copies.data());
        if (generateMips) {
            for (uint32_t level = 1; level < image.levels; ++level) {
                uploadBarrier(c, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT, level - 1, 1);
                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level - 1, 0, image.layers};
                blit.srcOffsets[1] = {int32_t(std::max(1u, image.width >> (level - 1))),
                                      int32_t(std::max(1u, image.height >> (level - 1))), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, level, 0, image.layers};
                blit.dstOffsets[1] = {int32_t(std::max(1u, image.width >> level)),
                                      int32_t(std::max(1u, image.height >> level)), 1};
                vkCmdBlitImage(c, image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
            }
            if (image.levels > 1)
                uploadBarrier(c, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, 0, image.levels - 1);
        }
        uploadBarrier(c, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                      VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, shaderStages(),
                      VK_ACCESS_SHADER_READ_BIT);
        image.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        image.stages = shaderStages();
        image.access = VK_ACCESS_SHADER_READ_BIT;
        image.written = false;
    }
    // Level 0 of every layer from tightly packed, layer-major bytes.
    void uploadPixels(GpuImage &image, const void *data, size_t totalBytes) {
        const size_t layerBytes = totalBytes / image.layers;
        std::vector<UploadRegion> regions;
        for (uint32_t layer = 0; layer < image.layers; ++layer)
            regions.push_back({static_cast<const uint8_t *>(data) + layer * layerBytes, layerBytes, 0, layer,
                               image.width, image.height});
        uploadImage(image, regions);
    }
    ImagePtr image(const std::shared_ptr<const ColorImage> &source) {
        // A cached image passed the check when it was uploaded and is immutable;
        // valid() walks every mip, a cache miss each, for every texture bind.
        if (!source || (!drawShortcuts && !source->valid()))
            throw std::invalid_argument("Invalid immutable color image");
        if (auto it = images.find(source.get()); it != images.end()) {
            it->second.used = draws;
            return it->second.texture;
        }
        if (!source->valid())
            throw std::invalid_argument("Invalid immutable color image");
        while (!images.empty() && imageBytes + source->bytes() > imageBudget) {
            auto oldest = std::min_element(images.begin(), images.end(), [](const auto &a, const auto &b) {
                return a.second.used < b.second.used;
            });
            imageBytes -= oldest->second.image->bytes();
            imageAllocatedBytes -= oldest->second.allocatedBytes;
            if (oldest->second.bcFormat)
                bcAllocatedBytes -= oldest->second.allocatedBytes;
            images.erase(oldest);
        }
        const auto levels = source->authoredMips
                                ? unsigned(source->mips.size() + 1)
                                : unsigned(std::bit_width(std::max(source->width, source->height)));
        const auto &original = source->originalBC.value;
        // Only unchanged, identity-selected original BC1/BC3 blocks carry a
        // proof; everything else, including generated mips, stays RGBA8.
        const bool validOriginal = source->authoredMips && original &&
            original->matches(source->width, source->height, source->faces, source->firstMip, levels);
        const bool blockAligned = source->width % 4 == 0 && source->height % 4 == 0;
        const bool nativeBc = nativeBcRequested && nativeBcSupported && validOriginal && blockAligned;
        const auto format = nativeBc ? (original->format == OriginalBCFormat::bc1 ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK
                                                                                  : VK_FORMAT_BC3_UNORM_BLOCK)
                                     : VK_FORMAT_R8G8B8A8_UNORM;
        const bool generateMips = !source->authoredMips && levels > 1;
        auto t = createImage(source->width, source->height, format,
                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                                 (generateMips ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                             source->faces, levels, source->faces == 6);
        std::vector<UploadRegion> regions;
        for (unsigned level = source->firstMip; level < (source->authoredMips ? levels : 1); ++level) {
            const auto &bytes = nativeBc ? original->levels[level] : (level ? source->mips[level - 1] : source->pixels);
            const auto w = std::max(1u, source->width >> level), h = std::max(1u, source->height >> level);
            const size_t rowBytes = nativeBc ? size_t((w + 3) / 4) * original->blockBytes() : size_t(w) * 4;
            const size_t faceBytes = nativeBc ? original->levelFaceBytes(level) : rowBytes * h;
            for (unsigned f = 0; f < source->faces; ++f)
                regions.push_back({bytes.data() + f * faceBytes, faceBytes, level, f, w, h});
        }
        // Levels below firstMip are still outstanding uploads on the
        // original; they stay undefined and the sampler's minLod skips them.
        uploadImage(*t, regions, generateMips);
        images.emplace(source.get(), Texture{source, t, draws, t->allocatedBytes, nativeBc ? uint32_t(format) : 0u});
        imageBytes += source->bytes();
        imageAllocatedBytes += t->allocatedBytes;
        if (nativeBc) {
            bcAllocatedBytes += t->allocatedBytes;
            bcUploadBytes += original->bytes();
            (format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? bc1Uploads : bc3Uploads)++;
        }
        ++uploads;
        return t;
    }
    Geometry &transient(const std::shared_ptr<const Native::StoredGeometry> &source, bool vertex) {
        Geometry g;
        g.used = draws;
        if (vertex) {
            thread_local std::vector<Native::WorldVertex> converted;
            converted.clear();
            if (!Native::decodeWorldVertices(*source, converted))
                throw std::runtime_error("Original vertex decode failed");
            if (converted.empty())
                throw std::runtime_error("Empty world vertex snapshot");
            g.count = uint32_t(converted.size());
            for (unsigned lane = 0; lane < 8; ++lane) {
                const float first = lane < 4 ? converted[0].indices[lane] : converted[0].indices2[lane - 4];
                g.indexBounds[lane].fill(first);
            }
            for (const auto &v : converted)
                for (unsigned lane = 0; lane < 8; ++lane) {
                    const float value = lane < 4 ? v.indices[lane] : v.indices2[lane - 4];
                    g.indexBounds[lane][0] = std::min(g.indexBounds[lane][0], value);
                    g.indexBounds[lane][1] = std::max(g.indexBounds[lane][1], value);
                }
            g.bytes = converted.size() * sizeof(converted[0]);
            const auto slice = stream(g.bytes, 16);
            std::memcpy(slice.data, converted.data(), g.bytes);
            g.buffer = slice.owner;
            g.offset = slice.offset;
        } else {
            g.count = uint32_t(source->indices.size());
            if (!source->indices.empty())
                g.maximumIndex = *std::max_element(source->indices.begin(), source->indices.end());
            g.bytes = source->indices.size() * 2;
            const auto slice = stream(std::max<size_t>(g.bytes, 4), 16);
            if (g.bytes)
                std::memcpy(slice.data, source->indices.data(), g.bytes);
            g.buffer = slice.owner;
            g.offset = slice.offset;
        }
        ++transientUploads;
        return transientGeometry.emplace_back(std::move(g));
    }
    Geometry &geometry(const std::shared_ptr<const Native::StoredGeometry> &source, bool vertex) {
        auto &cache = vertex ? vertices : indices;
        if (auto found = cache.find(source.get())) {
            found->used = draws;
            return *found;
        }
        Geometry g;
        g.source = source;
        g.used = draws;
        constexpr auto usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
        if (vertex) {
            std::vector<Native::WorldVertex> converted;
            if (!Native::decodeWorldVertices(*source, converted))
                throw std::runtime_error("Original vertex decode failed");
            if (converted.empty())
                throw std::runtime_error("Empty world vertex snapshot");
            g.count = uint32_t(converted.size());
            for (unsigned lane = 0; lane < 8; ++lane) {
                const float first = lane < 4 ? converted[0].indices[lane] : converted[0].indices2[lane - 4];
                g.indexBounds[lane].fill(first);
            }
            for (const auto &v : converted)
                for (unsigned lane = 0; lane < 8; ++lane) {
                    const float value = lane < 4 ? v.indices[lane] : v.indices2[lane - 4];
                    g.indexBounds[lane][0] = std::min(g.indexBounds[lane][0], value);
                    g.indexBounds[lane][1] = std::max(g.indexBounds[lane][1], value);
                }
            g.bytes = converted.size() * sizeof(converted[0]);
            // Unified-memory mobile GPUs read host-visible device-local memory
            // at full speed; the persistent mapping avoids a staging copy.
            g.buffer = createBuffer(g.bytes, usage, true);
            std::memcpy(g.buffer->mapped(), converted.data(), g.bytes);
        } else {
            g.count = uint32_t(source->indices.size());
            if (!source->indices.empty())
                g.maximumIndex = *std::max_element(source->indices.begin(), source->indices.end());
            g.bytes = source->indices.size() * 2;
            g.buffer = createBuffer(g.bytes, usage, true);
            if (g.bytes)
                std::memcpy(g.buffer->mapped(), source->indices.data(), g.bytes);
        }
        while (cache.needsEviction(g.bytes))
            cache.evictOldest();
        ++uploads;
        const auto bytes = g.bytes;
        return cache.insert(source.get(), std::move(g), bytes);
    }
    // Render the clear as a pass with a CLEAR load: the Metal surface init.
    void clearImage(const ImagePtr &image, uint32_t layer = 0) {
        Attachment attachment{image, layer, VK_ATTACHMENT_LOAD_OP_CLEAR, {}};
        if (image->depth)
            openPass({}, attachment, VK_ATTACHMENT_LOAD_OP_CLEAR);
        else
            openPass(attachment, {});
        endPass();
    }
    Surface &surface(uint64_t key, uint32_t w, uint32_t h, bool depth) {
        auto &result = surfaces[key];
        if (result.texture && result.width >= w && result.height >= h)
            return result;
        w = std::max(w, result.width);
        h = std::max(h, result.height);
        endPass();
        auto old = result.texture;
        auto next = createImage(w * scale, h * scale, depth ? depthFormat : VK_FORMAT_R16G16B16A16_SFLOAT,
                                (depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT
                                       : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) |
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        clearImage(next);
        if (old) {
            transition(*old, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_TRANSFER_READ_BIT, false);
            transition(*next, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_ACCESS_TRANSFER_WRITE_BIT, true);
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {old->aspects(), 0, 0, 1};
            copy.extent = {old->width, old->height, 1};
            vkCmdCopyImage(command(), old->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, next->image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
        }
        result = Surface{};
        result.texture = next;
        result.width = w;
        result.height = h;
        result.depth = depth;
        return result;
    }

    // Uniform transport: Metal setVertexBytes/setFragmentBytes become ranges
    // of a per-frame host-visible ring, bound with dynamic offsets.
    VkDeviceSize uniformAlignment() const noexcept {
        return std::max<VkDeviceSize>(16, properties.limits.minUniformBufferOffsetAlignment);
    }
    void beginUniforms() {
        ensureCommand();
        auto &f = *current;
        VkDeviceSize need = 0;
        for (auto range : uniformRanges)
            need += alignUp(range, uniformAlignment());
        if (f.uniformChunk < f.uniforms.size() && alignUp(f.uniformOffset, uniformAlignment()) + need <= uniformChunkBytes)
            return;
        if (f.uniformChunk < f.uniforms.size())
            ++f.uniformChunk;
        f.uniformOffset = 0;
        if (f.uniformChunk == f.uniforms.size()) {
            UniformChunk chunk;
            chunk.buffer = createBuffer(uniformChunkBytes, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, true);
            if (dynamicUniforms) {
                if (uniformPools.empty() || !allocateUniformSet(chunk)) {
                    const VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 64 * uniformCount};
                    VkDescriptorPoolCreateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
                    info.maxSets = 64;
                    info.poolSizeCount = 1;
                    info.pPoolSizes = &size;
                    VkDescriptorPool pool = VK_NULL_HANDLE;
                    check(vkCreateDescriptorPool(device, &info, nullptr, &pool), "Create Vulkan uniform pool");
                    uniformPools.push_back(pool);
                    if (!allocateUniformSet(chunk))
                        throw std::runtime_error("Vulkan uniform descriptor allocation failed");
                }
                std::array<VkDescriptorBufferInfo, uniformCount> buffers{};
                std::array<VkWriteDescriptorSet, uniformCount> writes{};
                for (unsigned i = 0; i < uniformCount; ++i) {
                    buffers[i] = {chunk.buffer->buffer, 0, uniformRanges[i]};
                    writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                    writes[i].dstSet = chunk.set;
                    writes[i].dstBinding = uniformBindings[i];
                    writes[i].descriptorCount = 1;
                    writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                    writes[i].pBufferInfo = &buffers[i];
                }
                vkUpdateDescriptorSets(device, uniformCount, writes.data(), 0, nullptr);
            }
            f.uniforms.push_back(std::move(chunk));
        }
        for (auto &cache : uniformCache)
            cache.valid = false;
        boundUniformSet = VK_NULL_HANDLE; // Offsets now refer to another buffer.
    }
    // The vertex bank is 4 KiB per draw, but a shader reads only the rows its
    // plan names (the same conservative plan the D3D11 renderer uses). Upload
    // and compare just those rows; unread rows of the block stay stale.
    void uniformBankRows(Uniform slot, const std::array<Native::EngineVector, 256> &vectors,
                         const WorldConstantRanges &plan) {
        auto &cache = uniformCache[slot];
        auto *cached = reinterpret_cast<Native::EngineVector *>(cache.bytes.data());
        if (cache.valid && cache.size == sizeof(vectors)) {
            bool same = true;
            for (unsigned i = 0; same && i < plan.count; ++i) {
                const auto r = plan.ranges[i];
                for (unsigned row = r.first; row < unsigned(r.first + r.count); ++row)
                    if (!cache.written[row]) {
                        same = false;
                        break;
                    }
                same = same && !std::memcmp(cached + r.first, vectors.data() + r.first,
                                            size_t(r.count) * sizeof(Native::EngineVector));
            }
            if (same) {
                ++constantSkips;
                return;
            }
        }
        auto &f = *current;
        const auto offset = alignUp(f.uniformOffset, uniformAlignment());
        auto *destination = reinterpret_cast<Native::EngineVector *>(f.uniforms[f.uniformChunk].buffer->mapped() + offset);
        cache.written.reset();
        size_t bytes = 0;
        for (unsigned i = 0; i < plan.count; ++i) {
            const auto r = plan.ranges[i];
            const size_t n = size_t(r.count) * sizeof(Native::EngineVector);
            std::memcpy(destination + r.first, vectors.data() + r.first, n);
            std::memcpy(cached + r.first, vectors.data() + r.first, n);
            for (unsigned row = r.first; row < unsigned(r.first + r.count); ++row)
                cache.written.set(row);
            bytes += n;
        }
        f.uniformOffset = offset + uniformRanges[slot];
        cache.size = sizeof(vectors);
        cache.offset = uint32_t(offset);
        cache.valid = true;
        uniformOffsets[slot] = uint32_t(offset);
        ++constantUploads;
        constantBytes += bytes;
    }
    bool allocateUniformSet(UniformChunk &chunk) {
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = uniformPools.back();
        info.descriptorSetCount = 1;
        info.pSetLayouts = &uniformSetLayout;
        return vkAllocateDescriptorSets(device, &info, &chunk.set) == VK_SUCCESS;
    }
    void uniform(Uniform slot, const void *data, size_t size) {
        auto &cache = uniformCache[slot];
        if (size > uniformRanges[slot])
            throw std::logic_error("Vulkan uniform exceeds its binding range");
        // A sparse bank upload leaves unread rows of its block stale, so a full
        // upload may only reuse a block whose every row was written.
        if (cache.valid && cache.size == size && cache.written.all() && !std::memcmp(cache.bytes.data(), data, size)) {
            ++constantSkips;
            return;
        }
        auto &f = *current;
        const auto offset = alignUp(f.uniformOffset, uniformAlignment());
        auto *destination = f.uniforms[f.uniformChunk].buffer->mapped() + offset;
        std::memcpy(destination, data, size);
        // Bytes past a smaller upload read as zero, like Metal's padded banks.
        // The fragment bank is exempt: programs index it with constants below its
        // 64 rows only, and clearing 3 KiB on every change is wasted work.
        if (slot != fEnv)
            std::memset(destination + size, 0, uniformRanges[slot] - size);
        f.uniformOffset = offset + uniformRanges[slot];
        std::memcpy(cache.bytes.data(), data, size);
        cache.size = size;
        cache.offset = uint32_t(offset);
        cache.valid = true;
        cache.written.set();
        uniformOffsets[slot] = uint32_t(offset);
        ++constantUploads;
        constantBytes += size;
    }
    void bindUniforms(VkCommandBuffer c) {
        static const std::array<uint8_t, 4096> zeros{};
        for (unsigned slot = 0; slot < uniformCount; ++slot)
            if (!uniformCache[slot].valid)
                uniform(Uniform(slot), zeros.data(), uniformRanges[slot]);
        auto &chunk = current->uniforms[current->uniformChunk];
        if (dynamicUniforms) {
            if (boundUniformSet == chunk.set && boundOffsets == uniformOffsets)
                return;
            vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, worldLayout, 0, 1, &chunk.set,
                                    uniformCount, uniformOffsets.data());
            boundUniformSet = chunk.set;
            boundOffsets = uniformOffsets;
            return;
        }
        if (boundUniformSet && boundOffsets == uniformOffsets)
            return;
        const auto set = allocateSet(uniformSetLayout);
        std::array<VkDescriptorBufferInfo, uniformCount> buffers{};
        std::array<VkWriteDescriptorSet, uniformCount> writes{};
        for (unsigned i = 0; i < uniformCount; ++i) {
            buffers[i] = {chunk.buffer->buffer, uniformOffsets[i], uniformRanges[i]};
            writes[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            writes[i].dstSet = set;
            writes[i].dstBinding = uniformBindings[i];
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            writes[i].pBufferInfo = &buffers[i];
        }
        vkUpdateDescriptorSets(device, uniformCount, writes.data(), 0, nullptr);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, worldLayout, 0, 1, &set, 0, nullptr);
        boundUniformSet = set;
        boundOffsets = uniformOffsets;
    }
    void bindResources(VkCommandBuffer c, const ResourceKey &key) {
        if (resourcesBound && boundResources == key)
            return;
        std::array<uint64_t, 34> words{};
        for (unsigned i = 0; i < 16; ++i) {
            words[i] = uint64_t(key.views[i]);
            words[16 + i] = uint64_t(key.samplers[i]);
        }
        words[32] = uint64_t(key.storage[0]);
        words[33] = uint64_t(key.storage[1]);
        uint64_t hash = 1469598103934665603ull;
        for (auto w : words)
            hash = (hash ^ w) * 1099511628211ull;
        auto &bucket = current->resourceSets[hash];
        for (const auto &[stored, cached] : bucket)
            if (stored == words) {
                vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, worldLayout, 1, 1, &cached, 0, nullptr);
                boundResources = key;
                resourcesBound = true;
                ++resourceSetReuses;
                return;
            }
        const auto set = allocateSet(resourceSetLayout);
        bucket.emplace_back(words, set);
        std::array<VkDescriptorImageInfo, 32> images{};
        std::array<VkDescriptorBufferInfo, 2> buffers{};
        std::array<VkWriteDescriptorSet, 4> writes{};
        for (unsigned slot = 0; slot < 16; ++slot) {
            images[slot] = {VK_NULL_HANDLE, key.views[slot], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
            images[16 + slot] = {key.samplers[slot], VK_NULL_HANDLE, VK_IMAGE_LAYOUT_UNDEFINED};
        }
        for (unsigned i = 0; i < 2; ++i)
            buffers[i] = {key.storage[i], 0, VK_WHOLE_SIZE};
        for (auto &w : writes) {
            w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            w.dstSet = set;
        }
        // Consecutive bindings of one type update as a single array write.
        writes[0].dstBinding = Vulkan::textureBinding;
        writes[0].descriptorCount = 16;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        writes[0].pImageInfo = images.data();
        writes[1].dstBinding = Vulkan::samplerBinding;
        writes[1].descriptorCount = 16;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
        writes[1].pImageInfo = images.data() + 16;
        writes[2].dstBinding = Vulkan::storageBinding + 16;
        writes[2].descriptorCount = 2;
        writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[2].pBufferInfo = buffers.data();
        vkUpdateDescriptorSets(device, 3, writes.data(), 0, nullptr);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, worldLayout, 1, 1, &set, 0, nullptr);
        boundResources = key;
        resourcesBound = true;
    }
    // Set 0 of a native pass: two combined samplers and the gamma ramp.
    void bindNative(VkCommandBuffer c, const GpuImage &first, const GpuImage *second = nullptr) {
        const auto set = allocateSet(nativeSetLayout);
        const auto linear = sampler({}, true);
        const std::array<VkDescriptorImageInfo, 2> images{
            VkDescriptorImageInfo{linear, first.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL},
            VkDescriptorImageInfo{linear, (second ? *second : *black).view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL}};
        const VkDescriptorBufferInfo ramp{gammaBuffer->buffer, 0, VK_WHOLE_SIZE};
        std::array<VkWriteDescriptorSet, 2> writes{};
        writes[0] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[0].dstSet = set;
        writes[0].dstBinding = 0;
        writes[0].descriptorCount = 2;
        writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        writes[0].pImageInfo = images.data();
        writes[1] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        writes[1].dstSet = set;
        writes[1].dstBinding = 2;
        writes[1].descriptorCount = 1;
        writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[1].pBufferInfo = &ramp;
        vkUpdateDescriptorSets(device, 2, writes.data(), 0, nullptr);
        vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, nativeLayout, 0, 1, &set, 0, nullptr);
        resourcesBound = false;
        boundUniformSet = VK_NULL_HANDLE;
    }
    void bindPipeline(VkCommandBuffer c, VkPipeline state) {
        if (boundPipeline == state)
            return;
        vkCmdBindPipeline(c, VK_PIPELINE_BIND_POINT_GRAPHICS, state);
        boundPipeline = state;
        ++stateBindings;
    }
    static VkRect2D rect(int64_t x, int64_t y, int64_t w, int64_t h) {
        return {{int32_t(x), int32_t(y)}, {uint32_t(std::max<int64_t>(w, 0)), uint32_t(std::max<int64_t>(h, 0))}};
    }

    bool transfer(const ImagePtr &source, const ImagePtr &destination, const std::array<uint32_t, 4> &region,
                  const std::array<uint32_t, 2> &offset, float gain = 1, unsigned face = 0) {
        if (region[0] >= region[2] || region[1] >= region[3])
            return false;
        endPass();
        sampled(*source);
        openPass({destination, face, VK_ATTACHMENT_LOAD_OP_LOAD, {}}, {});
        auto c = current->command;
        const auto &p = pipeline(native.screenVertex, source->depth ? &native.transferDepth : &native.transferColor,
                                 destination->format, VK_FORMAT_UNDEFINED);
        bindPipeline(c, p.state);
        const uint32_t x = std::min(offset[0], destination->width), y = std::min(offset[1], destination->height);
        setNativeState(c, destination->width, destination->height,
                       rect(x, y, std::min(region[2] - region[0], destination->width - x),
                            std::min(region[3] - region[1], destination->height - y)));
        bindNative(c, *source);
        const std::array<float, 8> constants{float(region[0]), float(region[1]), float(region[2]), float(region[3]),
                                             float(offset[0]), float(offset[1]), gain, 0};
        vkCmdPushConstants(c, nativeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(constants), constants.data());
        vkCmdDraw(c, 3, 1, 0, 0);
        endPass();
        return true;
    }
    // Average each scale x scale block of a resolved surface into one logical
    // texel, so bloom filters see the original resolution's data.
    ImagePtr logicalBloomView(Surface &source) {
        if (source.logicalValid)
            return source.logicalTexture;
        if (!source.logicalTexture) {
            if (!logicalBloomSupported) {
                // Metal requires filterable RGBA32F here; many mobile GPUs
                // lack it. Half floats keep the averaging, at lower precision.
                static bool reported = false;
                if (!reported) {
                    reported = true;
                    std::fprintf(stderr, "[VulkanBloom] RGBA32F is not filterable; logical bloom uses RGBA16F\n");
                }
            }
            source.logicalTexture = createImage(source.width, source.height,
                                                logicalBloomSupported ? VK_FORMAT_R32G32B32A32_SFLOAT
                                                                      : VK_FORMAT_R16G16B16A16_SFLOAT,
                                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        }
        endPass();
        sampled(*source.texture);
        openPass({source.logicalTexture, 0, VK_ATTACHMENT_LOAD_OP_DONT_CARE, {}}, {});
        auto c = current->command;
        bindPipeline(c, pipeline(native.screenVertex, &native.logicalBloom, source.logicalTexture->format,
                                 VK_FORMAT_UNDEFINED).state);
        setNativeState(c, source.width, source.height, rect(0, 0, source.width, source.height));
        bindNative(c, *source.texture);
        const std::array<uint32_t, 4> control{scale, 0, 0, 0};
        vkCmdPushConstants(c, nativeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(control), control.data());
        vkCmdDraw(c, 3, 1, 0, 0);
        endPass();
        source.logicalValid = true;
        return source.logicalTexture;
    }
    bool reject(const std::string &cause) {
        ++rejected;
        if (rejectionReports.size() < 80 && rejectionReports.insert(cause).second)
            std::fprintf(stderr, "[VulkanReject] %s\n", cause.c_str());
        return false;
    }

    bool drawWorld(const Native::WorldDraw &draw) {
        if (!draw.geometry || !draw.viewport[2] || !draw.viewport[3])
            return reject("invalid world geometry or viewport");
        const auto &g = draw.geometry;
        if (g.firstIndex > g.indices->indices.size() || g.indexCount > g.indices->indices.size() - g.firstIndex)
            return reject("world index subset outside snapshot");
        if (!g.indexCount) {
            const bool hasColor = draw.targets[0] && draw.material != Native::WorldMaterial::depth;
            if (!hasColor && !draw.targets[4])
                return reject("world draw has no color/depth attachment");
            // A zero primitive request fetches nothing; Vulkan would accept
            // the draw, but Metal's path issues none and neither do we.
            return true;
        }
        const auto *a = draw.attributes.data();
        const auto flags = word(a + 92);
        const auto fflags = Native::graphicsFragmentFlags(draw.fragmentName, draw.fragmentFlags,
                                                          frameSettings.bloom, frameSettings.motionBlur);
        const bool shadowProjector = draw.fragmentName == "XREngine_ShadowProj" && fflags == 8;
        if (shadowProjector)
            for (unsigned axis = 0; axis < 2; ++axis)
                if (!std::isfinite(draw.fragmentConstants[9][axis]) || draw.fragmentConstants[9][axis] <= 0)
                    return reject("projector shadow pitch must be finite and positive");
        const unsigned clipMode = draw.clipPlanes.enabledMask() ? (draw.clipPlanes.cullOnly() ? 2u : 1u) : 0u;
        if (clipMode == 1 && !clipDistance)
            return reject("user clip planes need shaderClipDistance");
        auto *fs = fragmentShader(draw, fflags);
        const auto varyingMask = fs ? fs->varyingMask : uint16_t(0);
        auto &vs = vertexShader(draw.options, clipMode, varyingMask);
        const bool hasColor = draw.targets[0] && draw.material != Native::WorldMaterial::depth;
        if (!hasColor && !draw.targets[4])
            return reject("world draw has no color/depth attachment");
        auto w = draw.viewport[0] + draw.viewport[2], h = draw.viewport[1] + draw.viewport[3];
        for (unsigned slot : {0u, 4u})
            if ((slot == 0 ? hasColor : bool(draw.targets[4])))
                if (auto it = surfaces.find(draw.surfaceKey(slot)); it != surfaces.end()) {
                    w = std::max(w, it->second.width);
                    h = std::max(h, it->second.height);
                }
        ImagePtr color = hasColor ? surface(draw.surfaceKey(0), w, h, false).texture : nullptr;
        ImagePtr depth = draw.targets[4] ? surface(draw.surfaceKey(4), w, h, true).texture : nullptr;
        // A depth-only draw on the open pass's depth buffer joins that pass
        // with color writes off, instead of ending it. Each pass switch on a
        // tiled GPU stores and reloads the full color and depth attachments;
        // the game alternates the two ~20 times a frame.
        bool unusedColor = false;
        if (!color && depth && mergeDepthOnlyDraws && pass.open && pass.depth == depth && pass.color &&
            pass.layer == 0 && !pass.general) {
            const std::array<bool, 5> kinds{(flags & 0x4000) != 0, fs != nullptr,
                                            pass.color->width != depth->width || pass.color->height != depth->height,
                                            (flags & 4) != 0, activeQuery != SIZE_MAX};
            unsigned mask = 0;
            for (unsigned i = 0; i < kinds.size(); ++i)
                if (kinds[i]) {
                    mask |= 1u << i;
                    ++mergeKinds[i];
                }
            if (!(mask & mergeSkip)) {
                color = pass.color;
                unusedColor = true;
                ++mergedDepthOnlyDraws;
                if (mergeSkip & 32)
                    invalidateBindings();
            }
        }
        const Shader *pipelineFragment = fs;
        if (unusedColor && !fs && mergeDepthOnlyDraws == 1)
            pipelineFragment = &native.maskedColor;
        if (unusedColor && !fs && mergeDepthOnlyDraws == 3)
            pipelineFragment = &native.maskedColorDepth;
        const auto &p = pipeline(vs, pipelineFragment, color ? color->format : VK_FORMAT_UNDEFINED,
                                 depth ? depth->format : VK_FORMAT_UNDEFINED, flags, a, false, unusedColor);
        const uint32_t requiredTextures = p.textures, requiredCubes = p.cubes;
        struct ColorLookup {
            float inverseScale;
            uint32_t mask;
            uint32_t size[2];
        };
        ColorLookup colorLookup{1.0f / scale, 0, {0, 0}};
        struct BloomControl {
            float renderScale;
            uint32_t snap;
            uint32_t padding[2];
        };
        BloomControl bloomControl{float(scale), 0, {0, 0}};
        std::array<uint32_t, 4> shadowControl{1, 0, 0, 0};
        const std::string_view fragmentName = draw.fragmentName;
        const bool bloomFilter = fragmentName == "XRUtil_ShrinkTexture8" || fragmentName == "XREngine_GaussClamped";
        const bool spatialColorCubeCopy =
            fragmentName == "XREngine_CCFuser" && (fflags == 0 || fflags == 1 || fflags == 2);
        const unsigned colorLookupSlots = scale == 1                                          ? 0u
                                          : fragmentName == "XREngine_CCFuser" && fflags == 2 ? 1u << 1
                                          : fragmentName == "XREngine_Final5" && (fflags & 4) ? 1u << 2
                                                                                              : 0u;
        std::optional<FlatPostQuad> postQuad;
        bool postQuadChecked = false;
        const auto checkedPostQuad = [&]() -> const FlatPostQuad * {
            if (!postQuadChecked) {
                postQuad = flatPostQuad(draw, scale);
                postQuadChecked = true;
            }
            return postQuad ? &*postQuad : nullptr;
        };
        auto effectiveSamplers = draw.samplers;
        std::array<ImagePtr, 16> textures{};
        std::array<Native::EngineVector, 16> scales{};
        for (auto &s : scales)
            s.fill(1);
        for (unsigned slot = 0; slot < 16; ++slot) {
            if (!(requiredTextures & (1u << slot)))
                continue;
            const auto &t = draw.textureObjects[slot];
            auto foundResolved = resolved.find(t.key());
            if (t.object && foundResolved != resolved.end())
                textures[slot] = foundResolved->second.texture;
            else if (draw.textures[slot]) {
                auto effective = draw.textures[slot];
                if (slot == 0 && draw.subtitle && draw.material == Native::WorldMaterial::fixed &&
                    effective->faces == 1) {
                    const auto factor = Native::subtitleFontRasterScale(height, frameSettings.subtitleScalePercent);
                    if (auto replacement = Native::subtitleFontReplacementFor(draw.textureIds[slot], effective, factor))
                        effective = replacement;
                }
                if (effective->promptOrigin)
                    if (auto replacement = Native::promptReplacementFor(draw.textureIds[slot], effective,
                                                                        promptSource, draw.promptContext))
                        effective = replacement;
                textures[slot] = image(effective);
            }
            auto &captured = effectiveSamplers[slot];
            if (shadowProjector && slot == 0 && scale > 1 && t.object && foundResolved != resolved.end() &&
                textures[slot] == foundResolved->second.texture && textures[slot]->width == uint64_t(t.width) * scale &&
                textures[slot]->height == uint64_t(t.height) * scale && !textures[slot]->cube &&
                textures[slot]->layers == 1 && textures[slot]->levels == 1)
                shadowControl[0] = scale;
            const bool resolvedColor = t.object && foundResolved != resolved.end() && t.faces == 1 &&
                                       t.mipLevels == 1 && t.firstMip == 0 && captured.valid && captured.minLinear &&
                                       captured.magLinear && captured.anisotropy == 1 && captured.bias == 0 &&
                                       captured.minLevel == 0 && (captured.maxLevel == 0 || captured.baseOnly);
            const bool clampedColor = resolvedColor && captured.address[0] == 2 && captured.address[1] == 2 &&
                                      (t.format == 6 || t.format == 26 || t.format == 54);
            const bool bloomInput = (bloomFilter && slot == 0) ||
                                    (fragmentName == "XREngine_Final5" && (fflags & 8) && slot == 1);
            if (scale > 1 && bloomInput && clampedColor) {
                textures[slot] = logicalBloomView(foundResolved->second);
                if (bloomFilter)
                    bloomControl.snap = 1;
            }
            if (scale > 1 && slot == 0 && fragmentName == "MRenderXenon_Attrib_TexEnvMode01" && fflags == 0 &&
                draw.material == Native::WorldMaterial::fixed && clampedColor &&
                !blurRectEmpty(foundResolved->second.logicalBlurRegion)) {
                if (const auto *quad = checkedPostQuad();
                    quad && blurCopyFootprint(*quad, foundResolved->second.logicalBlurRegion, t.width, t.height,
                                              scale)) {
                    colorLookup.mask |= 1;
                    colorLookup.size[0] = t.width;
                    colorLookup.size[1] = t.height;
                }
            }
            if (scale > 1 && spatialColorCubeCopy && slot == (fflags == 2 ? 0u : 1u) && draw.textures[slot] &&
                draw.textures[slot]->width == 324 && draw.textures[slot]->height == 18) {
                captured.minLinear = captured.magLinear = captured.mipLinear = false;
                captured.anisotropy = 1;
                captured.baseOnly = true;
            }
            if ((colorLookupSlots & (1u << slot)) && resolvedColor && t.width == 324 && t.height == 18 &&
                foundResolved->second.texture->width == 324 * scale &&
                foundResolved->second.texture->height == 18 * scale && foundResolved->second.texture->levels == 1 &&
                !foundResolved->second.texture->cube && foundResolved->second.texture->layers == 1)
                colorLookup.mask |= 1u << slot;
            scales[slot].fill(std::exp2(float(t.exponent)));
        }
        if (fs)
            for (unsigned slot = 0; slot < 16; ++slot)
                if (requiredTextures & (1u << slot)) {
                    if (!textures[slot]) {
                        const auto &t = draw.textureObjects[slot];
                        const bool unbound = !draw.textureIds[slot] && !t.object && !t.storage && !draw.textures[slot];
                        if (draw.fragmentName != "XREngine_RadialBlurInvert" || slot < 1 || slot > 3 || !unbound)
                            return reject("missing required texture " + draw.fragmentName + ":" +
                                          std::to_string(slot));
                    } else if (bool(requiredCubes & (1u << slot)) != textures[slot]->cube)
                        return reject("texture dimensionality mismatch " + draw.fragmentName + ":" +
                                      std::to_string(slot));
                }
        // USER_CLIP 2 binds whole buffers as storage; keep cached geometry there.
        transientGeometry.clear();
        auto immediate = [&](const auto &source) { return clipMode != 2 && !source->address && !source->id; };
        auto &vb = immediate(g.vertices) ? transient(g.vertices, true) : geometry(g.vertices, true);
        auto &ib = immediate(g.indices) ? transient(g.indices, false) : geometry(g.indices, false);
        for (unsigned lane = 0; lane < draw.options.weights; ++lane)
            for (float index : vb.indexBounds[lane]) {
                const float address = std::floor(index * draw.constants.vectors[8][3]);
                if (!std::isfinite(address) || address < 0 || address > 153 ||
                    uint64_t(draw.constants.references[0][0]) + unsigned(address) + 2 >= 256)
                    return reject("world skinning palette address outside constants");
            }
        if (ib.maximumIndex >= vb.count)
            for (size_t i = g.firstIndex; i < g.firstIndex + g.indexCount; ++i)
                if (g.indices->indices[i] >= vb.count)
                    return reject("world index outside immutable vertex snapshot");
        VkRect2D scissor = rect(0, 0, w * scale, h * scale);
        if (flags & 0x20) {
            const auto lt = word(a + 112), rb = word(a + 116);
            const auto left = std::min((lt & 65535) * scale, w * scale), top = std::min((lt >> 16) * scale, h * scale),
                       right = std::min((rb & 65535) * scale, w * scale),
                       bottom = std::min((rb >> 16) * scale, h * scale);
            if (right <= left || bottom <= top)
                return true;
            scissor = rect(left, top, right - left, bottom - top);
        }
        if (probePhase >= 3) {
            const bool volume = !hasColor && (flags & 0x4000);
            if (probePhase == 5 || (probePhase == 3 ? volume : hasColor))
                scissor.extent = {std::min(scissor.extent.width, 4u), std::min(scissor.extent.height, 4u)};
        }
        if (clipMode == 2 && !ib.cullIndices) {
            const std::vector<uint32_t> expanded(g.indices->indices.begin(), g.indices->indices.end());
            ib.cullIndices = createBuffer(expanded.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
            std::memcpy(ib.cullIndices->mapped(), expanded.data(), expanded.size() * sizeof(uint32_t));
        }
        // Resolve every sampled resource before the pass: a layout barrier
        // after vkCmdBeginRendering would split it.
        ResourceKey resources;
        const auto fallbackSampler = sampler({}, true);
        const bool surfaceFiltering = fs && (fragmentName.starts_with("XRShader_FP20_") ||
                                             fragmentName.starts_with("XRShader_Decal") ||
                                             fragmentName.starts_with("VBOp_FP20_") ||
                                             fragmentName == "XRUtil_RenderSurface" || fragmentName == "TexEnvProj1");
        for (unsigned slot = 0; slot < 16; ++slot) {
            resources.views[slot] = black->view;
            resources.samplers[slot] = fallbackSampler;
            if (!fs || !(requiredTextures & (1u << slot)))
                continue;
            auto selected = textures[slot] ? textures[slot] : (requiredCubes & (1u << slot)) ? blackCube : black;
            sampled(*selected);
            resources.views[slot] = selected->view;
            auto sampledState = effectiveSamplers[slot];
            if (surfaceFiltering && sampledState.valid && sampledState.minLinear && sampledState.magLinear &&
                !sampledState.baseOnly && draw.textures[slot] && !(requiredCubes & (1u << slot)) &&
                frameSettings.anisotropyLevels > 1)
                sampledState.anisotropy = uint8_t(frameSettings.anisotropyLevels);
            if (draw.textures[slot])
                sampledState.minLevel = std::max(sampledState.minLevel, uint8_t(draw.textures[slot]->firstMip));
            resources.samplers[slot] =
                sampler(sampledState,
                        draw.material == Native::WorldMaterial::post || draw.material == Native::WorldMaterial::fixed,
                        shadowProjector && slot == 0);
            ++textureBinds;
        }
        resources.storage = {clipMode == 2 ? vb.buffer->buffer : dummyStorage->buffer,
                             clipMode == 2 ? ib.cullIndices->buffer : dummyStorage->buffer};
        begin(color, depth);
        auto c = current->command;
        bindPipeline(c, p.state);
        if (!worldStateValid) {
            vk13.CmdSetPrimitiveTopology(c, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
            depthStateValid = false;
        }
        applyDepthState(c, depthState(flags, a));
        if (!worldStateValid || boundStencil != a[124]) {
            vkCmdSetStencilReference(c, VK_STENCIL_FACE_FRONT_AND_BACK, a[124]);
            boundStencil = a[124];
        }
        const VkCullModeFlags cull = (flags & 0x800) ? VK_CULL_MODE_BACK_BIT : VK_CULL_MODE_NONE;
        const auto winding = (!(flags & 0x800) || (flags & 0x1000)) ? VK_FRONT_FACE_COUNTER_CLOCKWISE
                                                                     : VK_FRONT_FACE_CLOCKWISE;
        if (!worldStateValid || boundCull != cull)
            vk13.CmdSetCullMode(c, boundCull = cull);
        if (!worldStateValid || boundWinding != winding)
            vk13.CmdSetFrontFace(c, boundWinding = winding);
        // The engine's offset is in depth units (see D3D11 depthBias); Vulkan's
        // constant factor counts representable depth steps, rounded away from zero.
        const float offset = (flags & 0x40000) ? std::bit_cast<float>(word(a + 104)) * -0x1p-19f : 0.0f;
        const std::array<float, 2> bias{
            std::copysign(std::ceil(std::abs(offset) * 16777215.0f), offset),
            (flags & 0x40000) ? -std::bit_cast<float>(word(a + 100)) * scale : 0.0f};
        if (!worldStateValid || boundBias != bias) {
            vkCmdSetDepthBias(c, bias[0], 0, bias[1]);
            boundBias = bias;
        }
        const auto viewport = viewportOf(float(draw.viewport[0] * scale), float(draw.viewport[1] * scale),
                                         float(draw.viewport[2] * scale), float(draw.viewport[3] * scale));
        if (!worldStateValid || std::memcmp(&boundViewport, &viewport, sizeof(viewport))) {
            vkCmdSetViewport(c, 0, 1, &viewport);
            boundViewport = viewport;
        }
        if (!worldStateValid || std::memcmp(&boundScissor, &scissor, sizeof(scissor))) {
            vkCmdSetScissor(c, 0, 1, &scissor);
            boundScissor = scissor;
        }
        if (clipMode != 2 && (boundVertex != vb.buffer->buffer || boundVertexOffset != vb.offset)) {
            vkCmdBindVertexBuffers(c, 0, 1, &vb.buffer->buffer, &vb.offset);
            boundVertex = vb.buffer->buffer;
            boundVertexOffset = vb.offset;
        }
        worldStateValid = true;
        beginUniforms();
        if (sparseBankUploads && clipMode == 0 && !draw.options.weights) {
            if (draw.options != planOptions || draw.constants.references != planReferences) {
                bankPlan = worldConstantRanges(draw.options, draw.constants.references);
                planOptions = draw.options;
                planReferences = draw.constants.references;
            }
            uniformBankRows(vBank, draw.constants.vectors, bankPlan);
        } else
            uniform(vBank, draw.constants.vectors.data(), sizeof(draw.constants.vectors));
        uniform(vRefs, draw.constants.references.data(), sizeof(draw.constants.references));
        const std::array<Native::EngineVector, 2> viewportConstants{draw.depthRange, Native::EngineVector{1, 0, 0, 0}};
        uniform(vViewport, viewportConstants.data(), sizeof(viewportConstants));
        struct Clip {
            std::array<Native::EngineVector, 6> planes;
            std::array<uint32_t, 4> control;
        };
        const Clip clip{draw.clipPlanes.planes, {draw.clipPlanes.enabledMask(), 0, 0, 0}};
        uniform(vClip, &clip, sizeof(clip));
        if (clipMode == 2) {
            const std::array<uint32_t, 4> range{g.firstIndex, 0, 0, 0};
            uniform(vCull, range.data(), sizeof(range));
        }
        if (fs) {
            uniform(fEnv, draw.fragmentConstants.data(), sizeof(draw.fragmentConstants));
            uniform(fScales, scales.data(), sizeof(scales));
            struct Alpha {
                uint32_t function;
                float reference;
                uint32_t padding[2];
            };
            const Alpha alpha{(flags & 1) ? 8u : unsigned(a[97]), float((unsigned(a[98]) << 8) | a[99]) / 255.0f,
                              {0, 0}};
            uniform(fAlpha, &alpha, sizeof(alpha));
            uniform(fColorLookup, &colorLookup, sizeof(colorLookup));
            uniform(fBloom, &bloomControl, sizeof(bloomControl));
            std::array<float, 16> lodBias{};
            for (unsigned slot = 0; slot < 16; ++slot)
                lodBias[slot] = draw.samplers[slot].bias;
            uniform(fLodBias, lodBias.data(), sizeof(lodBias));
            uniform(fShadow, shadowControl.data(), sizeof(shadowControl));
        }
        bindUniforms(c);
        bindResources(c, resources);
        if (clipMode == 2)
            vkCmdDraw(c, g.indexCount, 1, 0, 0);
        else {
            vkCmdBindIndexBuffer(c, ib.buffer->buffer, ib.offset, VK_INDEX_TYPE_UINT16);
            vkCmdDrawIndexed(c, g.indexCount, 1, g.firstIndex, 0, 0);
        }
        if (hasColor) {
            auto &output = surfaces.at(draw.surfaceKey(0));
            if ((flags & 0x1100000) && (!blurRectEmpty(output.logicalBlurRegion) ||
                                        (fragmentName == "XREngine_GaussClamped" && bloomControl.snap))) {
                const auto *quad = checkedPostQuad();
                BlurRect written = quad ? quad->rectangle
                                        : BlurRect{draw.viewport[0], draw.viewport[1],
                                                   draw.viewport[0] + draw.viewport[2],
                                                   draw.viewport[1] + draw.viewport[3]};
                if (flags & 0x20) {
                    const auto lt = word(a + 112), rb = word(a + 116);
                    written = blurRectIntersection(written, {lt & 65535, lt >> 16, rb & 65535, rb >> 16});
                }
                invalidateBlurRect(output.logicalBlurRegion, written);
                if (quad && fragmentName == "XREngine_GaussClamped" && bloomControl.snap &&
                    !(flags & (1u | 6u | 8u | 0x800u | 0x4000u | 0x40000u)) && a[97] == 8 &&
                    (flags & 0x1100000) == 0x1100000 && !blurRectEmpty(written))
                    output.logicalBlurRegion = written;
            }
        }
        if (unusedColor && (mergeSkip & 32))
            invalidateBindings();
        ++draws;
        if (pass.profiled)
            ++current->passRecords.back().draws;
        Native::recordWorldSubmission(draw.material);
        return true;
    }

    bool clear(const Native::WorldClear &c) {
        bool encoded = false;
        for (unsigned slot = 0; slot < 5; ++slot) {
            const bool depth = slot == 4;
            if (!c.targets[slot] || !(depth ? c.flags & 48 : c.flags & 1))
                continue;
            auto &s = surface(c.surfaceKey(slot), c.viewport[0] + c.viewport[2], c.viewport[1] + c.viewport[3], depth);
            auto rectangle = c.rectangle.value_or(std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)});
            for (unsigned i = 0; i < 4; ++i)
                rectangle[i] = std::clamp(rectangle[i], 0, int32_t(i % 2 ? s.height : s.width));
            if (rectangle[2] <= rectangle[0] || rectangle[3] <= rectangle[1])
                continue;
            encoded = true;
            if (!depth)
                invalidateBlurRect(s.logicalBlurRegion, {uint32_t(rectangle[0]), uint32_t(rectangle[1]),
                                                         uint32_t(rectangle[2]), uint32_t(rectangle[3])});
            const bool full = rectangle == std::array<int32_t, 4>{0, 0, int32_t(s.width), int32_t(s.height)};
            // Into the open pass: no break, whatever the rectangle.
            if (pass.open && pass.layer == 0 && (depth ? pass.depth == s.texture : pass.color == s.texture)) {
                VkClearAttachment attachment{};
                if (depth) {
                    attachment.aspectMask = ((c.flags & 16) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) |
                                            ((c.flags & 32) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                    attachment.clearValue.depthStencil = {std::clamp(c.depth, 0.0f, 1.0f), c.stencil};
                } else {
                    attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    attachment.clearValue.color = {{c.color[0], c.color[1], c.color[2], c.color[3]}};
                }
                VkClearRect area{};
                const auto x = std::min(uint32_t(rectangle[0]) * scale, pass.extent.width),
                           y = std::min(uint32_t(rectangle[1]) * scale, pass.extent.height);
                const auto right = full ? pass.extent.width : std::min(uint32_t(rectangle[2]) * scale, pass.extent.width),
                           bottom = full ? pass.extent.height : std::min(uint32_t(rectangle[3]) * scale, pass.extent.height);
                if (right > x && bottom > y) {
                    area.rect = rect(x, y, right - x, bottom - y);
                    area.layerCount = 1;
                    vkCmdClearAttachments(current->command, 1, &attachment, 1, &area);
                    ++passBreaks.inPassClears;
                }
                continue;
            }
            if (full) {
                // Deferred: the next pass on this surface clears as it loads.
                auto &image = *s.texture;
                if (!image.clearPending) {
                    image.pendingDepthLoad = image.pendingStencilLoad = VK_ATTACHMENT_LOAD_OP_LOAD;
                    image.pendingClear = {};
                }
                if (depth) {
                    if (c.flags & 16) {
                        image.pendingDepthLoad = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        image.pendingClear.depthStencil.depth = std::clamp(c.depth, 0.0f, 1.0f);
                    }
                    if (c.flags & 32) {
                        image.pendingStencilLoad = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        image.pendingClear.depthStencil.stencil = c.stencil;
                    }
                } else
                    image.pendingClear.color = {{c.color[0], c.color[1], c.color[2], c.color[3]}};
                if (!image.clearPending) {
                    image.clearPending = true;
                    pendingClears.push_back(s.texture);
                }
                continue;
            }
            const auto retainedQuery = activeQuery;
            activeQuery = SIZE_MAX;
            try {
                begin(depth ? nullptr : s.texture, depth ? s.texture : nullptr);
            } catch (...) {
                activeQuery = retainedQuery;
                throw;
            }
            activeQuery = retainedQuery;
            auto cb = current->command;
            const auto &p = pipeline(native.clearVertex, depth ? nullptr : &native.clearFragment,
                                     depth ? VK_FORMAT_UNDEFINED : s.texture->format,
                                     depth ? s.texture->format : VK_FORMAT_UNDEFINED);
            bindPipeline(cb, p.state);
            setNativeState(cb, s.width * scale, s.height * scale,
                           rect(int64_t(rectangle[0]) * scale, int64_t(rectangle[1]) * scale,
                                int64_t(rectangle[2] - rectangle[0]) * scale,
                                int64_t(rectangle[3] - rectangle[1]) * scale));
            DepthState state;
            state.write = depth && (c.flags & 16);
            if (depth && (c.flags & 32)) {
                state.stencil = VK_TRUE;
                state.front = state.back = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_KEEP};
            }
            applyDepthState(cb, state);
            vkCmdSetStencilReference(cb, VK_STENCIL_FACE_FRONT_AND_BACK, c.stencil);
            const std::array<Native::EngineVector, 2> constants{
                c.color, Native::EngineVector{std::clamp(c.depth, 0.0f, 1.0f), 0, 0, 0}};
            vkCmdPushConstants(cb, nativeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                               sizeof(constants), constants.data());
            vkCmdDraw(cb, 3, 1, 0, 0);
            endPass();
        }
        return encoded;
    }
    bool resolve(const Native::WorldResolve &r) {
        const unsigned slot = r.flags & 7;
        const bool depth = slot == 4;
        if (slot > 4 || !r.destination.object || r.mip || r.face >= r.destination.faces)
            return reject("unsupported resolve descriptor");
        auto found = surfaces.find(r.surfaceKey(slot));
        if (found == surfaces.end())
            return reject("resolve source surface missing");
        auto &source = found->second;
        VkFormat format = VK_FORMAT_UNDEFINED;
        switch (r.destination.format) {
        case 6:
            format = VK_FORMAT_R8G8B8A8_UNORM;
            break;
        case 54:
            format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            break;
        case 26:
            format = rgba16Format;
            break;
        case 23:
            if (depth)
                format = VK_FORMAT_R32_SFLOAT;
            break;
        }
        if (format == VK_FORMAT_UNDEFINED)
            return reject("unsupported resolve pixel format " + std::to_string(r.destination.format));
        if (r.rectangle[0] >= r.rectangle[2] || r.rectangle[1] >= r.rectangle[3])
            return reject("empty resolve rectangle");
        auto &destination = resolved[r.destination.key()];
        if (!destination.texture || destination.width != r.destination.width ||
            destination.height != r.destination.height || destination.texture->format != format) {
            const bool cube = r.destination.faces == 6 && r.destination.width == r.destination.height;
            destination = Surface{};
            destination.texture = createImage(r.destination.width * scale, r.destination.height * scale, format,
                                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                                  VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                              r.destination.faces, 1, cube);
            destination.width = r.destination.width;
            destination.height = r.destination.height;
            for (unsigned f = 0; f < r.destination.faces; ++f)
                clearImage(destination.texture, f);
        }
        auto region = r.rectangle;
        region[2] = std::min({(region[2] + 7u) & ~7u, source.width, region[0] + destination.width - r.offset[0]});
        region[3] = std::min({(region[3] + 7u) & ~7u, source.height, region[1] + destination.height - r.offset[1]});
        const BlurRect copied = region;
        for (auto &c : region)
            c *= scale;
        transfer(source.texture, destination.texture, region, {r.offset[0] * scale, r.offset[1] * scale},
                 std::exp2(float(r.exponent)), r.face);
        destination.logicalValid = false;
        const BlurRect written{r.offset[0], r.offset[1], r.offset[0] + copied[2] - copied[0],
                               r.offset[1] + copied[3] - copied[1]};
        invalidateBlurRect(destination.logicalBlurRegion, written);
        if (!depth && r.destination.faces == 1) {
            auto known = blurRectIntersection(source.logicalBlurRegion, copied);
            if (!blurRectEmpty(known)) {
                for (unsigned c = 0; c < 2; ++c) {
                    known[c] = known[c] - copied[c] + r.offset[c];
                    known[c + 2] = known[c + 2] - copied[c] + r.offset[c];
                }
                destination.logicalBlurRegion = known;
            }
        } else
            destination.logicalBlurRegion = {};
        auto reset = [&](unsigned target, bool d) {
            Native::WorldClear c;
            c.targets[target] = r.targets[target];
            c.surfaceBindings[target] = r.surfaceBindings[target];
            c.viewport = r.viewport;
            c.flags = d ? 48 : 1;
            c.color = r.color;
            c.depth = r.depth;
            c.stencil = r.stencil;
            c.rectangle = std::array<int32_t, 4>{int32_t(r.rectangle[0]), int32_t(r.rectangle[1]),
                                                 int32_t((r.rectangle[2] + 7u) & ~7u),
                                                 int32_t((r.rectangle[3] + 7u) & ~7u)};
            clear(c);
        };
        if ((r.flags & 0x100) && !depth)
            reset(slot, false);
        if ((r.flags & 0x200) && r.targets[4])
            reset(4, true);
        return true;
    }
    void simple(const SimpleMesh &mesh) {
        invalidateBindings();
        if (mesh.vertices.empty() || mesh.indices.empty())
            return;
        for (auto i : mesh.indices)
            if (i >= mesh.vertices.size())
                throw std::invalid_argument("Invalid immediate mesh index");
        ImagePtr t, uv;
        const Shader *fragment = &native.alphaFragment;
        bool blend = !mesh.opaque;
        std::shared_ptr<const ColorImage> subtitleImage;
        if (mesh.subtitle) {
            const auto factor = Native::subtitleFontRasterScale(height, frameSettings.subtitleScalePercent);
            if (mesh.colorTexture)
                subtitleImage = Native::subtitleFontReplacementFor(mesh.textureId, mesh.colorTexture, factor);
            else if (mesh.texture)
                subtitleImage = Native::subtitleFontReplacementFor(mesh.textureId, mesh.texture, factor);
        }
        if (mesh.video) {
            const auto &video = *mesh.video;
            if (!video.width || !video.height || video.luma.size() != size_t(video.width) * video.height ||
                video.chroma.size() != size_t(video.width) * video.height / 2)
                throw std::invalid_argument("Invalid owned video frame");
            constexpr auto usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            t = createImage(video.width, video.height, VK_FORMAT_R8_UNORM, usage);
            uv = createImage(std::max(1u, video.width / 2), std::max(1u, video.height / 2), VK_FORMAT_R8G8_UNORM, usage);
            uploadPixels(*t, video.luma.data(), video.luma.size());
            // Chroma rows are video.width bytes: width/2 V,U pairs.
            uploadPixels(*uv, video.chroma.data(), size_t(uv->width) * 2 * uv->height);
            fragment = &native.videoFragment;
            blend = false;
        } else if (mesh.colorTexture || subtitleImage) {
            auto effective = subtitleImage ? subtitleImage : mesh.colorTexture;
            if (auto replacement = Native::promptReplacementFor(mesh.textureId, effective, promptSource, mesh.promptContext))
                effective = replacement;
            t = image(effective);
            fragment = &native.colorFragment;
        } else if (mesh.texture) {
            auto found = alphaImages.find(mesh.texture.get());
            if (found == alphaImages.end()) {
                const auto &a = *mesh.texture;
                if (!a.width || !a.height || a.pixels.size() != size_t(a.width) * a.height)
                    throw std::invalid_argument("Invalid alpha image");
                auto native = createImage(a.width, a.height, VK_FORMAT_R8_UNORM,
                                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                uploadPixels(*native, a.pixels.data(), a.pixels.size());
                found = alphaImages.emplace(mesh.texture.get(), AlphaTexture{mesh.texture, native}).first;
            }
            t = found->second.texture;
        } else
            throw std::invalid_argument("Immediate mesh has no image");
        sampled(*t);
        if (uv)
            sampled(*uv);
        const auto vertexBytes = mesh.vertices.size() * sizeof(SimpleVertex);
        auto vb = stream(vertexBytes, 16);
        std::memcpy(vb.data, mesh.vertices.data(), vertexBytes);
        auto ib = stream(mesh.indices.size() * 2, 4);
        std::memcpy(ib.data, mesh.indices.data(), mesh.indices.size() * 2);
        begin(target, nullptr);
        auto c = current->command;
        bindPipeline(c, pipeline(native.simpleVertex, fragment, target->format, VK_FORMAT_UNDEFINED, 0, nullptr, blend).state);
        setNativeState(c, width, height, rect(0, 0, width, height));
        bindNative(c, *t, uv.get());
        vkCmdBindVertexBuffers(c, 0, 1, &vb.buffer, &vb.offset);
        vkCmdBindIndexBuffer(c, ib.buffer, ib.offset, VK_INDEX_TYPE_UINT16);
        boundVertex = VK_NULL_HANDLE;
        vkCmdPushConstants(c, nativeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(mesh.projection), mesh.projection.data());
        vkCmdDrawIndexed(c, uint32_t(mesh.indices.size()), 1, 0, 0, 0);
        ++draws;
        if (pass.profiled)
            ++current->passRecords.back().draws;
    }
    void render(const std::vector<SimpleMesh> &meshes, const Native::PreviewFramePart &part) {
        if (part.first) {
            if (frameOpen)
                throw std::logic_error("Vulkan frame begun before previous tail");
            timing.cpuWaitMilliseconds = 0;
            timing.drawableWaitMilliseconds = 0;
            ensureCommand();
            endPass();
            worldPresented = false;
            if (costProbe) {
                probePhase = probePhaseOf(frames + 1);
                mergeDepthOnlyDraws = probePhase == 1 ? 3 : probePhase == 2 ? 1 : 0;
            }
            frameSettings = Native::graphicsSettings();
            inspect = false;
            switch (Native::nativeInput().promptSource()) {
            case Native::PromptInputSource::Controller: promptSource = Native::PromptRenderSource::Controller; break;
            case Native::PromptInputSource::PlayStation: promptSource = Native::PromptRenderSource::PlayStation; break;
            case Native::PromptInputSource::KeyboardMouse: promptSource = Native::PromptRenderSource::KeyboardMouse; break;
            }
            Attachment clearTarget{target, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, {}};
            clearTarget.clear.color = {{0, 0, 0, 1}};
            openPass(clearTarget, {});
            endPass();
        }
#if defined(__ANDROID__)
        drawShortcuts = !darkAndroidDrawShortcutsOff.load(std::memory_order_relaxed) &&
                        !darkAndroidOldPaths.load(std::memory_order_relaxed);
#endif
        for (const auto &mesh : meshes) {
            // The draws were written by another core and span ~100 cache lines;
            // fetch the scattered fields early, the constant bank streams itself.
            if (drawShortcuts && size_t(&mesh - meshes.data()) + 3 < meshes.size())
                if (const auto *next = (&mesh)[3].world.get()) {
                    __builtin_prefetch(next);
                    __builtin_prefetch(&next->geometry);
                    __builtin_prefetch(&next->options);
                    __builtin_prefetch(&next->constants);
                    __builtin_prefetch(&next->constants.references);
                    __builtin_prefetch(next->attributes.data() + 64);
                    __builtin_prefetch(&next->viewport);
                    __builtin_prefetch(&next->fragmentName);
                    __builtin_prefetch(&next->textureIds);
                    __builtin_prefetch(next->textureObjects.data());
                    __builtin_prefetch(next->samplers.data());
                    __builtin_prefetch(next->textures.data());
                }
            ensureCommand();
            if (mesh.displayGamma) {
                if (!gamma || *gamma != *mesh.displayGamma) {
                    // Frames in flight keep their own immutable ramp.
                    auto next = createBuffer(sizeof(mesh.displayGamma->entries), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
                    std::memcpy(next->mapped(), mesh.displayGamma->entries.data(), sizeof(mesh.displayGamma->entries));
                    gammaBuffer = next;
                }
                gamma = mesh.displayGamma;
            } else if (mesh.worldQuery) {
                if (mesh.worldQueryBegin) {
                    if (activeQuery != SIZE_MAX)
                        throw std::logic_error("Nested Vulkan visibility query");
                    endQuerySegment();
                    queries.push_back({mesh.worldQuery, {}});
                    activeQuery = queries.size() - 1;
                } else {
                    endQuerySegment();
                    activeQuery = SIZE_MAX;
                }
            } else if (mesh.worldClear)
                clear(*mesh.worldClear);
            else if (mesh.worldResolve)
                resolve(*mesh.worldResolve);
            else if (mesh.worldPresent) {
                auto found = resolved.find(mesh.worldPresent->key());
                auto &precision = displayPrecisionCounters;
                precision.lastCapturedPresentFormat = mesh.worldPresent->format;
                precision.lastCapturedPresentObject = mesh.worldPresent->object;
                precision.lastCapturedPresentStorage = mesh.worldPresent->storage;
                precision.lastCapturedPresentKey = mesh.worldPresent->key();
                precision.lastResolvedSourceFormat = found == resolved.end() ? 0u : uint32_t(found->second.texture->format);
                precision.lastPresentFrameId = frames + 1;
                precision.lastPresentGammaPresent = bool(gamma);
                precision.lastPresentGammaPiecewise = gamma && gamma->piecewise;
                if (found == resolved.end())
                    reject("present frontbuffer was not resolved");
                else {
                    const auto &source = found->second.texture;
                    transfer(source, target,
                             {0, 0, std::min(source->width, target->width), std::min(source->height, target->height)},
                             {0, 0}, 1, 0);
                    worldPresented = true;
                }
            } else if (mesh.world)
                drawWorld(*mesh.world);
            else
                simple(mesh);
        }
        frameOpen = !part.last;
        if (part.last) {
            ++frames;
            commandFrameId = frames;
            Native::recordPreviewRender(meshes.size());
        }
    }

    // Presentation. The swapchain keeps the render size; Android's
    // compositor scales it into the window, like Metal's fixed drawableSize.
    void destroySwapchain() {
        if (!swapchain && presentSemaphores.empty())
            return;
        if (device)
            vkDeviceWaitIdle(device);
        swapchainImages.clear();
        graveyard.collect(UINT64_MAX - 1); // Idle device: views can go now.
        for (auto semaphore : presentSemaphores)
            vkDestroySemaphore(device, semaphore, nullptr);
        presentSemaphores.clear();
        if (swapchain)
            vkDestroySwapchainKHR(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
    }
    void queryWindowSize(int32_t &w, int32_t &h) const noexcept {
        w = h = 0;
#if defined(__ANDROID__)
        if (window) {
            w = ANativeWindow_getWidth(static_cast<ANativeWindow *>(window));
            h = ANativeWindow_getHeight(static_cast<ANativeWindow *>(window));
        }
#endif
    }
    void createSwapchain() {
        swapchainDirty = false;
        if (!windowSurface)
            return;
        VkSurfaceCapabilitiesKHR caps{};
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(core.physical, windowSurface, &caps),
              "Query Vulkan surface capabilities");
        queryWindowSize(windowWidth, windowHeight);
        uint32_t count = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(core.physical, windowSurface, &count, nullptr);
        std::vector<VkSurfaceFormatKHR> formats(count);
        vkGetPhysicalDeviceSurfaceFormatsKHR(core.physical, windowSurface, &count, formats.data());
        if (formats.empty())
            throw std::runtime_error("Vulkan surface has no formats");
        // UNORM only: the display pass already writes display-referred values.
        VkSurfaceFormatKHR chosen = formats[0];
        int best = -1;
        for (const auto &f : formats) {
            int rank = -1;
            if (f.colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                continue;
            if (f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32)
                rank = displayPrecision == MetalDisplayPrecision::Original10 ? 3 : 0;
            else if (f.format == VK_FORMAT_R8G8B8A8_UNORM)
                rank = 2;
            else if (f.format == VK_FORMAT_B8G8R8A8_UNORM)
                rank = 1;
            if (rank > best) {
                best = rank;
                chosen = f;
            }
        }
        uint32_t modeCount = 0;
        vkGetPhysicalDeviceSurfacePresentModesKHR(core.physical, windowSurface, &modeCount, nullptr);
        std::vector<VkPresentModeKHR> modes(modeCount);
        vkGetPhysicalDeviceSurfacePresentModesKHR(core.physical, windowSurface, &modeCount, modes.data());
        swapchainVsync = frameSettings.verticalSync;
        swapchainPaced = pacingWanted();
        auto mode = VK_PRESENT_MODE_FIFO_KHR;
        if (!swapchainVsync && !swapchainPaced && std::find(modes.begin(), modes.end(), VK_PRESENT_MODE_MAILBOX_KHR) != modes.end())
            mode = VK_PRESENT_MODE_MAILBOX_KHR;
        VkExtent2D extent{std::clamp(width, caps.minImageExtent.width, std::max(caps.minImageExtent.width, caps.maxImageExtent.width)),
                          std::clamp(height, caps.minImageExtent.height, std::max(caps.minImageExtent.height, caps.maxImageExtent.height))};
        if (!extent.width || !extent.height)
            return;
        uint32_t images = std::max(caps.minImageCount + 1, 3u);
        if (caps.maxImageCount)
            images = std::min(images, caps.maxImageCount);
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = windowSurface;
        info.minImageCount = images;
        info.imageFormat = chosen.format;
        info.imageColorSpace = chosen.colorSpace;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                          (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        // Identity lets the compositor rotate; the display pass stays upright.
        info.preTransform = (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
                                ? VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR : caps.currentTransform;
        info.compositeAlpha = (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                  ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                  : (caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR)
                                        ? VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
                                        : VkCompositeAlphaFlagBitsKHR(caps.supportedCompositeAlpha &
                                                                      -caps.supportedCompositeAlpha);
        info.presentMode = mode;
        info.clipped = VK_TRUE;
        info.oldSwapchain = swapchain;
        VkSwapchainKHR next = VK_NULL_HANDLE;
        check(vkCreateSwapchainKHR(device, &info, nullptr, &next), "Create Vulkan swapchain");
        destroySwapchain();
        swapchain = next;
        swapchainFormat = chosen.format;
        swapchainExtent = extent;
        swapchainMode = mode;
        vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
        std::vector<VkImage> handles(count);
        vkGetSwapchainImagesKHR(device, swapchain, &count, handles.data());
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto handle : handles) {
            auto image = std::make_shared<GpuImage>();
            image->owner = &graveyard;
            image->external = true;
            image->image = handle;
            image->format = chosen.format;
            image->width = extent.width;
            image->height = extent.height;
            createViews(*image, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
            swapchainImages.push_back(image);
            VkSemaphore semaphore = VK_NULL_HANDLE;
            check(vkCreateSemaphore(device, &semaphoreInfo, nullptr, &semaphore), "Create Vulkan present semaphore");
            presentSemaphores.push_back(semaphore);
        }
        std::fprintf(stderr, "[VulkanPresent] swapchain %ux%u format=%u images=%u mode=%s window=%dx%d\n",
                     extent.width, extent.height, unsigned(chosen.format), count,
                     mode == VK_PRESENT_MODE_FIFO_KHR ? "fifo" : "mailbox", windowWidth, windowHeight);
    }
    void layoutPresentation() noexcept {
        int32_t w = 0, h = 0;
        queryWindowSize(w, h);
        if (w != windowWidth || h != windowHeight)
            swapchainDirty = true;
    }
    void setWindow(void *next) {
        // Android can take the window between two parts of a frame. The parts
        // recorded so far are submitted; the rest continue in a new buffer.
#if !defined(__ANDROID__)
        if (next)
            throw std::invalid_argument("Vulkan window presentation is implemented for Android only");
#endif
        submit(true);
        destroySwapchain();
        if (windowSurface)
            vkDestroySurfaceKHR(core.instance, windowSurface, nullptr);
        windowSurface = VK_NULL_HANDLE;
        window = next;
        if (!window)
            return;
        createWindowSurface();
        VkBool32 supported = VK_FALSE;
        vkGetPhysicalDeviceSurfaceSupportKHR(core.physical, family, windowSurface, &supported);
        if (!supported)
            throw std::runtime_error("Vulkan queue cannot present to this window");
        createSwapchain();
    }
    struct Display {
        uint32_t gamma, piecewise;
        float gain;
        uint32_t padding;
    };
    void displayPass(const ImagePtr &output, const ImagePtr &source, const Shader &fragment, const Display &values) {
        sampled(*source);
        begin(output, nullptr);
        auto c = current->command;
        bindPipeline(c, pipeline(native.screenVertex, &fragment, output->format, VK_FORMAT_UNDEFINED).state);
        setNativeState(c, output->width, output->height, rect(0, 0, output->width, output->height));
        bindNative(c, *source);
        vkCmdPushConstants(c, nativeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0,
                           sizeof(values), &values);
        vkCmdDraw(c, 3, 1, 0, 0);
        endPass();
    }
    void encodeNativeDisplay(const ImagePtr &output) {
        ImagePtr source = target;
        // The console display LUT transforms source texels before scaling
        // and post AA, independent of the output dimensions.
        if (gamma) {
            const bool exactTexels = displayPrecision == MetalDisplayPrecision::Original10;
            displayPass(calibrated, target, exactTexels ? native.displayTexel : native.display,
                        {1, uint32_t(gamma->piecewise), 1, 0});
            ++calibrationPasses;
            calibrationFrameId = frames;
            calibrationInitialized = true;
            source = calibrated;
        }
        const auto aa = frameSettings.antialiasing;
        const bool fxaa = aa != Native::AntialiasingMode::Off;
        if (aa != Native::AntialiasingMode::Off && aa != Native::AntialiasingMode::FXAA) {
            static bool reported = false;
            if (!reported) {
                reported = true;
                std::fprintf(stderr, "[VulkanSettings] SMAA and MSAA are not implemented; applying FXAA for the "
                                     "requested AA mode.\n");
            }
        }
        const bool exactTexels = !fxaa && displayPrecision == MetalDisplayPrecision::Original10 &&
                                 source->width == output->width && source->height == output->height;
        displayPass(output, source, fxaa ? native.fxaa : exactTexels ? native.displayTexel : native.display,
                    {0, 0, float(frameSettings.brightnessPercent) / 100.0f, 0});
        auto &precision = displayPrecisionCounters;
        precision.lastEncodedDisplayFrameId = frames;
        precision.lastEncodedPresentKey = precision.lastCapturedPresentKey;
        precision.lastEncodedCapturedPresentFormat = precision.lastCapturedPresentFormat;
        precision.lastEncodedSourceFormat = precision.lastResolvedSourceFormat;
        precision.lastEncodedDisplayGammaPresent = bool(gamma);
        precision.lastEncodedDisplayGammaPiecewise = gamma && gamma->piecewise;
    }
    void present() {
        if (frameOpen)
            throw std::logic_error("Cannot present a partial Vulkan frame");
        ensureCommand();
        endPass();
        if (!window) {
            encodeNativeDisplay(displayImage);
            submit(false);
            return;
        }
        if (swapchainDirty || !swapchain || swapchainVsync != frameSettings.verticalSync || swapchainPaced != pacingWanted()) {
            submit(true);
            ensureCommand();
            createSwapchain();
        }
        uint32_t index = 0;
        VkResult acquired = VK_ERROR_OUT_OF_DATE_KHR;
        const auto start = std::chrono::steady_clock::now();
        if (swapchain)
            acquired = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, current->acquire, VK_NULL_HANDLE, &index);
        timing.drawableWaitMilliseconds =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        if (acquired == VK_SUBOPTIMAL_KHR) {
#if !defined(__ANDROID__)
            // Android reports SUBOPTIMAL on every frame when the panel is rotated and
            // the swapchain keeps an identity transform; window size changes are
            // caught by layoutPresentation instead.
            swapchainDirty = true;
#endif
            acquired = VK_SUCCESS;
        }
        else if (acquired != VK_SUCCESS) {
            // No drawable: finish the frame's work without presenting.
            if (acquired != VK_ERROR_OUT_OF_DATE_KHR && acquired != VK_ERROR_SURFACE_LOST_KHR)
                throw failure("Acquire Vulkan swapchain image", acquired);
            swapchainDirty = true;
            submit(false);
            return;
        }
        auto &output = swapchainImages.at(index);
        // Acquired contents are undefined; the semaphore wait orders the
        // first barrier after the presentation engine's read.
        output->layout = VK_IMAGE_LAYOUT_UNDEFINED;
        output->stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        output->access = 0;
        output->written = false;
        encodeNativeDisplay(output);
        transition(*output, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, false);
        if (framePacing && (!refreshNanoseconds || frames % 120 == 0)) {
            if (!getRefreshCycle)
                getRefreshCycle = reinterpret_cast<PFN_vkGetRefreshCycleDurationGOOGLE>(
                    vkGetDeviceProcAddr(device, "vkGetRefreshCycleDurationGOOGLE"));
            VkRefreshCycleDurationGOOGLE cycle{};
            if (getRefreshCycle && getRefreshCycle(device, swapchain, &cycle) == VK_SUCCESS)
                refreshNanoseconds = cycle.refreshDuration;
        }
        const PresentRequest request{index};
        submit(false, &request);
    }

    // Readback of a single-level 2D color image, synchronously.
    std::vector<uint8_t> readImage(GpuImage &image) {
        const size_t row = size_t(image.width) * 4;
        auto buffer = createBuffer(row * image.height, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true,
                                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
        ensureCommand();
        transition(image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
                   VK_ACCESS_TRANSFER_READ_BIT, false);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {image.width, image.height, 1};
        vkCmdCopyImageToBuffer(command(), image.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->buffer, 1, &copy);
        VkBufferMemoryBarrier host{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        host.srcQueueFamilyIndex = host.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        host.buffer = buffer->buffer;
        host.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(command(), VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1,
                             &host, 0, nullptr);
        submit(true);
        std::vector<uint8_t> pixels(row * image.height);
        for (uint32_t y = 0; y < image.height; ++y)
            decodeDisplayRow(pixels.data() + y * row, buffer->mapped() + y * row, image.width, image.format);
        return pixels;
    }
    void printPerformance() const {
        std::fprintf(stderr,
                     "[VulkanPerformance] frames=%llu draws=%llu rejected=%llu shaders=%llu pipelines=%llu "
                     "uploads=%llu bc1=%llu bc3=%llu bcBytes=%llu constantUploads=%llu constantBytes=%llu "
                     "constantSkips=%llu textureBinds=%llu stateBindings=%llu renderPasses=%llu querySegments=%llu "
                     "imageBytes=%zu imageAllocated=%zu deviceBytes=%llu blockBytes=%llu dedicated=%llu "
                     "vertexCache=%zu indexCache=%zu transientGeometry=%llu "
                     "passBreaks barrier=%llu target=%llu query=%llu reopen=%llu clears folded=%llu flushed=%llu inPass=%llu "
                     "resourceSetReuses=%llu mergedDepthOnly=%llu lostQueries=%llu pacing refreshNs=%llu paced=%llu resyncs=%llu phase samples=%llu errorUs=%lld mergeKinds stencil=%llu fragment=%llu size=%llu write=%llu query=%llu\n",
                     (unsigned long long)frames, (unsigned long long)draws, (unsigned long long)rejected,
                     (unsigned long long)shaderCompiles, (unsigned long long)pipelineCompiles,
                     (unsigned long long)uploads, (unsigned long long)bc1Uploads, (unsigned long long)bc3Uploads,
                     (unsigned long long)bcUploadBytes, (unsigned long long)constantUploads,
                     (unsigned long long)constantBytes, (unsigned long long)constantSkips,
                     (unsigned long long)textureBinds, (unsigned long long)stateBindings,
                     (unsigned long long)queryCounters.renderEncoders, (unsigned long long)queryCounters.segments,
                     imageBytes, imageAllocatedBytes, (unsigned long long)allocator.allocatedBytes,
                     (unsigned long long)allocator.blockBytes, (unsigned long long)allocator.dedicatedCount,
                     vertices.size(), indices.size(), (unsigned long long)transientUploads,
                     (unsigned long long)passBreaks.barrier, (unsigned long long)passBreaks.target,
                     (unsigned long long)passBreaks.query, (unsigned long long)passBreaks.reopen,
                     (unsigned long long)passBreaks.foldedClears, (unsigned long long)passBreaks.flushedClears,
                     (unsigned long long)passBreaks.inPassClears, (unsigned long long)resourceSetReuses, (unsigned long long)mergedDepthOnlyDraws,
                     (unsigned long long)lostQueries, (unsigned long long)refreshNanoseconds,
                     (unsigned long long)pacedPresents, (unsigned long long)pacingResyncs, (unsigned long long)phaseSamples,
                     (long long)(lastPhaseError / 1000), (unsigned long long)mergeKinds[0],
                     (unsigned long long)mergeKinds[1], (unsigned long long)mergeKinds[2],
                     (unsigned long long)mergeKinds[3], (unsigned long long)mergeKinds[4]);
    }
};

EnginePreviewVulkan::EnginePreviewVulkan(void *window, uint32_t width, uint32_t height, uint32_t scale,
                                         const std::function<void()> &startup, MetalDisplayPrecision precision) {
    if (startup)
        startup();
    impl_ = std::make_unique<Impl>(window, width, height, scale, precision);
    if (startup)
        startup();
}
EnginePreviewVulkan::~EnginePreviewVulkan() {
    if (impl_)
        try {
            impl_->submit();
        } catch (const std::exception &e) {
            std::fprintf(stderr, "[VulkanShutdown] %s\n", e.what());
        }
}
void EnginePreviewVulkan::layoutPresentation() noexcept {
    impl_->layoutPresentation();
}
void EnginePreviewVulkan::setWindow(void *window) {
    impl_->setWindow(window);
}
bool EnginePreviewVulkan::resizeRenderTarget(uint32_t width, uint32_t height, uint32_t scale) {
    if (!width || !height || scale < 1 || scale > 3 || impl_->frameOpen)
        return false;
    try {
        impl_->submit();
        const auto usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        auto next = impl_->createImage(width, height, impl_->displayFormat(), usage);
        auto nextCalibrated = impl_->createImage(width, height, impl_->displayFormat(), usage);
        auto nextDisplay = impl_->window ? nullptr : impl_->createImage(width, height, VK_FORMAT_R8G8B8A8_UNORM, usage);
        if (scale != impl_->scale) {
            impl_->surfaces.clear();
            impl_->resolved.clear();
        }
        impl_->calibrated = nextCalibrated;
        impl_->calibrationInitialized = false;
        impl_->calibrationFrameId = 0;
        impl_->target = next;
        impl_->displayImage = nextDisplay;
        impl_->width = width;
        impl_->height = height;
        impl_->scale = scale;
        impl_->swapchainDirty = true;
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[VulkanResize] %s\n", e.what());
        return false;
    }
}
uint32_t EnginePreviewVulkan::renderWidth() const {
    return impl_->width;
}
uint32_t EnginePreviewVulkan::renderHeight() const {
    return impl_->height;
}
uint32_t EnginePreviewVulkan::renderScale() const {
    return impl_->scale;
}
void EnginePreviewVulkan::render(const std::vector<SimpleMesh> &meshes, Native::PreviewFramePart part) {
    impl_->render(meshes, part);
}
void EnginePreviewVulkan::copyToDisplay() {
    impl_->present();
}
bool EnginePreviewVulkan::frameInProgress() const {
    return impl_->frameOpen;
}
bool EnginePreviewVulkan::worldPresented() const {
    return !impl_->frameOpen && impl_->worldPresented;
}
Native::FrameIntegrityProof EnginePreviewVulkan::frameIntegrity() const noexcept {
    return {};
}
bool EnginePreviewVulkan::preloadImage(const std::shared_ptr<const ColorImage> &image) {
    try {
        impl_->image(image);
        return true;
    } catch (const std::exception &e) {
        std::fprintf(stderr, "[VulkanPreload] %s\n", e.what());
        return false;
    }
}
MetalImageInfo EnginePreviewVulkan::imageInfo(const std::shared_ptr<const ColorImage> &image) const noexcept {
    MetalImageInfo info;
    const auto found = impl_->images.find(image.get());
    if (found == impl_->images.end())
        return info;
    const auto &texture = *found->second.texture;
    info.cached = true;
    // Same numbering as Metal's BC1_RGBA (130) / BC3_RGBA (134) report: 18/20.
    info.nativeBCFormat = texture.format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK ? 18u
                          : texture.format == VK_FORMAT_BC3_UNORM_BLOCK   ? 20u : 0u;
    info.width = texture.width;
    info.height = texture.height;
    info.faces = texture.layers;
    info.mipCount = texture.levels;
    info.allocatedBytes = texture.allocatedBytes;
    return info;
}
uint64_t EnginePreviewVulkan::textureOptimizationCount() const noexcept {
    return 0;
}
MetalQueryInfo EnginePreviewVulkan::queryInfo() const noexcept {
    return impl_->queryCounters;
}
MetalAttachmentInfo EnginePreviewVulkan::attachmentInfo() const noexcept {
    return {};
}
MetalStateLookupInfo EnginePreviewVulkan::stateLookupInfo() const noexcept {
    MetalStateLookupInfo info;
    info.completedFrames = impl_->frames;
    info.frameOpen = impl_->frameOpen;
    info.encodingFrame = impl_->frames + unsigned(info.frameOpen);
    return info;
}
MetalCalibrationInfo EnginePreviewVulkan::calibrationInfo() const noexcept {
    return {false, impl_->calibrationPasses, 0, impl_->calibrationFrameId};
}
MetalAdjacentClearInfo EnginePreviewVulkan::adjacentClearInfo() const noexcept {
    return {};
}
MetalVertexConstantArenaInfo EnginePreviewVulkan::constantArenaInfo() const noexcept {
    return {};
}
MetalFragmentBankInfo EnginePreviewVulkan::fragmentBankInfo() const noexcept {
    return {};
}
MetalVertexPrefixInfo EnginePreviewVulkan::vertexPrefixInfo() const noexcept {
    return {};
}
MetalVertexPrefixInfo EnginePreviewVulkan::vertexPrefix128Info() const noexcept {
    return {};
}
MetalLogicalBloomDirtyInfo EnginePreviewVulkan::logicalBloomDirtyInfo() const noexcept {
    return {};
}
MetalNativeDisplayMrtInfo EnginePreviewVulkan::nativeDisplayMrtInfo() const noexcept {
    return {};
}
MetalDisplayFetchInfo EnginePreviewVulkan::displayFetchInfo() const noexcept {
    return {};
}
MetalOriginal10DisplayMrtInfo EnginePreviewVulkan::original10DisplayMrtInfo() const noexcept {
    return {};
}
MetalPreclearStencilInfo EnginePreviewVulkan::preclearStencilInfo() const noexcept {
    return {};
}
MetalInEncoderStencilInfo EnginePreviewVulkan::inEncoderStencilInfo() const noexcept {
    return {};
}
MetalInEncoderPartialStencilInfo EnginePreviewVulkan::inEncoderPartialStencilInfo() const noexcept {
    return {};
}
MetalDisplayPrecisionInfo EnginePreviewVulkan::displayPrecisionInfo() const noexcept {
    auto result = impl_->displayPrecisionCounters;
    result.mode = impl_->displayPrecision;
    result.targetFormat = uint32_t(impl_->target->format);
    result.calibratedFormat = uint32_t(impl_->calibrated->format);
    result.gammaPresent = bool(impl_->gamma);
    result.gammaPiecewise = impl_->gamma && impl_->gamma->piecewise;
    return result;
}
MetalPresentBlitInfo EnginePreviewVulkan::presentBlitInfo() const noexcept {
    return {};
}
MetalInactiveHelperBindInfo EnginePreviewVulkan::inactiveHelperBindInfo() const noexcept {
    return {};
}
void EnginePreviewVulkan::poisonCalibration(std::array<uint8_t, 4> color) {
    if (impl_->frameOpen || impl_->commandFrameId)
        throw std::logic_error("Cannot poison calibration during an unfinished guest frame");
    impl_->ensureCommand();
    Impl::Attachment attachment{impl_->calibrated, 0, VK_ATTACHMENT_LOAD_OP_CLEAR, {}};
    attachment.clear.color = {{float(color[0]) / 255, float(color[1]) / 255, float(color[2]) / 255,
                               float(color[3]) / 255}};
    impl_->openPass(attachment, {});
    impl_->endPass();
    impl_->submit();
    impl_->calibrationInitialized = true;
    impl_->calibrationFrameId = 0;
}
std::vector<uint8_t> EnginePreviewVulkan::readCalibrationPixels() {
    if (impl_->frameOpen || impl_->commandFrameId)
        throw std::logic_error("Cannot read calibration during an unfinished guest frame");
    if (!impl_->calibrationInitialized)
        throw std::logic_error("Calibration intermediate has not been initialized");
    return impl_->readImage(*impl_->calibrated);
}
size_t EnginePreviewVulkan::textureBudget() const {
    return Impl::imageBudget;
}
uint32_t EnginePreviewVulkan::readPixel(uint32_t x, uint32_t y) {
    if (impl_->frameOpen)
        throw std::logic_error("Cannot read an incomplete guest frame");
    if (x >= impl_->width || y >= impl_->height)
        throw std::out_of_range("Vulkan readback pixel");
    const auto pixels = readPixels();
    uint32_t pixel = 0;
    std::memcpy(&pixel, pixels.data() + (size_t(y) * impl_->width + x) * 4, 4);
    return pixel;
}
std::vector<uint8_t> EnginePreviewVulkan::readPixels() {
    if (impl_->frameOpen)
        throw std::logic_error("Cannot read an incomplete guest frame");
    impl_->submit();
    return impl_->readImage(*impl_->target);
}
void EnginePreviewVulkan::saveBmp(const std::filesystem::path &path) {
    auto pixels = readPixels();
    const auto width = impl_->width, height = impl_->height;
    std::array<uint8_t, 54> header{};
    auto put = [&](unsigned o, uint32_t v) { std::memcpy(header.data() + o, &v, 4); };
    header[0] = 'B';
    header[1] = 'M';
    put(2, uint32_t(pixels.size() + 54));
    put(10, 54);
    put(14, 40);
    put(18, width);
    put(22, uint32_t(-int32_t(height)));
    header[26] = 1;
    header[28] = 32;
    for (size_t i = 0; i < pixels.size(); i += 4)
        std::swap(pixels[i], pixels[i + 2]);
    std::ofstream out(path, std::ios::binary);
    if (!out)
        throw std::runtime_error("Cannot create Vulkan capture");
    out.write(reinterpret_cast<const char *>(header.data()), header.size());
    out.write(reinterpret_cast<const char *>(pixels.data()), pixels.size());
    if (!out)
        throw std::runtime_error("Cannot write Vulkan capture");
}
std::shared_ptr<const Native::DisplayGamma> EnginePreviewVulkan::displayGamma() const {
    return impl_->gamma;
}
void EnginePreviewVulkan::printPerformance() const {
    impl_->printPerformance();
}
MetalFrameTimings EnginePreviewVulkan::timings() const noexcept {
    return impl_->timing;
}
void EnginePreviewVulkan::takeCompletedTimings(std::vector<MetalFrameTimings> &output) {
    output.clear();
    impl_->retire(false);
    output.reserve(impl_->completionCount);
    while (impl_->completionCount) {
        output.push_back(impl_->completedTimings[impl_->completionHead]);
        impl_->completionHead = (impl_->completionHead + 1) % impl_->completedTimings.size();
        --impl_->completionCount;
    }
}
void EnginePreviewVulkan::waitForGpu() {
    // A partial frame only drains; its open command buffer stays recording.
    if (impl_->frameOpen)
        impl_->retire(true);
    else
        impl_->submit();
}
void EnginePreviewVulkan::submitToGpu() {
    if (impl_->frameOpen)
        throw std::logic_error("Cannot submit an incomplete guest frame");
    impl_->submit(false);
}
void EnginePreviewVulkan::setDiagnostics(bool enabled) {
    impl_->diagnostics = enabled;
}
void EnginePreviewVulkan::inspectNextWorldFrame() {
    impl_->inspect = true;
}
void EnginePreviewVulkan::testSpirvDirectory(const char *directory) {
    Impl renderer(nullptr, 64, 64, 1, MetalDisplayPrecision::Compatibility8);
    auto load = [](const std::string &path) {
        std::vector<uint32_t> words;
        if (std::FILE *f = std::fopen(path.c_str(), "rb")) {
            std::fseek(f, 0, SEEK_END);
            words.resize(size_t(std::ftell(f)) / 4);
            std::fseek(f, 0, SEEK_SET);
            if (std::fread(words.data(), 4, words.size(), f) != words.size())
                words.clear();
            std::fclose(f);
        }
        return words;
    };
    VkPipelineColorBlendAttachmentState blend{};
    blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                           VK_COLOR_COMPONENT_A_BIT;
    std::vector<std::string> names;
    for (const auto &entry : std::filesystem::directory_iterator(directory)) {
        const auto name = entry.path().filename().string();
        if (name.rfind("vs-", 0) == 0 && entry.path().extension() == ".spv")
            names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    for (const auto &name : names) {
        Impl::Shader vs;
        vs.world = true;
        vs.stride = sizeof(Native::WorldVertex);
        for (uint32_t location = 0; location < 15; ++location)
            vs.attributes.push_back({location, 0, VK_FORMAT_R32G32B32A32_SFLOAT, location * 16});
        const auto words = load(std::string(directory) + "/" + name);
        Impl::Shader fs;
        fs.world = true;
        const auto fsWords = load(std::string(directory) + "/fs-" + name.substr(3));
        std::string result;
        try {
            vs.module = renderer.createModule(words);
            vs.entry = "rasterMain";
            if (!fsWords.empty()) {
                fs.module = renderer.createModule(fsWords);
                fs.entry = "pixelMain";
            }
            auto made = renderer.createPipeline(vs, fsWords.empty() ? nullptr : &fs, renderer.worldLayout,
                                                VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blend, false);
            vkDestroyPipeline(renderer.device, made, nullptr);
            result = "PASS";
        } catch (const std::exception &error) {
            result = std::string("FAIL ") + error.what();
        }
        std::fprintf(stderr, "[SpirvTest] %s%s: %s\n", name.c_str(), fsWords.empty() ? "" : " (+fs)", result.c_str());
    }
    std::fprintf(stderr, "[SpirvTest] done files=%zu\n", names.size());
}
void EnginePreviewVulkan::setCacheDirectory(const std::filesystem::path &directory) {
    cacheDirectory() = directory;
}
void EnginePreviewVulkan::savePipelineCache() {
    impl_->savePipelineCache();
}
EnginePreviewVulkan::ShaderCacheState EnginePreviewVulkan::shaderCacheState() const {
    ShaderCacheState state;
    state.translations = impl_->translationCache.size();
    state.pipelinesLoaded = impl_->savedPipelineCacheBytes > 0;
    state.warm = state.translations > 0 && state.pipelinesLoaded;
    return state;
}
EnginePreviewVulkan::ShaderWarmup EnginePreviewVulkan::warmShaders() {
    const auto start = std::chrono::steady_clock::now();
    const auto translatedBefore = impl_->shaderCompiles, hitsBefore = impl_->translationHits;
    impl_->enumerateWorldShaders();
    const auto translated = std::chrono::steady_clock::now();
    impl_->warmPipelines();
    const auto done = std::chrono::steady_clock::now();
    const auto seconds = [](auto a, auto b) { return std::chrono::duration<double>(b - a).count(); };
    std::fprintf(stderr,
                 "[VulkanWarmup] programs=%llu (cached %llu) translate=%.2f s pipelines=%llu in %.2f s\n",
                 (unsigned long long)(impl_->shaderCompiles - translatedBefore),
                 (unsigned long long)(impl_->translationHits - hitsBefore), seconds(start, translated),
                 (unsigned long long)impl_->pipelineCompiles, seconds(translated, done));
    impl_->savePipelineCache();
    ShaderWarmup result;
    result.programs = uint32_t(impl_->shaderCompiles - translatedBefore);
    result.cachedPrograms = uint32_t(impl_->translationHits - hitsBefore);
    result.pipelines = uint32_t(impl_->pipelineCompiles);
    result.translateSeconds = seconds(start, translated);
    result.pipelineSeconds = seconds(translated, done);
    return result;
}
uint32_t EnginePreviewVulkan::validateShaders() {
    Impl renderer(nullptr, 64, 64, 1, MetalDisplayPrecision::Compatibility8);
    const char *dumpDir = std::getenv("DARK_VULKAN_DUMP_DIR");
    renderer.keepSpirv = dumpDir && *dumpDir;
    renderer.enumerateWorldShaders();
    std::set<uint16_t> liveMasks;
    for (const auto &[key, fragment] : renderer.fragmentShaders)
        liveMasks.insert(fragment.varyingMask);
    std::fprintf(stderr, "[VulkanShaders] unique live varying masks=%zu\n", liveMasks.size());
    // Pipelines: the driver compiles the final program here, so a shader that
    // translates cleanly can still fail. Build one world pipeline per fragment
    // permutation on the game's own target formats and probe the first failure.
    if (envFlag("DARK_VULKAN_PIPELINE_TEST", true)) {
        VkPipelineColorBlendAttachmentState opaque{};
        opaque.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                                VK_COLOR_COMPONENT_A_BIT;
        auto blended = opaque;
        blended.blendEnable = VK_TRUE;
        blended.colorBlendOp = blended.alphaBlendOp = VK_BLEND_OP_ADD;
        blended.srcColorBlendFactor = blended.srcAlphaBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        blended.dstColorBlendFactor = blended.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        auto attempt = [&](const Impl::Shader &vs, const Impl::Shader *fs, VkFormat color, VkFormat depth,
                           const VkPipelineColorBlendAttachmentState &blend) {
            try {
                auto made = renderer.createPipeline(vs, fs, renderer.worldLayout, color, depth, blend, false);
                vkDestroyPipeline(renderer.device, made, nullptr);
                return true;
            } catch (const std::exception &) {
                return false;
            }
        };
        unsigned tested = 0, failed = 0;
        bool probed = false;
        std::vector<std::string> failures;
        for (auto &[key, fragment] : renderer.fragmentShaders) {
            auto &vs = renderer.vertexShader(Native::WorldVertexOptions{}, 0, fragment.varyingMask);
            ++tested;
            if (attempt(vs, &fragment, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended))
                continue;
            ++failed;
            failures.push_back(fragment.label);
            if (probed)
                continue;
            probed = true;
            auto &plainVs = renderer.vertexShader(Native::WorldVertexOptions{}, 0);
            std::fprintf(stderr,
                         "[VulkanPipelineProbe] %s: noDepth=%d rgba8=%d opaque=%d vertexOnly=%d fullVaryings=%d "
                         "rgba8NoDepthOpaque=%d\n",
                         fragment.label.c_str(),
                         int(attempt(vs, &fragment, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_UNDEFINED, blended)),
                         int(attempt(vs, &fragment, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_D32_SFLOAT_S8_UINT, blended)),
                         int(attempt(vs, &fragment, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, opaque)),
                         int(attempt(vs, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended)),
                         int(attempt(plainVs, &fragment, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT,
                                     blended)),
                         int(attempt(vs, &fragment, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_UNDEFINED, opaque)));
        }
        std::string vertexReport;
        unsigned vertexOk = 0, vertexFail = 0, dumpedOk = 0, dumpedFail = 0;
        for (auto &[key, vertex] : renderer.vertexShaders) {
            const bool ok = attempt(vertex, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended);
            (ok ? vertexOk : vertexFail)++;
            const unsigned mask = unsigned(key[39] | (key[40] << 8));
            if (ok && vertexOk <= 24) {
                char line[64];
                std::snprintf(line, sizeof line, " %s/w%u/m%03x", vertex.label.c_str(), unsigned(key[0]), mask);
                vertexReport += line;
            }
            if (!ok && vertexFail == 1) {
                std::string attrs;
                for (const auto &d : vertex.attributes)
                    attrs += " loc" + std::to_string(d.location) + "@" + std::to_string(d.offset) + "/f" + std::to_string(d.format);
                // Variants: attributes deduplicated by location; only the first two; a 16-byte packed stride.
                auto copy = vertex;
                std::vector<VkVertexInputAttributeDescription> unique;
                for (const auto &d : vertex.attributes)
                    if (std::none_of(unique.begin(), unique.end(), [&](auto &u) { return u.location == d.location; }))
                        unique.push_back(d);
                copy.attributes = unique;
                const bool dedup = attempt(copy, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended);
                copy.attributes.clear();
                const bool none = attempt(copy, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended);
                copy.attributes = vertex.attributes;
                for (auto &d : copy.attributes) d.offset = 0;
                const bool zeroOffsets = attempt(copy, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended);
                copy.attributes = vertex.attributes;
                copy.stride = 256;
                const bool stride256 = attempt(copy, nullptr, VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT, blended);
                std::fprintf(stderr, "[VulkanVertexProbe] stride=%u attrs:%s dedup=%d none=%d zeroOffsets=%d stride256=%d\n",
                             vertex.stride, attrs.c_str(), int(dedup), int(none), int(zeroOffsets), int(stride256));
            }
            auto &dumped = ok ? dumpedOk : dumpedFail;
            if (renderer.keepSpirv && !vertex.spirv.empty() && dumped < 3) {
                const std::string name = std::string(dumpDir) + "/vs-" + (ok ? "ok-" : "fail-") +
                                         std::to_string(dumped++) + "-m" + std::to_string(mask) + ".spv";
                if (std::FILE *f = std::fopen(name.c_str(), "wb")) {
                    std::fwrite(vertex.spirv.data(), 4, vertex.spirv.size(), f);
                    std::fclose(f);
                }
            }
        }
        std::fprintf(stderr, "[VulkanVertexOnly] ok=%u fail=%u passing:%s\n", vertexOk, vertexFail, vertexReport.c_str());
        std::sort(failures.begin(), failures.end());
        std::string list;
        for (size_t i = 0; i < failures.size() && i < 60; ++i)
            list += (i ? " " : "") + failures[i];
        std::fprintf(stderr, "[VulkanPipelines] tested=%u failed=%u %s\n", tested, failed, list.c_str());
    }
    std::fprintf(stderr, "[VulkanShaders] validated fragments=%zu vertexPermutations=%zu nativeCompilations=%llu\n",
                 renderer.fragmentShaders.size(), renderer.vertexShaders.size(),
                 (unsigned long long)renderer.shaderCompiles);
    return uint32_t(renderer.shaderCompiles);
}
} // namespace DarkRecomp

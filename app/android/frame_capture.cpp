#include "frame_capture.h"
#include "renderer/engine/display_gamma.h"
#include "renderer/engine/stored_geometry.h"
#include "renderer/engine/world_mesh.h"
#include <algorithm>
#include <array>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <zlib.h>

namespace DarkRecomp {
namespace {
constexpr char magic[8] = {'D', 'K', 'F', 'R', 'A', 'M', 'E', '1'};
constexpr uint64_t maximumBlock = 256ull * 1024 * 1024;

struct File {
    gzFile handle;
    File(const std::filesystem::path &path, const char *mode) : handle(gzopen(path.c_str(), mode)) {
        if (!handle)
            throw std::runtime_error("Cannot open frame capture " + path.string());
        gzbuffer(handle, 256 * 1024);
    }
    ~File() {
        if (handle)
            gzclose(handle);
    }
    File(const File &) = delete;
    File &operator=(const File &) = delete;
};

// One description of the format serves both directions: Archive::raw copies
// from memory to the file or back.
template <bool Loading> struct Archive {
    File file;
    // Shared objects are written once, at first use, and named by number.
    std::unordered_map<const void *, uint32_t> known;
    std::vector<std::shared_ptr<const void>> objects;

    explicit Archive(const std::filesystem::path &path) : file(path, Loading ? "rb" : "wb1") {}

    void raw(void *data, uint64_t size) {
        auto *bytes = static_cast<uint8_t *>(data);
        while (size) {
            const auto count = unsigned(std::min<uint64_t>(size, 16u * 1024 * 1024));
            const int done = Loading ? gzread(file.handle, bytes, count) : gzwrite(file.handle, bytes, count);
            if (done != int(count))
                throw std::runtime_error(Loading ? "Frame capture is truncated" : "Cannot write frame capture");
            bytes += count;
            size -= count;
        }
    }
    template <class T> void pod(T &value) {
        static_assert(std::is_trivially_copyable_v<T> && !std::is_pointer_v<T>);
        raw(&value, sizeof(value));
    }
    uint64_t count(uint64_t value, uint64_t elementSize) {
        pod(value);
        if (value > maximumBlock / elementSize)
            throw std::runtime_error("Frame capture block is too large");
        return value;
    }
    template <class T> void block(std::vector<T> &values) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto size = count(values.size(), sizeof(T));
        if constexpr (Loading)
            values.resize(size);
        raw(values.data(), size * sizeof(T));
    }
    void blocks(std::vector<std::vector<uint8_t>> &values) {
        const auto size = count(values.size(), sizeof(std::vector<uint8_t>));
        if constexpr (Loading)
            values.resize(size);
        for (auto &value : values)
            block(value);
    }
    void text(std::string &value) {
        const auto size = count(value.size(), 1);
        if constexpr (Loading)
            value.resize(size);
        raw(value.data(), size);
    }
    // Saving never modifies the object; the shared description needs non-const.
    template <class T, class Describe> void shared(std::shared_ptr<T> &pointer, Describe describe) {
        using Object = std::remove_const_t<T>;
        uint32_t id = 0;
        bool added = false;
        if constexpr (!Loading)
            if (pointer) {
                const auto found = known.try_emplace(pointer.get(), uint32_t(known.size() + 1));
                id = found.first->second;
                added = found.second;
            }
        pod(id);
        if constexpr (Loading) {
            if (!id) {
                pointer = nullptr;
                return;
            }
            if (id > objects.size() + 1)
                throw std::runtime_error("Frame capture names an unknown object");
            added = id == objects.size() + 1;
            if (!added) {
                pointer = std::static_pointer_cast<T>(std::const_pointer_cast<void>(objects[id - 1]));
                return;
            }
            auto made = std::make_shared<Object>();
            objects.push_back(made); // Before its content, which may add more.
            describe(*made);
            pointer = made;
        } else if (added)
            describe(const_cast<Object &>(*pointer));
    }
};

template <class A> void describe(A &a, Native::StoredGeometry &g) {
    a.pod(g.address);
    a.pod(g.id);
    a.pod(g.vertexCount);
    a.pod(g.stride);
    a.pod(g.conversionMask);
    a.pod(g.maximumIndex);
    a.pod(g.formats);
    a.pod(g.conversionConstants);
    a.pod(g.resource);
    a.block(g.vertices);
    a.block(g.indices);
}
template <class A> void describe(A &a, OriginalBCTexture &t) {
    a.pod(t.format);
    a.pod(t.width);
    a.pod(t.height);
    a.pod(t.faces);
    a.pod(t.firstMip);
    a.blocks(t.levels);
}
template <class A> void describe(A &a, ColorImage &i) {
    a.pod(i.width);
    a.pod(i.height);
    a.pod(i.faces);
    a.pod(i.sourceCodec);
    a.pod(i.generatedSubtitleFont);
    a.pod(i.promptOrigin);
    a.pod(i.authoredMips);
    a.pod(i.firstMip);
    a.block(i.pixels);
    a.blocks(i.mips);
    a.shared(i.originalBC.value, [&](OriginalBCTexture &t) { describe(a, t); });
}
template <class A> void describe(A &a, Native::WorldDraw &d) {
    a.pod(d.targets);
    a.pod(d.surfaceBindings);
    const auto geometry = [&](Native::StoredGeometry &g) { describe(a, g); };
    a.shared(d.geometry.vertices, geometry);
    a.shared(d.geometry.indices, geometry);
    a.pod(d.geometry.firstIndex);
    a.pod(d.geometry.indexCount);
    a.pod(d.options);
    a.pod(d.constants);
    a.pod(d.attributes);
    a.pod(d.viewport);
    a.pod(d.material);
    a.text(d.fragmentName);
    a.pod(d.fragmentFlags);
    a.pod(d.depthRange);
    a.pod(d.clipPlanes);
    a.pod(d.fragmentConstants);
    a.pod(d.textureIds);
    a.pod(d.textureMask);
    a.pod(d.capturedUnsupportedSamplerMask);
    a.pod(d.textureObjects);
    a.pod(d.samplers);
    for (auto &texture : d.textures)
        a.shared(texture, [&](ColorImage &i) { describe(a, i); });
    a.pod(d.promptContext);
    a.pod(d.subtitle);
}
template <class A, bool Loading> void describe(A &a, SimpleMesh &m, std::bool_constant<Loading>) {
    const auto plain = [&](auto &object) { a.pod(object); };
    a.shared(m.displayGamma, plain);
    a.shared(m.worldQuery, [](Native::WorldQuery &query) {
        if constexpr (Loading)
            query.result = std::make_shared<Native::WorldQueryResult>();
    });
    a.pod(m.worldQueryBegin);
    a.shared(m.world, [&](Native::WorldDraw &d) { describe(a, d); });
    a.shared(m.worldClear, plain);
    a.shared(m.worldResolve, plain);
    a.shared(m.worldPresent, plain);
    a.block(m.vertices);
    a.block(m.indices);
    a.pod(m.projection);
    a.shared(m.texture, [&](AlphaImage &i) {
        a.pod(i.width);
        a.pod(i.height);
        a.block(i.pixels);
    });
    a.shared(m.video, [&](VideoFrame &v) {
        a.pod(v.width);
        a.pod(v.height);
        a.block(v.luma);
        a.block(v.chroma);
        a.pod(v.timestampSeconds);
    });
    a.shared(m.colorTexture, [&](ColorImage &i) { describe(a, i); });
    a.pod(m.textureId);
    a.pod(m.opaque);
    a.pod(m.promptContext);
    a.pod(m.subtitle);
}
// Any change to these structures makes an old file unreadable: say so.
std::array<uint32_t, 8> layout() {
    return {sizeof(Native::WorldDraw), sizeof(Native::WorldVertexConstants), sizeof(Native::WorldVertexOptions),
            sizeof(Native::WorldResolve), sizeof(Native::WorldClear), sizeof(Native::WorldTexture),
            sizeof(Native::WorldSampler), sizeof(SimpleMesh)};
}
template <bool Loading> void transfer(const std::filesystem::path &path, std::vector<CapturedFrame> &frames) {
    Archive<Loading> a(path);
    auto name = std::to_array(magic);
    a.pod(name);
    auto sizes = layout();
    a.pod(sizes);
    if (Loading && (name != std::to_array(magic) || sizes != layout()))
        throw std::runtime_error("Frame capture was made by a different build");
    const auto total = a.count(frames.size(), sizeof(CapturedFrame));
    if (Loading)
        frames.resize(total);
    for (auto &frame : frames) {
        const auto commands = a.count(frame.size(), sizeof(SimpleMesh));
        if (Loading)
            frame.resize(commands);
        for (auto &mesh : frame)
            describe(a, mesh, std::bool_constant<Loading>{});
    }
    if (!Loading) {
        // Closing flushes the last block; a full disk shows up only here.
        const int result = gzclose(std::exchange(a.file.handle, nullptr));
        if (result != Z_OK)
            throw std::runtime_error("Cannot finish frame capture");
    }
}
} // namespace

void saveFrames(const std::filesystem::path &path, const std::vector<CapturedFrame> &frames) {
    transfer<false>(path, const_cast<std::vector<CapturedFrame> &>(frames));
}
std::vector<CapturedFrame> loadFrames(const std::filesystem::path &path) {
    std::vector<CapturedFrame> frames;
    transfer<true>(path, frames);
    return frames;
}
}

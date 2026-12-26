#include "shinkou/render/TextureStreaming.h"
#include "shinkou/jobs/JobSystem.h"
#include "shinkou/render/Renderer.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <unordered_map>

namespace shinkou::render {
namespace {
using Byte = std::uint8_t;
using Format = TextureFormat;
using Size = std::uint64_t;

void require(bool ok, const char *message) {
    if (!ok) throw std::runtime_error(message);
}

unsigned u32(const Byte *p) noexcept {
    return unsigned(p[0]) | unsigned(p[1]) << 8 | unsigned(p[2]) << 16 | unsigned(p[3]) << 24;
}

Size u64(const Byte *p) noexcept { return u32(p) | (Size(u32(p + 4)) << 32); }

constexpr unsigned tag(const char *p) {
    return unsigned(p[0]) | unsigned(p[1]) << 8 | unsigned(p[2]) << 16 | unsigned(p[3]) << 24;
}

struct BlockCode {
    unsigned dxgi, vk;
    Format format;
    bool srgb{};
};

constexpr BlockCode codes[] = {
    {71, 133, Format::BC1RGBAUnorm}, {72, 134, Format::BC1RGBASrgb, true},
    {74, 135, Format::BC2RGBAUnorm}, {75, 136, Format::BC2RGBASrgb, true},
    {77, 137, Format::BC3RGBAUnorm}, {78, 138, Format::BC3RGBASrgb, true},
    {80, 139, Format::BC4RUnorm},    {81, 140, Format::BC4RSnorm},
    {83, 141, Format::BC5RGUnorm},   {84, 142, Format::BC5RGSnorm},
    {95, 143, Format::BC6HUFloat},   {96, 144, Format::BC6HSFloat},
    {98, 145, Format::BC7RGBAUnorm}, {99, 146, Format::BC7RGBASrgb, true}
};

unsigned dds_code(unsigned fourCC) {
    switch (fourCC) {
    case tag("DXT1"): return 71;
    case tag("DXT3"): return 74;
    case tag("DXT5"): return 77;
    case tag("ATI1"): case tag("BC4U"): return 80;
    case tag("BC4S"): return 81;
    case tag("ATI2"): case tag("BC5U"): return 83;
    case tag("BC5S"): return 84;
    default: throw std::runtime_error("unsupported DDS FourCC");
    }
}

Size file_size(std::ifstream &in) {
    require(bool(in), "cannot open compressed texture");
    const auto end = in.tellg();
    require(end >= 0, "cannot determine compressed texture size");
    return Size(end);
}

void read_at(std::ifstream &in, Size offset, Byte *out, std::size_t len) {
    require(len <= std::size_t(std::numeric_limits<std::streamsize>::max()),
            "texture read exceeds stream limits");
    if (in.tellg() != std::streampos(std::streamoff(offset)))
        in.seekg(std::streamoff(offset));
    require(bool(in.read(reinterpret_cast<char *>(out), std::streamsize(len))),
            "truncated compressed texture");
}

unsigned extent(unsigned value, unsigned level) noexcept {
    return std::max(1u, value >> level);
}

bool portable_top(const TextureDesc &t, unsigned mip) noexcept {
    // Direct3D BC top levels have to start on whole blocks.
    return mip == 0 || (extent(t.width, mip) % 4 == 0 && extent(t.height, mip) % 4 == 0);
}
} // namespace

TextureMipSource::TextureMipSource(const std::filesystem::path &path) : path_(path) {
    std::ifstream in(path_, std::ios::binary | std::ios::ate);
    fileBytes_ = file_size(in);
    std::array<Byte, 148> header{};
    auto *h = header.data();
    read_at(in, 0, h, 80);
    const bool dds = u32(h) == tag("DDS ");
    unsigned code = 0;
    Size start = 0;
    if (dds) {
        read_at(in, 80, h + 80, 48);
        require(u32(h + 4) == 124 && u32(h + 76) == 32 && (u32(h + 80) & 4),
                "invalid DDS header or non-FourCC texture");
        require(u32(h + 24) <= 1 && !(u32(h + 112) & 0x20fe00u),
                "DDS cube and volume textures are unsupported");
        desc_.width = u32(h + 16);
        desc_.height = u32(h + 12);
        desc_.mipLevels = std::max(1u, u32(h + 28));
        const auto fourCC = u32(h + 84);
        if (fourCC == tag("DX10")) {
            read_at(in, 128, h + 128, 20);
            require(u32(h + 132) == 3 && !(u32(h + 136) & 4),
                    "DDS DX10 requires a 2D image or array");
            code = u32(h + 128);
            desc_.layers = u32(h + 140);
            start = 148;
        } else {
            code = dds_code(fourCC);
            start = 128;
        }
    } else {
        constexpr Byte magic[]{0xab, 'K','T','X',' ','2','0',0xbb,13,10,26,10};
        require(std::equal(std::begin(magic), std::end(magic), h), "expected DDS or KTX2 image");
        require(u32(h + 16) == 1 && !u32(h + 28) && u32(h + 36) == 1,
                "KTX2 requires a block-compressed 2D image or array");
        require(!u32(h + 44) && !u64(h + 64) && !u64(h + 72),
                "supercompressed KTX2 requires offline transcoding");
        code = u32(h + 12);
        // The BC1 RGB/RGBA variants use the same block layout.
        if (code == 131 || code == 132) code += 2;
        desc_.width = u32(h + 20);
        desc_.height = u32(h + 24);
        desc_.layers = std::max(1u, u32(h + 32));
        desc_.mipLevels = u32(h + 40);
        require(desc_.mipLevels != 0, "KTX2 BC needs explicit mip levels");
        start = 80 + Size(24) * desc_.mipLevels;
        for (unsigned offset : {48u, 56u}) {
            const Size pos = u32(h + offset), len = u32(h + offset + 4);
            if (pos || len) {
                require(len && !(pos % 4) && pos >= start && pos <= fileBytes_ &&
                        len <= fileBytes_ - pos, "invalid KTX2 metadata range");
                start = pos + len;
            }
        }
    }
    for (const auto &entry : codes) {
        if ((dds ? entry.dxgi : entry.vk) != code) continue;
        desc_.formatKind = entry.format;
        desc_.format = texture_format_name(entry.format);
        desc_.hdr = texture_format_is_hdr(entry.format);
        desc_.colorSpace = entry.srgb ? "srgb" : "linear";
        break;
    }
    require(desc_.formatKind != Format::Unknown, "expected a native BC1-BC7 texture format");
    if (desc_.layers > 1) desc_.dimension = TextureDimension::Texture2DArray;
    require(bool(validate_texture_desc(desc_, TextureCapabilities::common())),
            "invalid BC texture extent, array size or mip count");
    const Size block = texture_format_block_bytes(desc_.formatKind);
    Size stride = 0;
    for (unsigned mip = 0; mip < desc_.mipLevels; ++mip) {
        const auto row = block * ((extent(desc_.width, mip) + 3) / 4);
        const auto layer = row * ((extent(desc_.height, mip) + 3) / 4);
        Level level{start + stride, layer, std::size_t(row), std::size_t(layer)};
        if (dds) {
            stride += layer;
        } else {
            Byte record[24];
            read_at(in, 80 + 24 * mip, record, sizeof(record));
            level.offset = u64(record);
            const auto len = u64(record + 8);
            require(len == layer * desc_.layers && u64(record + 16) == len &&
                    level.offset >= start && !(level.offset % block) &&
                    level.offset <= fileBytes_ && len <= fileBytes_ - level.offset,
                    "invalid KTX2 mip offset, alignment or block count");
            for (const auto &other : levels_)
                require(level.offset + len <= other.offset ||
                        other.offset + Size(other.layerBytes) * desc_.layers <= level.offset,
                        "overlapping KTX2 mip levels");
        }
        levels_.push_back(level);
    }
    if (dds) {
        require(start <= fileBytes_ && stride <= (fileBytes_ - start) / desc_.layers,
                "truncated DDS mip chain");
        for (auto &level : levels_) level.stride = stride;
    }
}

std::size_t TextureMipSource::bytes(unsigned first, unsigned end) const {
    if (!end) end = desc_.mipLevels;
    require(first < end && end <= desc_.mipLevels, "invalid texture mip range");
    Size total = 0;
    for (auto i = first; i < end; ++i) total += Size(levels_[i].layerBytes) * desc_.layers;
    require(total <= std::numeric_limits<std::size_t>::max(), "texture mip byte count overflow");
    return std::size_t(total);
}

TextureDesc TextureMipSource::read(unsigned first, unsigned end, std::size_t limit) const {
    require(bytes(first, end) <= limit, "texture mip range exceeds the read budget");
    std::ifstream in(path_, std::ios::binary | std::ios::ate);
    require(file_size(in) == fileBytes_, "texture file size changed during streaming");
    if (!end) end = desc_.mipLevels;
    auto result = desc_;
    result.width = extent(desc_.width, first);
    result.height = extent(desc_.height, first);
    result.mipLevels = end - first;
    result.initialSubresources.reserve(std::size_t(result.mipLevels) * desc_.layers);
    for (unsigned layer = 0; layer < desc_.layers; ++layer) {
        for (unsigned i = first; i < end; ++i) {
            const auto &level = levels_[i];
            auto &s = result.initialSubresources.emplace_back();
            s.layer = layer;
            s.mipLevel = i - first;
            s.width = extent(desc_.width, i);
            s.height = extent(desc_.height, i);
            s.rowPitch = level.rowBytes;
            s.data.resize(level.layerBytes);
            read_at(in, level.offset + layer * level.stride, s.data.data(), s.data.size());
        }
    }
    return result;
}

struct TextureStreamer::Impl {
    struct Load {
        jobs::Counter done;
        TextureDesc data;
        unsigned first{};
        std::size_t bytes{};
        bool failed{};
    };
    struct Image {
        ResourceHandle handle;
        TextureMipSource source;
        float distance;
        float nearest{std::numeric_limits<float>::infinity()};
        float priority{std::numeric_limits<float>::infinity()};
        unsigned current{}, coarse{}, requested{}, target{}, age{};
        std::uint64_t retryAt{};
        std::unique_ptr<Load> load;
        Image(TextureMipSource input, float threshold)
            : source(std::move(input)), distance(threshold) {
            coarse = source.metadata().mipLevels - 1;
            while (!portable_top(source.metadata(), coarse)) --coarse;
            requested = target = current = coarse;
        }
    };
    Renderer &renderer;
    jobs::JobSystem &jobs;
    TextureStreamBudget budget;
    TextureStreamStats stats;
    std::size_t tailBytes{};
    std::unordered_map<unsigned, std::unique_ptr<Image>> images;
    std::vector<Image *> order;
    std::string error;
    std::uint64_t frame{};

    Impl(Renderer &r, jobs::JobSystem &j, TextureStreamBudget settings)
        : renderer(r), jobs(j), budget(settings) {
        require(budget.residentBytes && budget.uploadBytesPerFrame && budget.maxInFlight &&
                budget.maxPublishes, "texture budgets must be nonzero");
    }

    void plan() {
        order.clear();
        auto left = budget.residentBytes - tailBytes;
        for (auto &[id, value] : images) {
            auto &im = *value;
            // Most registered textures in an open world can be outside the
            // current view. Keep dormant coarse tails out of the sort.
            if (!im.load && im.requested == im.coarse && im.current == im.coarse &&
                !std::isfinite(im.nearest))
                continue;
            const float ratio = im.nearest / im.distance;
            im.nearest = std::numeric_limits<float>::infinity();
            unsigned level = im.coarse;
            if (std::isfinite(ratio))
                level = std::min(level, unsigned(std::log2(std::max(1.f, ratio))));
            // Only delay downgrades. Approaching the surface is latency sensitive.
            if (level <= im.requested || im.age >= budget.holdFrames) {
                im.age = 0;
                im.priority = ratio;
                im.requested = level;
            } else {
                ++im.age;
            }
            if (im.load || im.requested != im.coarse || im.current != im.coarse)
                order.push_back(&im);
        }
        std::sort(order.begin(), order.end(), [](auto a, auto b) {
            if (a->priority != b->priority) return a->priority < b->priority;
            return a->handle.id < b->handle.id;
        });
        for (auto *im : order) {
            const auto tail = im->source.bytes(im->coarse);
            im->target = im->requested;
            while (im->target < im->coarse &&
                   (!portable_top(im->source.metadata(), im->target) ||
                    im->source.bytes(im->target) > budget.uploadBytesPerFrame ||
                    im->source.bytes(im->target) - tail > left))
                ++im->target;
            left -= im->source.bytes(im->target) - tail;
        }
    }

    void drop(Image &im) {
        stats.pendingBytes -= im.load->bytes;
        --stats.inFlight;
        if (!im.load->failed) stats.bytesRead += im.load->bytes;
        im.load.reset();
    }

    void fail(Image &im, const std::string &reason) {
        im.retryAt = frame + budget.retryFrames + 1;
        error = reason;
        ++stats.failures;
    }

    void start(Image &im) {
        const auto bytes = im.source.bytes(im.target, im.current);
        if (stats.inFlight >= budget.maxInFlight || bytes > budget.residentBytes - stats.pendingBytes)
            return;
        auto work = std::make_unique<Load>();
        work->first = im.target;
        work->bytes = bytes;
        jobs.submit([source = &im.source, end = im.current, job = work.get()] {
            try {
                job->data = source->read(job->first, end, job->bytes);
            } catch (...) {
                job->failed = true;
            }
        }, &work->done);
        im.load = std::move(work);
        ++stats.inFlight;
        stats.pendingBytes += bytes;
    }

    // Keep the old image and its recovery copy usable until the replacement
    // has been uploaded successfully. Only newly exposed levels came from disk.
    bool publish(Image &im) {
        const auto *desc = renderer.resource_description(im.handle);
        const auto *old = desc ? std::get_if<TextureDesc>(desc) : nullptr;
        if (!old || old->mipLevels != im.source.metadata().mipLevels - im.current) {
            fail(im, "streamed image was destroyed or changed externally");
            return false;
        }
        auto next = im.source.metadata();
        next.width = extent(next.width, im.target);
        next.height = extent(next.height, im.target);
        next.mipLevels -= im.target;
        next.initialSubresources.reserve(std::size_t(next.layers) * next.mipLevels);
        if (im.load)
            for (auto &s : im.load->data.initialSubresources)
                next.initialSubresources.push_back(std::move(s));
        for (const auto &s : old->initialSubresources) {
            const auto level = im.current + s.mipLevel;
            if (level < im.target) continue;
            next.initialSubresources.push_back(s);
            next.initialSubresources.back().mipLevel = level - im.target;
        }
        if (!renderer.replace_texture_mips(im.handle, std::move(next))) {
            fail(im, renderer.last_error());
            return false;
        }
        stats.residentBytes -= im.source.bytes(im.current);
        im.current = im.target;
        stats.residentBytes += im.source.bytes(im.current);
        ++stats.published;
        return true;
    }

    void tick() {
        ++frame;
        stats.uploadedThisFrame = 0;
        plan();
        for (auto *im : order) {
            if (!im->load || !im->load->done.done()) continue;
            if (im->load->first != im->target) {
                ++stats.discarded;
                drop(*im);
            } else if (im->load->failed) {
                fail(*im, "cannot read requested texture levels");
                drop(*im);
            }
        }
        // Downgrade first so near objects can use the released bytes this frame.
        unsigned remaining = budget.maxPublishes;
        for (bool upgrade : {false, true}) {
            for (auto *im : order) {
                if (im->current == im->target || im->retryAt > frame ||
                    (im->target < im->current) != upgrade ||
                    (im->load && !im->load->done.done()))
                    continue;
                if (upgrade && !im->load) {
                    start(*im);
                    continue;
                }
                if (im->load && (im->load->first != im->target || im->load->failed))
                    continue; // May have completed since the collection loop.
                const auto size = im->source.bytes(im->target);
                const auto other = stats.residentBytes - im->source.bytes(im->current);
                if (!remaining || size > budget.uploadBytesPerFrame - stats.uploadedThisFrame ||
                    size > budget.residentBytes - other)
                    continue;
                --remaining;
                stats.uploadedThisFrame += size;
                publish(*im);
                if (im->load) drop(*im);
            }
        }
    }
};

TextureStreamer::TextureStreamer(Renderer &renderer, jobs::JobSystem &jobs, TextureStreamBudget budget)
    : impl_(std::make_unique<Impl>(renderer, jobs, budget)) {}

TextureStreamer::~TextureStreamer() { wait(); }

ResourceHandle TextureStreamer::add(const std::filesystem::path &path, float distance) {
    require(distance > 0 && std::isfinite(distance), "invalid full resolution distance");
    auto image = std::make_unique<Impl::Image>(TextureMipSource(path), distance);
    auto &state = *impl_;
    const auto size = image->source.bytes(image->coarse);
    require(size <= state.budget.residentBytes - state.stats.residentBytes &&
            size <= state.budget.uploadBytesPerFrame, "texture mip tail exceeds budget");
    const auto handle = state.renderer.create_texture(image->source.read(image->coarse, 0, size));
    if (!handle) throw std::runtime_error(state.renderer.last_error());
    image->handle = handle;
    try {
        state.images.emplace(handle.id, std::move(image));
    } catch (...) {
        state.renderer.destroy_resource(handle);
        throw;
    }
    state.stats.residentBytes += size;
    state.tailBytes += size;
    state.stats.bytesRead += size;
    return handle;
}

bool TextureStreamer::request(ResourceHandle handle, float distance) noexcept {
    auto it = impl_->images.find(handle.id);
    if (it == impl_->images.end() || handle.kind != ResourceKind::Texture2D ||
        !std::isfinite(distance) || distance < 0)
        return false;
    it->second->nearest = std::min(it->second->nearest, distance);
    return true;
}

void TextureStreamer::update() { impl_->tick(); }

void TextureStreamer::wait() {
    for (auto &[id, im] : impl_->images)
        if (im->load) impl_->jobs.wait_for_workers(im->load->done);
}

bool TextureStreamer::untrack(ResourceHandle handle) {
    auto it = impl_->images.find(handle.id);
    if (it == impl_->images.end() || handle.kind != ResourceKind::Texture2D) return false;
    auto &im = *it->second;
    if (im.load) {
        impl_->jobs.wait_for_workers(im.load->done);
        impl_->drop(im);
    }
    impl_->stats.residentBytes -= im.source.bytes(im.current);
    impl_->tailBytes -= im.source.bytes(im.coarse);
    impl_->images.erase(it);
    return true;
}

const TextureStreamStats &TextureStreamer::stats() const noexcept { return impl_->stats; }
const std::string &TextureStreamer::last_error() const noexcept { return impl_->error; }
} // namespace shinkou::render

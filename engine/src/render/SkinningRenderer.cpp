#include "shinkou/render/SkinningRenderer.h"
#include "BuiltinShaderSources.h"
#include "shinkou/render/Renderer.h"
#include "shinkou/render/SkinDeformation.h"
#include <cstring>
#include <fstream>
#include <limits>

namespace shinkou::render {
namespace {
struct PackedVertex {
    PbrMeshVertex rest;
    std::uint32_t joints[4]; // low half: influences 0..3, high half: 4..7
    float weights[8];
};
static_assert(sizeof(PbrMeshVertex) == 32 && offsetof(PbrMeshVertex, uv) == 12 &&
              offsetof(PbrMeshVertex, normal) == 20);
static_assert(sizeof(PackedVertex) == 80 && offsetof(PackedVertex, weights) == 48);

const BufferDesc *buffer(const Renderer &renderer, ResourceHandle handle) {
    const auto *resource = renderer.resource_description(handle);
    return resource ? std::get_if<BufferDesc>(resource) : nullptr;
}

ResourceHandle pack_mesh(Renderer &renderer, ResourceHandle source,
                         const animation::SkinBinding &binding) {
    const auto *vertices = buffer(renderer, source);
    if (!vertices)
        return {};
    BufferDesc desc;
    desc.structuredBuffer = true;
    desc.stride = sizeof(PackedVertex);
    desc.size = desc.stride * binding.vertex_count();
    desc.initialData.resize(desc.size);
    for (std::size_t i = 0; i < binding.vertex_count(); ++i) {
        PackedVertex value{};
        std::memcpy(&value.rest, vertices->initialData.data() + i * sizeof(value.rest),
                    sizeof(value.rest));
        const auto &weights = binding.weights()[i];
        for (unsigned j = 0; j < weights.count; ++j) {
            value.joints[j % 4] |= std::uint32_t(weights.joints[j]) << (j < 4 ? 0 : 16);
            value.weights[j] = weights.weights[j];
        }
        std::memcpy(desc.initialData.data() + i * sizeof(value), &value, sizeof(value));
    }
    return renderer.create_buffer(desc);
}
} // namespace

bool SkinningRenderer::fail(std::string message) {
    error_ = std::move(message);
    return false;
}

bool SkinningRenderer::ensure_compute(Renderer &renderer) {
    if (pipeline_)
        return true;
    ShaderDesc shader;
    shader.name = "builtin_SKIN_DEFORM";
    shader.stage = ShaderStage::Compute;
    shader.profile = "cs_5_0";
    if (renderer.capabilities().api == BackendApi::Vulkan) {
        std::ifstream stream(std::string(SHINKOU_BUILTIN_SHADER_OUTPUT_DIR) + "/SKIN_DEFORM.spv",
                             std::ios::binary);
        shader.bytecode.assign(std::istreambuf_iterator<char>(stream), {});
        if (shader.bytecode.empty())
            return fail("SKIN_DEFORM.spv is unavailable");
        shader.sourceKind = ShaderSourceKind::SpirV;
    } else {
        if (renderer.capabilities().api == BackendApi::DirectX11)
            shader.source = "#define SHINKOU_DX11_RAW_VERTEX 1\n";
        shader.source += detail::skinSource;
    }
    shader_ = renderer.acquire_shader(shader);
    if (!shader_)
        return fail(renderer.last_error());
    PipelineDesc pipeline;
    pipeline.name = "skin_deformation";
    pipeline.computeShader = shader_.id;
    pipeline.depthTest = pipeline.depthWrite = false;
    pipeline.depthFormat = "none";
    pipeline_ = renderer.acquire_pipeline(pipeline);
    if (pipeline_)
        return true;
    error_ = renderer.last_error();
    renderer.release_resource(shader_);
    shader_ = {};
    return false;
}

void SkinningRenderer::destroy(Renderer &renderer, Instance &instance) {
    for (auto handle : {instance.outputs[1], instance.outputs[0], instance.paletteBuffer})
        if (handle)
            renderer.destroy_resource(handle);
    // The immutable packed stream may be shared by several actors.
    if (instance.stream) {
        auto source = streams_.find(instance.source.id);
        auto stream = source->second.find(instance.binding.get());
        instance.packed = {};
        instance.stream = nullptr;
        if (!--stream->second.references) {
            if (stream->second.handle)
                renderer.destroy_resource(stream->second.handle);
            source->second.erase(stream);
            if (source->second.empty())
                streams_.erase(source);
        }
    }
}

void SkinningRenderer::build_bounds(SharedStream &stream, const BufferDesc &source,
                                    const animation::SkinBinding &binding) {
    auto &boxes = stream.bounds;
    boxes.resize(binding.joint_count() + 1);
    for (std::size_t i = 0; i < binding.vertex_count(); ++i) {
        math::Vec3 p;
        std::memcpy(&p, source.initialData.data() + i * sizeof(PbrMeshVertex), sizeof(p));
        if (!math::IsFinite(p.x) || !math::IsFinite(p.y) || !math::IsFinite(p.z)) {
            boxes.clear(); // No reliable bound. Keep the mesh visible.
            return;
        }
        const auto &w = binding.weights()[i];
        for (unsigned k = 0; k < (w.count ? w.count : 1u); ++k) {
            auto &joint = w.count ? boxes[w.joints[k]] : boxes.back();
            if (!joint.used) {
                joint.box = {p, p};
                joint.used = true;
                continue;
            }
            for (int axis = 0; axis < 3; ++axis) {
                joint.box.min[axis] = std::min(joint.box.min[axis], p[axis]);
                joint.box.max[axis] = std::max(joint.box.max[axis], p[axis]);
            }
        }
    }
}

void SkinningRenderer::update_bounds(Instance &state) {
    // With finite nonnegative normalized weights every blended point lies in the
    // convex hull of its joint images. Union their axis intervals in model space.
    state.radius = 0;
    const auto &boxes = state.stream->bounds;
    if (boxes.empty())
        return;
    double lo[3]{}, hi[3]{};
    bool first = true;
    for (std::size_t i = 0; i < boxes.size(); ++i) {
        if (!boxes[i].used)
            continue;
        const auto &box = boxes[i].box;
        for (int axis = 0; axis < 3; ++axis) {
            double lower = box.min[axis], upper = box.max[axis];
            if (i < state.palette.size()) {
                const auto &row = state.palette[i].rows[axis];
                lower = upper = row.w;
                double magnitude = std::abs(lower);
                for (int k = 0; k < 3; ++k) {
                    const double a = double(row[k]) * box.min[k];
                    const double b = double(row[k]) * box.max[k];
                    lower += std::min(a, b);
                    upper += std::max(a, b);
                    magnitude += std::max(std::abs(a), std::abs(b));
                }
                // Cover float palette blending (up to eight terms), dot products
                // and cancellation even when the origin is far from the mesh.
                const double padding = 32 * std::numeric_limits<float>::epsilon() * magnitude;
                lower -= padding;
                upper += padding;
            }
            lo[axis] = first ? lower : std::min(lo[axis], lower);
            hi[axis] = first ? upper : std::max(hi[axis], upper);
        }
        first = false;
    }
    double squared = 0;
    for (int axis = 0; axis < 3; ++axis) {
        constexpr double limit = (std::numeric_limits<float>::max)();
        if (lo[axis] < -limit || hi[axis] > limit)
            return;
        state.center[axis] = static_cast<float>((lo[axis] + hi[axis]) * .5);
        const auto extent = std::max(hi[axis] - state.center[axis], state.center[axis] - lo[axis]);
        squared += extent * extent;
    }
    const double radius = std::sqrt(squared);
    if (radius > 0 && radius < (std::numeric_limits<float>::max)())
        state.radius = std::nextafter(static_cast<float>(radius), (std::numeric_limits<float>::max)());
}

bool SkinningRenderer::bind(Renderer &renderer, Entity mesh, ResourceHandle source,
                            std::shared_ptr<const animation::SkinBinding> binding,
                            SkinningMode mode, const animation::Pose *initialPose) {
    error_.clear();
    if (pending_)
        return fail("complete the pending skinning frame before binding");
    const auto *vertices = buffer(renderer, source);
    if (!mesh || !binding || !binding->joint_count() || !binding->vertex_count() || !vertices ||
        !vertices->vertexBuffer || !vertices->retainCpuCopy ||
        vertices->stride != sizeof(PbrMeshVertex) || vertices->size % sizeof(PbrMeshVertex) ||
        vertices->size / sizeof(PbrMeshVertex) != binding->vertex_count() ||
        vertices->initialData.size() != vertices->size)
        return fail(
            "skinning requires a retained PBR vertex buffer and one weight record per vertex");
    const auto bytes = vertices->size;
    const auto count = binding->vertex_count();
    const auto caps = renderer.capabilities();
    const bool supported = !requireCpuVertices_ && caps.supportsComputeSkinning &&
                           count <= (128u << 20) / sizeof(PackedVertex) && count <= 65535u * 64u;
    if (mode == SkinningMode::Compute && !supported)
        return fail("compute skinning unavailable for this device, mesh size or ray lighting mode");
    Instance next;
    next.binding = std::move(binding);
    next.source = source;
    next.generation = renderer.device_generation();
    next.palette.resize(next.binding->joint_count());
    next.scratch.resize(next.palette.size());
    if (initialPose && !update_palette(next, *initialPose))
        return false;
    const auto allocate = [&](bool compute) {
        if (compute && !ensure_compute(renderer))
            return false;
        auto &stream = streams_[source.id][next.binding.get()];
        if (!stream.references)
            build_bounds(stream, *buffer(renderer, source), *next.binding);
        ++stream.references;
        next.stream = &stream;
        if (compute) {
            if (!stream.handle) {
                stream.handle = pack_mesh(renderer, source, *next.binding);
                if (!stream.handle)
                    return fail(renderer.last_error());
            }
            next.packed = stream.handle;
            BufferDesc palette;
            palette.stride = sizeof(animation::SkinMatrix);
            palette.size = next.palette.size() * palette.stride;
            palette.structuredBuffer = true;
            // Persistent CPU-written streams use an upload heap on D3D12.
            palette.initialData.resize(palette.size);
            next.paletteBuffer = renderer.create_buffer(palette);
            if (!next.paletteBuffer)
                return fail(renderer.last_error());
        }
        BufferDesc output;
        output.size = bytes;
        output.stride = sizeof(PbrMeshVertex);
        output.vertexBuffer = true;
        // Motion binds previous geometry as a second vertex stream. No output SRV is needed.
        output.storageBuffer = compute;
        output.retainCpuCopy = !compute;
        if (!compute)
            output.initialData.resize(bytes);
        for (auto &handle : next.outputs) {
            handle = renderer.create_buffer(output);
            if (!handle)
                return fail(renderer.last_error());
        }
        return true;
    };
    const bool compute = supported && mode != SkinningMode::Cpu;
    if (!allocate(compute)) {
        destroy(renderer, next);
        if (!compute || mode != SkinningMode::Automatic ||
            renderer.capabilities().deviceState != RenderDeviceState::Ready)
            return false;
        next.paletteBuffer = next.outputs[0] = next.outputs[1] = {};
        if (!allocate(false)) {
            destroy(renderer, next);
            return false;
        }
        error_.clear();
    }
    if (next.hasPose)
        update_bounds(next);
    auto &entry = instances_[mesh];
    std::swap(next, entry);
    destroy(renderer, next);
    return true;
}

bool SkinningRenderer::set_pose(Entity mesh, const animation::Pose &pose) {
    error_.clear();
    const auto found = instances_.find(mesh);
    if (pending_ || found == instances_.end())
        return fail("set_pose requires a bound mesh and no pending skinning frame");
    return update_palette(found->second, pose);
}

bool SkinningRenderer::update_palette(Instance &state, const animation::Pose &pose) {
    auto &scratch = state.scratch;
    if (!state.binding->build_palette(pose, {scratch.data(), scratch.size()}))
        return fail("pose does not match the bound skeleton size");
    for (const auto &joint : scratch)
        for (const auto &row : joint.rows)
            if (!math::IsFinite(row.x) || !math::IsFinite(row.y) || !math::IsFinite(row.z) ||
                !math::IsFinite(row.w))
                return fail("non-finite skinning matrix");
    if (!state.hasPose || std::memcmp(scratch.data(), state.palette.data(),
                                      scratch.size() * sizeof(animation::SkinMatrix)) != 0) {
        state.palette.swap(scratch);
        state.hasPose = state.dirty = true;
        if (state.stream)
            update_bounds(state);
    }
    return true;
}

bool SkinningRenderer::uses_compute(Entity mesh) const noexcept {
    const auto found = instances_.find(mesh);
    return found != instances_.end() && bool(found->second.packed);
}

bool SkinningRenderer::unbind(Renderer &renderer, Entity mesh) {
    error_.clear();
    if (pending_)
        return fail("complete the pending skinning frame before unbinding");
    const auto found = instances_.find(mesh);
    if (found == instances_.end())
        return false;
    destroy(renderer, found->second);
    instances_.erase(found);
    if (instances_.empty())
        worldId_ = 0;
    return true;
}

void SkinningRenderer::resolve(MeshRenderItem &item, std::uint64_t generation) const {
    const auto found = instances_.find(item.entity);
    if (found == instances_.end())
        return;
    const auto &state = found->second;
    if (!state.hasPose || state.source.id != item.vertexBuffer.id)
        return;
    const bool history = state.valid && state.generation == generation;
    item.skinned = true;
    item.boundsCenter = state.center;
    item.boundsRadius = state.radius;
    item.vertexBuffer = state.outputs[state.committed ^ unsigned(!history || state.dirty)];
    if (history)
        item.previousVertexBuffer = state.outputs[state.committed];
}

bool SkinningRenderer::record(Renderer &renderer, Instance &state, ResourceHandle output) {
    BufferUpdate upload;
    upload.data.swap(state.uploadBytes);
    if (!state.packed) {
        const auto *source = buffer(renderer, state.source);
        if (!source ||
            source->initialData.size() != state.binding->vertex_count() * sizeof(PbrMeshVertex))
            return fail("source vertices disappeared or changed size; rebind the skin");
        upload.buffer = output;
        upload.data.resize(source->initialData.size());
        const auto &weights = state.binding->weights();
        for (std::size_t i = 0; i < weights.size(); ++i) {
            PbrMeshVertex rest;
            std::memcpy(&rest, source->initialData.data() + i * sizeof(rest), sizeof(rest));
            const auto value = deform_pbr_vertex(rest, weights[i], state.palette.data());
            std::memcpy(upload.data.data() + i * sizeof(value), &value, sizeof(value));
        }
    } else {
        upload.buffer = state.paletteBuffer;
        upload.data.resize(state.palette.size() * sizeof(animation::SkinMatrix));
        std::memcpy(upload.data.data(), state.palette.data(), upload.data.size());
    }
    const bool updated = renderer.update_buffer(upload);
    upload.data.swap(state.uploadBytes);
    if (!updated)
        return fail(renderer.last_error());
    if (!state.packed)
        return true;

    auto &graph = renderer.graph();
    for (auto handle : {pipeline_, state.packed, state.paletteBuffer, output}) {
        const auto *desc = renderer.resource_description(handle);
        if (!desc)
            return fail("compute skinning resource was released");
        if (!graph.contains_resource(handle))
            graph.import_resource(handle, *desc);
    }
    const auto material = graph.create_material(
        {"skin_deformation",
         pipeline_,
         {{"SkinSource", state.packed, DescriptorType::StructuredBuffer, 0},
          {"SkinPalette", state.paletteBuffer, DescriptorType::StructuredBuffer, 1},
          {"SkinOutput", output, DescriptorType::StorageBuffer, 2}},
         false});
    if (!material)
        return fail("cannot allocate skinning material");
    const auto pass = graph.add_pass("skin_deform_" + std::to_string(output.id),
                                     {{material, ResourceUsage::ShaderRead},
                                      {pipeline_, ResourceUsage::ShaderRead},
                                      {state.packed, ResourceUsage::ShaderRead},
                                      {state.paletteBuffer, ResourceUsage::ShaderRead},
                                      {output, ResourceUsage::StorageWrite}},
                                     {}, RenderQueue::Compute, true, false);
    const auto groups = static_cast<std::uint32_t>((state.binding->vertex_count() + 63) / 64);
    graph.set_command_recorder(pass, [material, groups](auto &list, const auto &) {
        list.bind_material(material);
        list.dispatch({groups, 1, 1});
    });
    return true;
}

bool SkinningRenderer::extract(Renderer &renderer, const World &world, RenderScene &scene,
                               float aspectRatio, const RenderView *overrideView,
                               bool includeOffscreen, const RasterExtraction *raster) {
    error_.clear();
    if (pending_)
        return fail("complete the pending skinning frame before extracting again");
    if (worldId_ && worldId_ != world.instance_id())
        return fail("unbind the previous world's skins before changing worlds");
    for (auto it = instances_.begin(); it != instances_.end();) {
        if (!world.ecs().valid(it->first)) {
            destroy(renderer, it->second);
            it = instances_.erase(it);
            continue;
        }
        auto &state = it->second;
        if (state.generation != renderer.device_generation()) {
            state.generation = renderer.device_generation();
            state.valid = false;
        }
        ++it;
    }
    worldId_ = instances_.empty() ? 0 : world.instance_id();
    scene.extract_impl(world, renderer, aspectRatio, overrideView,
                       instances_.empty() ? nullptr : this, raster);
    pending_ = true;
    const auto schedule = [&](Entity entity, ResourceHandle output) {
        auto &state = instances_.at(entity);
        state.pending = true;
        if ((!state.valid || state.dirty) && !record(renderer, state, output)) {
            complete_frame(false);
            return false;
        }
        return true;
    };
    // A split ray scene always includes off-camera geometry, even when the
    // caller disables off-camera shadow work for the raster view.
    if (includeOffscreen || (raster && raster->rayScene)) {
        for (const auto &[entity, output] : scene.skinnedCasters_)
            if (!schedule(entity, output))
                return false;
    } else if (!instances_.empty()) {
        for (const auto &mesh : scene.meshes())
            if (mesh.skinned && !schedule(mesh.entity, mesh.vertexBuffer))
                return false;
    }
    return true;
}

void SkinningRenderer::complete_frame(bool submitted) {
    if (!pending_)
        return;
    for (auto &entry : instances_) {
        auto &state = entry.second;
        const bool commit = submitted && state.pending;
        if (commit && (!state.valid || state.dirty)) {
            state.committed ^= 1u;
            state.dirty = false;
        }
        state.valid = commit;
        state.pending = false;
    }
    pending_ = false;
}

void SkinningRenderer::release(Renderer &renderer) {
    for (auto &entry : instances_)
        destroy(renderer, entry.second);
    instances_.clear();
    if (pipeline_)
        renderer.release_resource(pipeline_);
    if (shader_)
        renderer.release_resource(shader_);
    pipeline_ = shader_ = {};
    worldId_ = 0;
    pending_ = requireCpuVertices_ = false;
    error_.clear();
}
} // namespace shinkou::render

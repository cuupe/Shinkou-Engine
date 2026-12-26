# Rendering interface boundary

The [backend checklist](BackendChecks.md) tracks the implementation,
compatibility matrix and pending device checks.
See [rendering benchmarks](RenderingPerformance.md) for reproduction commands,
measurement boundaries and before/after results.
The [static world guide](StaticWorldRendering.md) covers paged geometry,
origin rebasing, screen-space proxy selection, streaming budgets, light tiles
and opt-in PBR instancing for the forward and shadow passes.

The engine has one upper-level rendering contract:

`Renderer -> RenderGraph -> IRenderBackend -> native backend implementation`

Gameplay, editor features, samples, and tools use `Renderer`, `RenderGraph`,
resource descriptors, capabilities, and the common draw/dispatch commands.
DX11, DX12, and Vulkan objects remain implementation details of
`engine/src/render/backends/`. `Backends.cpp` only selects the backend.
`Renderer` intentionally does not expose a
backend pointer; use `Renderer::execute_graph()` for an explicitly supplied
graph and `Renderer::submit()` for the owned frame graph.

Backend differences that affect feature selection must be reported as
capabilities, not tested through `BackendApi` in feature code. For example,
editor model rendering uses `supportsEditorModelRendering`. `BackendApi` is
still valid for backend selection, diagnostics, and shader-asset compilation
inside the rendering implementation.

The [graphics profile and deployment guide](GraphicsSettings.md) covers display
negotiation, render scale and the optional NGX module. The module's private C
interface lives in `engine/dlss`. Native resources stay within the backend and
module boundary.

The [Windows GPU guide](WindowsGpu.md) describes adapter LUID selection, DXGI
memory budgets, per-format MSAA detection, temporal upsampling and the synchronous
DXR/Vulkan ray query API. The standard pipeline exposes its effective sample count
through `anti_aliasing().samples`. Set this on externally created scene pipelines,
including sprite materials. Presentation pipelines remain single-sampled.

## Pipeline composition

`StandardRenderPipeline` owns the default forward path, HDR and depth targets,
the directional shadow atlas, motion target, built-in image programs, and separate
TAA/exposure histories.
The sample uses this entry point in standalone mode. Editor UI retains its
existing viewport and overlay submission boundary.

```mermaid
flowchart LR
    Scene[RenderScene] --> Forward[ForwardRenderer]
    Forward --> Shadow[Directional cascade atlas]
    Forward --> HDR[Linear HDR PBR]
    Shadow --> HDR
    Skin[Skinning and normal deformation] --> Forward
    Skin --> Motion
    Forward --> Motion[Rigid and skinned object / camera motion]
    Motion --> Images[SSR / TAA or DLSS / Motion blur]
    HDR --> Sky[HDR sky at far depth]
    Sky --> Images
    Images --> Auxiliary[Bloom pyramid / Histogram exposure / SSAO]
    Auxiliary --> Tone
    Images --> Tone[Tone map to SDR, scRGB or HDR10]
    Tone --> Present[Presentation]
```

`StandardRenderPipelineDesc::stages` and `set_stages()` accept an authored, named
sequence including geometry and image stages. `$color` follows the preceding
color replacement; explicit sources, extra inputs and named dependencies form
the resource contract. Custom instances resolve executors by name before kind.
Stage boundaries are explicit graph edges, including expanded subgraphs and
side-effect-only passes. They constrain submission, recording and queue waits.
Within a stage, its own resource graph governs internal ordering.

Applications pass real frame seconds to `build()` and call
`complete_frame(success)` after submission. Failed frames
invalidate temporal feedback. Successful frames commit previous object/camera
transforms and ping-pong histories. Camera cuts and stage changes invalidate
history; jitter is applied consistently to scene and motion projections.
Background motion uses directions at infinity, removing camera translation.
Sky is an explicit HDR stage with caller-owned equirectangular textures or a
linear gradient, depth testing at the far plane and no depth writes.
Resize replaces working targets only after new
targets have been allocated; it is rejected while a built frame is pending.
With dynamic resolution enabled, query the current dimensions and handles after
`build()`. An inactive motion stage returns an empty `motion_vectors()` handle.
Custom depth and cascade passes should pass their PBR library to `build_depth()`
and `build_shadows()` to match the forward material's alpha cutoff and culling.

For animated worlds, `build_world()` extracts the scene after pose evaluation.
By default, `world_scene()` contains camera draws and the active raster shadow
casters. Reflections and indirect light use a separate set of resident geometry.
Custom stages that inspect offscreen objects must request `SceneRequirement::Full`.
Only the independent ray scene supplies a nonzero `geometry_revision()`.
Consumers must also check retained resource contents and material state.
Passing an external scene to `build()` preserves its original extraction scope.
See [scene extraction](SceneExtraction.md) for examples and measurements.
The [skinning integration guide](../simulation/SkinningIntegration.md) covers CPU fallback,
GPU dispatch, motion history, and streamed asset handoff.

For custom pipelines, compose `PbrMaterialLibrary`, `MotionVectorRenderer`, `BuiltinRenderFeatures`,
`ForwardRenderer` and `RenderFeatureGraphBuilder` directly. `plan()` describes
resources and stages without registering fake draw callbacks. `build()` requires
an implementation for every enabled stage and commits only a compiled graph.
Typed vertex layouts, streams, instances, blend/depth/stencil/rasterizer states
are part of the common `PipelineDesc` contract and pipeline cache identity.

During a single forward build, consecutive draws with byte-identical model
matrices can read the same object uniform across material boundaries. Each
consumer pass declares its own read. The renderer starts a fresh comparison on
the next build so parts can move independently. The depth and shadow passes
use the same exact comparison. Keep all per-object fields in the comparison
if `ObjectFrameData` gains additional members.

When the backend supports `supportsUniformBufferRanges`, eight or more runs of
distinct object matrices use 256-byte records in uniform pages of up to 64 KiB.
Graphics shaders read one record at b3 in space 0. Forward, depth and shadow
passes pack independently. The motion pass packs current and previous matrices
together and keeps separate rigid and skinned material bindings. Smaller batches
and backends without this capability retain individual buffers. Ordinary forward
draws share an attachment pass up to each GPU-driven batch boundary. A material
change still rebinds the scene and object state, and every draw keeps its original
index range. Alpha-tested depth and shadow draws retain their texture, sampler
and cutoff parameters.

## Custom forward materials

A game can supply a `ForwardMaterialProgram` to `PbrMaterialLibrary::create_material`
or `StandardRenderPipeline::create_material`. The default program uses only
`PbrForward.hlsl`. The factory selects a fragment shader by backend and coverage
mode. Keep the factory stable for the library lifetime. The library owns and
caches its shader handles, releases them on teardown, and rejects missing variants.

Include `ForwardCommon.hlsli` and define `shade_forward` for the surface pass.
The shared code handles vertex inputs, alpha cutoff, MSAA coverage, normal maps,
shadow lookups and fog. Define `SHINKOU_FORWARD_PARAMETERS` before the include to
append float4 fields to b4. Supply matching registers in `program.constants`.
The first 80 bytes match `ForwardMaterialParameters` for all depth and color passes.
Keep project-specific material classes, constants and shader binaries in the
project or its optional library. The engine never links against these libraries.

With MSAA, post effects and motion still use the single-sample depth surface.
When `depthPrepass` is enabled, the standard graph can also prefill the MSAA
depth surface for early rejection on views of at least 1,048,576 pixels with
eight or more lights. Only opaque PBR draws participate. A custom fragment
factory must opt in with `ForwardMaterialProgram::opaqueDepthCompatible` and
preserve depth and sample coverage for unmasked surfaces. Alpha-to-coverage
draws retain their per-sample behavior in the color pass. An empty prepass
is omitted and the first color pass clears depth as usual.

An indexed draw interprets `firstIndex` in elements, including indirect draws.
Use stride 2 for unsigned 16-bit indices or 4 for unsigned 32-bit indices.
The signed `vertexOffset` is applied after fetching each index. MMD can store
the outline relative to its first vertex in the same 16-bit buffer as the body.
Ray lighting expands the referenced ranges to the 32-bit acceleration input.

The ray integrator consumes the physical description supplied at registration.
`visibleInRays` controls geometry inclusion, `castsShadow` controls shadow maps,
and `indirectDiffuseScale` scales received ray-traced diffuse light. These flags
are independent of the fragment factory. A custom graph using `RayLighting`
directly must register the same description with `set_material`.

## Recording and resource ownership

A pass can supply `RenderGraph::RecordCallback`. It appends value commands to
`RenderCommandList`; the scheduler may record independent passes on workers.
The graph validates command resources before creating transient GPU resources,
then replays packets in graph submission order. Native device operations and
legacy backend callbacks execute on the submission thread. The optional
[job pool](../runtime/Jobs.md#render-graph-recording) is borrowed until execution
returns. Parallelism here covers software command recording only.

Only live transient resources and their descriptor dependencies are instantiated.
Declare every handle accessed by a legacy callback in the pass resource list.
The graph cannot inspect captures. Keep passes with external side effects live.
Aliasing across queues requires an ordering edge covering every previous user.

`create_buffer_view` exposes a producer-owned structured buffer to a graphics
shader. The graph builds the view only when live and excludes it from transient
aliasing. The factory registers the native view before material creation. It
must retain the producer allocation through the graph fence and release any
partial state on failure. The renderer retires a successful view in reverse
creation order, including when a later resource fails.

On DX12 and Vulkan the ray composite uses this path to read the packed half
floats in the producer's buffer. Only the padded pixel rows are exposed. The
shader checks the logical extent before loading neighbours. Vulkan orders
compute writes and fragment reads in both directions on the graphics queue.
DX12 uses buffer decay between command lists and a transient structured SRV.
DX11 retains its shared texture exchange. CPU readback requests are unchanged.

Uninitialized transient textures use a bounded native reuse cache. Resources
with initial data cannot alias because uploads currently happen before all
passes. Enabling aliasing for them requires an explicit first-use upload model.

DX12 and Vulkan batch pre-graph uploads with transient initialization. DX12
submits the upload and graphics lists in order in one ExecuteCommandLists call.
The copy barriers explicitly restore the states expected by graphics. Vulkan
flushes pending copies at begin_frame. Explicit readback and staging pressure
can still submit work early. Both backends reuse staging allocations up to
64 MiB for synchronous texture reads. Vulkan prefers CPU-cached memory and
invalidates non-coherent mappings after the copy fence signals.

DX12 and Vulkan with timeline semaphores rotate two submission slots by default.
Reusing a slot waits for its fence before recycling command storage, upload memory,
descriptors, timestamps and references to retired resources. Queue dependencies
order persistent writes and reads on the GPU. Vulkan's binary semaphore fallback
serializes submissions across frames. Explicit readback, resource changes that
require an idle device, and shutdown can still block. A graph can issue more
than one native submission, and timings can refer to an earlier slot.

DXR lighting rotates its own two upload and command slots. The same direct
queue orders geometry updates, acceleration structure builds and tracing.
DX11 uses a shared HDR texture and a producer/consumer fence per slot. Calling
`ray_lighting_stats()` requests the latest completed counters and may stall.
Execute or discard the current graph before building another with the same
lighting instance. Vulkan ray lighting rotates two command pools, descriptor
sets, upload buffers and counter readbacks. Geometry, acceleration structures
and HDR output are ordered on the graphics queue. Growth retains the old
allocations through the last referencing fence. Direct ray queries and CPU
image readbacks remain synchronous.

Both lighting backends compare the referenced index bytes, source vertices and
transforms with the last successful scene. A matching handle alone cannot
prove that a dynamic buffer is unchanged. Recheck signed index bounds before
reuse, and rebuild on topology or opaque-flag changes. Only a matching vertex
count and unchanged topology allow a refit. CPU snapshots cost memory, including
the original vertex spans of transformed meshes and the referenced index spans.

Changed non-identity streams of at least 16,384 vertices use 1,024-vertex
blocks on the shared render worker pool. The caller also processes blocks.
The transform is serial when invoked on a worker of that pool. Static streams
and identity transforms bypass this dispatch.

Exposure may expand into compute histogram clear/build passes followed by a
graphics percentile resolve. Both graphs and native APIs preserve repeated
storage-write dependencies; unchanged UAV state still requires a memory barrier.
The histogram uses group-local counts before global atomics and reads every
source pixel. Compute-less devices reject histogram metering explicitly.

See [the render pipeline guide](RenderPipeline.md) for the frame lifecycle and exposure passes.

## Common line geometry

`shinkou/render/RenderGeometry.h` provides the backend-neutral line primitive
and indexed line-list builder. `append_line_segment()` is the allocation-free
hot-path after the caller reserves storage; it rejects non-finite,
scale-degenerate segments and protects the 32-bit index range. The resulting
positions use tightly packed `Vec3` values and can be uploaded through the
normal `BufferDesc`/`MeshDraw` path with a line-topology pipeline.

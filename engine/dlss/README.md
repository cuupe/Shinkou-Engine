# Optional NGX module

The engine loads `shinkou_dlss_v1` for super resolution. Its binary layout in `DlssApi.h` is unchanged. The D3D12 backend also loads the optional extension in `DlssApiV2.h`. The application selects the render graph passes and owns scheduling and presentation.

## Engine render graph

Create the DX12 renderer with `RenderBackendConfig::enableDlss = true`. Include `engine/dlss/DlssGraph.h` and call `DlssGraphBackend::features(renderer)` on the render thread before building a graph. A zero mask means to keep the normal renderer. Test the bits in `shinkou::ngx::Feature` separately. Query the reconstruction input size with `DlssGraphBackend::input_size(renderer, quality, width, height, iw, ih)`.

Import or create the required textures in the graph. Fill `DlssGraphImages` with their handles and populate the numeric fields of `ngx::GenerationFrame` or `ngx::ReconstructionFrame`. Leave all native pointers null. Call `add_dlss_effect(graph, images, parameters)` after the producers and before the output consumer. The backend resolves images and records the operation on its direct list, then completes it at submission or discard. A rejected operation fails graph execution. Recover on a clean graph with the ordinary rendering path.

Each feature has one history per device. Submit one view per feature per frame and set `ResetHistory` after a cut or a gap. On disable, call `DlssGraphBackend::release(renderer, feature)` between frames and retry if it reports work in flight. The engine does not automatically produce the reconstruction guides, pace generated frames or present a second frame. The regular tests cover the ABI, graph validation and disabled-feature path. The optional hardware tests below run the models on a static image.

## Independent build

The Windows build uses x64 MSVC, a Vulkan SDK for the existing Vulkan entry points, and an extracted NGX SDK containing the DLSSG and DLSSD helper headers. With older headers, or with `SHINKOU_NGX_ADVANCED=OFF`, the build exports only v1.

```powershell
$ngx = (Resolve-Path out/ngx-sdk).Path
cmake -S engine/dlss -B out/build/dlss-v2 -A x64 "-DNGX_ROOT=$ngx" -DSHINKOU_NGX_ADVANCED=ON
cmake --build out/build/dlss-v2 --config Release
ctest --test-dir out/build/dlss-v2 -C Release --output-on-failure
cmake --install out/build/dlss-v2 --config Release --prefix out/dlss-v2
```

The test loads the built DLL, checks the exported tables and exercises the no-device path. It does not execute a neural model. Use your project's NGX project ID and deploy the applicable vendor runtime beside the application. Installation copies `nvngx_dlss.dll`, plus `nvngx_dlssg.dll` and `nvngx_dlssd.dll` when supplied. GPU support and the availability of each feature are determined at runtime.

## Optional offscreen D3D12 tests

Configure the main Windows build with `SHINKOU_TEST_DLSS=ON` and build `shinkou_dlss_advanced_tests`. Place the test executable in the private module installation directory from the independent build, with the three vendor DLLs. Run `./shinkou_dlss_advanced_tests.exe generation` and `./shinkou_dlss_advanced_tests.exe reconstruction` there. Alternatively install the module beside the test executable and run CTest with `-R "^shinkou_dlss_(generation|reconstruction)_tests$"`. Unsupported hardware or a missing feature returns 77.

The tests request four frames of a stationary HDR plane through the engine render graph. They verify the output pixel and release after GPU completion. They do not measure interpolation accuracy in motion, disocclusions, HUD stability or display timing.

## D3D12 call order

1. Resolve `shinkou_dlss_v2` as `GetInterfaceV2`. Check `version == 2` and `size >= sizeof(InterfaceV2)`. A missing export leaves the existing v1 path available.
2. Use one live D3D12 context from `base->create`. The v1 availability output describes super resolution only. Test each feature bit from `capabilities(context)` independently. The module shares NGX initialization and owns separate parameter maps and handles for each feature. Serialize calls on the submission thread.
3. Supply a direct command list and single-sample 2D resources on that device. Apply the input shader-read and output unordered-access transitions, keep inputs and output physically disjoint, then call `generate` or `reconstruct`. Maintain normal command-list state tracking, restore heaps and bindings and order subsequent consumers after the writes. Keep command allocators and placed-resource backing heaps alive through the GPU fence. The module creates no command queues and never submits the list.
4. On `Recorded`, submit on a single ordered direct queue. Signal a fence with a nonzero increasing value and call `complete(context, feature, fence, value)`. For a discarded, never-submitted list pass null and zero. Do not discard submitted work. Resolve every pending recording before another call for the same feature. The module retains input/output resource references until the fence completes, checks up to four outstanding slots without stalling the rendering thread, and forces a fresh history on cancellation.
5. On `Unsupported`, `BadInput` or `Busy`, use a normal rendered frame or existing denoiser and upscaler. The next call after a skipped frame should include `ResetHistory`. On `DriverError`, discard the affected unsubmitted command list since NGX may have recorded partial work. Record the fallback on a clean list. Never present an uninitialized generated output.
6. `release(context, feature)` is nonblocking and may need retrying when GPU work is outstanding. Dimension and format changes follow the same retirement rule. Before `base->destroy`, resolve pending recordings and finish host submissions including any v1 work. Teardown waits for tracked fences, then releases the native features before NGX shutdown. Unload the module last.

## Resource contracts

- Generation requests one intermediate frame. Use an output-sized real color image, an equally sized and formatted separate UAV output, render-sized depth and motion, and optional full-sized HUD-less color and UI images. Set all four unjittered NGX camera matrices, the world-space basis, clip-space jitter and scales that normalize motion into NGX units. The lens transform defaults to identity. The host must handle reset/warm-up, menus, synchronization, HUD placement, latency, pacing and the choice of which real or generated frame to present.
- Reconstruction takes render-sized noisy radiance, hardware depth, motion vectors, diffuse and specular albedo and normals. Pass a separate roughness image or pack it in normals.w. Optional diffuse and specular hit distances use the same input size. Query the preferred input dimensions with `reconstructionResolution` for the target and quality. Supply world-to-view and view-to-clip matrices in the SDK layout, jitter in render pixels, motion scales converting the supplied vectors to pixels, frame duration in milliseconds and positive exposure factors. The output UAV has the requested target size.
- Inputs and output are borrowed native `ID3D12Resource*` values. View-dependent flags describe the supplied data. Verify per-feature formats, matrix conventions and visual correctness on supported hardware before enabling either feature for players.

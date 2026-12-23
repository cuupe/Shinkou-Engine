# Optional debug UI dependencies

The Windows editor uses the engine's workspace, drawing commands and operating system text APIs. Games and diagnostic tools can opt into [Dear ImGui](https://github.com/ocornut/imgui) using `SHINKOU_ENABLE_IMGUI`. The pinned revision and archive checksum are in [dependencies.json](dependencies.json). See the [game integration guide](../docs/editor/UISystem.md).

## Backend patches

Keep the following borrowed handles valid when updating `patches/imgui-backends.patch`.

- DX12 exposes borrowed viewport queue/fence/backbuffer handles through
  `ImGui_ImplDX12_GetViewportSync`. The engine inserts GPU waits between its
  world queue and upstream's per-window queues. capture reads the acquired
  rendered buffer before upstream presents it.
- Vulkan exposes the acquired secondary backbuffer for opt-in GPU capture,
  requests `TRANSFER_SRC` usage only when the surface supports it, and keys
  render-complete semaphores by acquired image index. The latter follows
  [Khronos present-semaphore reuse guidance](https://docs.vulkan.org/guide/latest/swapchain_semaphore_reuse.html).
  Acquire semaphores continue to rotate independently.

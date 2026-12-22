#pragma once
#include "shinkou/render/GpuFeatures.h"
#include "shinkou/render/RenderDiagnostics.h"

namespace shinkou::render {
// The hook retains the exact DXGI adapter selected by the renderer. Recreate
// it if the application moves to a different adapter.
RenderDiagnosticsHooks windows_gpu_diagnostics(const GpuAdapter &adapter);
} // namespace shinkou::render

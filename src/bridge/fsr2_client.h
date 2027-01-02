#pragma once

#include "re4_engine.h"

#include <d3d12.h>

#include <atomic>
#include <cmath>
#include <cstdint>

namespace bridge::fsr2
{
// Unified RE Engine quality preset indices (matches RE4 FSR2 and RE2/3/7/8 FSR1 enums).
enum class QualityPreset : uint32_t
{
    Off = 0,
    UltraQuality = 1,     // 1.3x
    Quality = 2,          // 1.5x
    Balanced = 3,         // 1.7x
    Performance = 4,      // 2.0x
    UltraPerformance = 5, // 3.0x
};

// Dispatches the captured frame to standard unmodified OptiScaler via
// `ffx_fsr2_api_x64.dll` (`ffxFsr2ContextCreate` / `ffxFsr2ContextDispatch`).
// Returns true iff OptiScaler intercepted and returned FFX_OK.
bool Dispatch(ID3D12Device* device, ID3D12GraphicsCommandList* commandList, const bridge::re4::NativeFrameSnapshot& snap);

// Converts an OptiScaler upscale ratio (display / render, e.g. 1.5 -> 0.6667,
// 1.0 -> 1.0 + 1 ULP for true native-resolution DLAA) into a safe RE Engine
// internal resolution scale. Using +1 ULP (1.00000012f) passes every
// `scale != 1.0f` check in RE Engine (so RE8/DMC5 allocate their upscale buffers
// and execute the pass) while multiplying 1080p/1440p/4K to the exact native
// integer dimensions (e.g. 1920x1080 -> 1920x1080, 3840x2160 -> 3840x2160).
inline float RatioToEngineScale(float ratio, float fallbackScale)
{
    if (!std::isfinite(ratio) || ratio < 0.5f || ratio > 6.0f)
        return fallbackScale;

    if (std::fabs(ratio - 1.0f) <= 0.00001f)
        return std::nextafter(1.0f, 2.0f);

    const float scale = 1.0f / ratio;
    if (scale < 0.16f)
        return 0.16f;
    if (scale > 2.0f)
        return 2.0f;
    return scale;
}

// Eagerly loads `ffx_fsr2_api_x64.dll` and populates the cached quality scale
// table (safe to call once D3D12CreateDevice has succeeded, before swapchain
// creation or render-target allocation).
void EnsureLoaded();

// Refreshes the cached scale table for all 5 presets from OptiScaler's hooked
// `ffxFsr2GetUpscaleRatioFromQualityMode`. Call once per frame from a standard
// ABI hook (never from an LTCG leaf function!).
void RefreshQualityScaleCache();

// Queries official OptiScaler's hooked `ffxFsr2GetUpscaleRatioFromQualityMode`
// (lock-free atomic fast-path once `ffx_fsr2_api_x64.dll` has been loaded).
// Supports both `[QualityOverrides]` and `[UpscaleRatio]` overrides live from
// `OptiScaler.ini` or the in-game OptiScaler menu.
float QueryQualityScale(QualityPreset preset, float fallbackScale);

// Leaf-function-safe, zero-call cached lookup for LTCG-compiled RE Engine
// screen-ratio helpers (only touches EAX/ECX/RDX/XMM0, preserving R8..R11).
extern std::atomic<float> g_cachedQualityScales[6];

inline float GetCachedQualityScale(uint32_t quality)
{
    if (quality >= 1 && quality <= 5)
        return g_cachedQualityScales[quality].load(std::memory_order_relaxed);
    return 1.0f;
}

void Shutdown();
} // namespace bridge::fsr2

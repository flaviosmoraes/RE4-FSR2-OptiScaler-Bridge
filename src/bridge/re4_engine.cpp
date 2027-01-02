#include "re4_engine.h"

#include "d3d12_bridge.h"
#include "fsr2_client.h"
#include "log.h"

#include <detours.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <deque>
#include <mutex>

namespace bridge::re4
{
const uint8_t* ScanUniqueAob(const uint8_t* data, size_t size, const int* pattern, size_t patternLen,
                             bool* multipleMatches)
{
    if (multipleMatches != nullptr)
        *multipleMatches = false;
    if (data == nullptr || pattern == nullptr || patternLen == 0 || size < patternLen)
        return nullptr;

    const uint8_t* found = nullptr;
    const int firstByte = pattern[0];

    for (size_t i = 0; i <= size - patternLen; ++i)
    {
        if (firstByte >= 0 && data[i] != static_cast<uint8_t>(firstByte))
            continue;

        bool match = true;
        for (size_t j = 1; j < patternLen; ++j)
        {
            if (pattern[j] >= 0 && data[i + j] != static_cast<uint8_t>(pattern[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            if (found != nullptr)
            {
                if (multipleMatches != nullptr)
                    *multipleMatches = true;
                return nullptr;
            }
            found = data + i;
        }
    }
    return found;
}

namespace
{
using ExecuteFsr2PassFn = uint64_t(__fastcall*)(uintptr_t passObj, uintptr_t frameCtx, uintptr_t renderContext,
                                                uint32_t* pingPongIdx);
using GetFsr2ScreenRatioFn = float(__fastcall*)(uint32_t quality);

ExecuteFsr2PassFn g_originalExecuteFsr2 = nullptr;
GetFsr2ScreenRatioFn g_originalGetFsr2ScreenRatio = nullptr;
std::atomic<bool> g_engineHookActive { false };

float __fastcall Hook_GetFsr2ScreenRatio(uint32_t quality)
{
    // Leaf-function-safe lookup: FUN_1447ee110 is a leaf function in re4.exe whose
    // LTCG callers keep live pointers in R8..R11 across the call, so we must NOT
    // call external functions here. The cache is refreshed once per frame in
    // ExecuteFsr2PassHook and once on D3D12CreateDevice.
    return bridge::fsr2::GetCachedQualityScale(quality);
}

struct RawNativeFrame
{
    ID3D12Resource* color = nullptr;
    ID3D12Resource* motion = nullptr;
    ID3D12Resource* depth = nullptr;
    ID3D12Resource* reactive = nullptr;
    ID3D12Resource* exposure = nullptr;
    ID3D12Resource* output = nullptr;
    UINT renderWidth = 0;
    UINT renderHeight = 0;
    UINT displayWidth = 0;
    UINT displayHeight = 0;
    float jitterX = 0.0f;
    float jitterY = 0.0f;
    float tanHalfFov = 0.57735027f;
    float sharpness = 0.0f;
    bool reset = false;
};

std::mutex g_framesMutex;
std::deque<NativeFrameSnapshot> g_frames;
LARGE_INTEGER g_lastFrameQpc {};
double g_secondsPerTick = 0.0;

// Confirmed via Ghidra/ReVa on re4.exe build 22377325:
//   FUN_1447b6ed0: UAV views have resourceType at +0x40, inner ptr at +0x48;
//                  SRV views have resourceType at +0x20, inner ptr at +0x28.
//   FUN_1447b93b0 / FUN_1447b8840: TextureDX12 holder at +0xb8, BufferDX12 holder at +0x88;
//                                  ID3D12Resource* at holder + 0x18.
ID3D12Resource* ExtractD3D12ResourceFromView(uintptr_t view, bool isUav)
{
    if (view == 0)
        return nullptr;

    const size_t typeOffset = isUav ? 0x40 : 0x20;
    const size_t innerOffset = isUav ? 0x48 : 0x28;

    const int resourceType = *reinterpret_cast<const int*>(view + typeOffset);
    if (resourceType != 0 && resourceType != 1)
        return nullptr;

    const uintptr_t inner = *reinterpret_cast<const uintptr_t*>(view + innerOffset);
    if (inner == 0)
        return nullptr;

    const uintptr_t holder = (resourceType == 0) ? *reinterpret_cast<const uintptr_t*>(inner + 0xb8)
                                                 : *reinterpret_cast<const uintptr_t*>(inner + 0x88);
    if (holder == 0)
        return nullptr;

    return *reinterpret_cast<ID3D12Resource* const*>(holder + 0x18);
}

bool ReadNativeFrameSafe(uintptr_t passObj, uintptr_t frameCtx, uint32_t pingPongIdx, RawNativeFrame& out)
{
    __try
    {
        if (passObj == 0 || frameCtx == 0)
            return false;
        // param_2 + 0x490 == 0x16 -> FSR 2 active
        if (*reinterpret_cast<const int32_t*>(frameCtx + 0x490) != 0x16)
            return false;

        const float rw = *reinterpret_cast<const float*>(frameCtx + 0x1864) -
                         *reinterpret_cast<const float*>(frameCtx + 0x185c);
        const float rh = *reinterpret_cast<const float*>(frameCtx + 0x1868) -
                         *reinterpret_cast<const float*>(frameCtx + 0x1860);
        const float dw = *reinterpret_cast<const float*>(frameCtx + 0x1874) -
                         *reinterpret_cast<const float*>(frameCtx + 0x186c);
        const float dh = *reinterpret_cast<const float*>(frameCtx + 0x1878) -
                         *reinterpret_cast<const float*>(frameCtx + 0x1870);
        if (!(rw > 0.0f && rh > 0.0f && dw > 0.0f && dh > 0.0f))
            return false;

        out.renderWidth = static_cast<UINT>(rw);
        out.renderHeight = static_cast<UINT>(rh);
        out.displayWidth = static_cast<UINT>(dw);
        out.displayHeight = static_cast<UINT>(dh);
        out.jitterX = *reinterpret_cast<const float*>(frameCtx + 0x478);
        out.jitterY = *reinterpret_cast<const float*>(frameCtx + 0x47c);
        out.sharpness = *reinterpret_cast<const float*>(passObj + 0x48);
        out.reset = (*reinterpret_cast<const uint8_t*>(frameCtx + 0x4a5) != 0) ||
                    (*reinterpret_cast<const uint8_t*>(passObj + 0x30) != 0);

        const uintptr_t cam = *reinterpret_cast<const uintptr_t*>(frameCtx + 0x88);
        if (cam != 0)
        {
            float fovDeg = *reinterpret_cast<const float*>(cam + 0x38);
            if (*reinterpret_cast<const uint8_t*>(cam + 0x40) != 0)
                fovDeg *= *reinterpret_cast<const float*>(cam + 0x44);
            if (std::isfinite(fovDeg) && fovDeg > 1.0f && fovDeg < 179.0f)
                out.tanHalfFov = std::tan(fovDeg * 0.0055555557f * 3.1415927f * 0.5f);
        }

        const uintptr_t fsr2Res = *reinterpret_cast<const uintptr_t*>(frameCtx + 0x488);
        if (fsr2Res == 0)
            return false;

        const uint64_t idx = pingPongIdx & 1u;
        const uintptr_t colorView = *reinterpret_cast<const uintptr_t*>(frameCtx + 0x228 + idx * 8);
        const uintptr_t outputView = *reinterpret_cast<const uintptr_t*>(frameCtx + 0x2d0 + (idx ^ 1u) * 8);
        const uintptr_t mvEntry = *reinterpret_cast<const uintptr_t*>(fsr2Res + 0x00);
        const uintptr_t depthEntry = *reinterpret_cast<const uintptr_t*>(fsr2Res + 0x08);
        const uintptr_t reactiveEntry = *reinterpret_cast<const uintptr_t*>(fsr2Res + 0x10);
        const uintptr_t exposureEntry = *reinterpret_cast<const uintptr_t*>(fsr2Res + 0x20);

        out.color = ExtractD3D12ResourceFromView(colorView, false);
        out.output = ExtractD3D12ResourceFromView(outputView, true);
        out.motion = mvEntry != 0
                         ? ExtractD3D12ResourceFromView(*reinterpret_cast<const uintptr_t*>(mvEntry + 0x10), false)
                         : nullptr;
        out.depth = depthEntry != 0
                        ? ExtractD3D12ResourceFromView(*reinterpret_cast<const uintptr_t*>(depthEntry + 0x10), false)
                        : nullptr;
        out.reactive =
            reactiveEntry != 0
                ? ExtractD3D12ResourceFromView(*reinterpret_cast<const uintptr_t*>(reactiveEntry + 0x10), false)
                : nullptr;
        out.exposure =
            exposureEntry != 0
                ? ExtractD3D12ResourceFromView(*reinterpret_cast<const uintptr_t*>(exposureEntry + 0x10), false)
                : nullptr;

        return out.color != nullptr && out.output != nullptr && out.motion != nullptr && out.depth != nullptr;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

uint64_t __fastcall ExecuteFsr2PassHook(uintptr_t passObj, uintptr_t frameCtx, uintptr_t renderContext,
                                        uint32_t* pingPongIdx)
{
    bridge::fsr2::RefreshQualityScaleCache();
    const uint32_t savedIdx = (pingPongIdx != nullptr) ? *pingPongIdx : 0u;
    const uint64_t result = g_originalExecuteFsr2(passObj, frameCtx, renderContext, pingPongIdx);
    if (result != 0)
    {
        RawNativeFrame raw {};
        if (ReadNativeFrameSafe(passObj, frameCtx, savedIdx, raw))
        {
            // Fallback device discovery if the plugin loaded after D3D12CreateDevice.
            Microsoft::WRL::ComPtr<ID3D12Device> device;
            if (SUCCEEDED(raw.color->GetDevice(IID_PPV_ARGS(&device))) && device)
                bridge::d3d12::EnsureDeviceHooked(device.Get());

            float dt = 0.0166667f;
            LARGE_INTEGER now {};
            if (g_secondsPerTick > 0.0 && QueryPerformanceCounter(&now))
            {
                if (g_lastFrameQpc.QuadPart != 0 && now.QuadPart > g_lastFrameQpc.QuadPart)
                {
                    const double elapsed =
                        static_cast<double>(now.QuadPart - g_lastFrameQpc.QuadPart) * g_secondsPerTick;
                    dt = static_cast<float>(std::clamp(elapsed, 0.0001, 1.0));
                }
                g_lastFrameQpc = now;
            }

            NativeFrameSnapshot snap {};
            snap.color = raw.color;
            snap.motion = raw.motion;
            snap.depth = raw.depth;
            snap.reactive = raw.reactive;
            snap.exposure = raw.exposure;
            snap.output = raw.output;
            snap.renderWidth = raw.renderWidth;
            snap.renderHeight = raw.renderHeight;
            snap.displayWidth = raw.displayWidth;
            snap.displayHeight = raw.displayHeight;
            snap.jitterX = raw.jitterX;
            snap.jitterY = raw.jitterY;
            snap.tanHalfFov = raw.tanHalfFov;
            snap.deltaTimeSeconds = dt;
            snap.sharpness = raw.sharpness;
            snap.reset = raw.reset;

            {
                std::lock_guard lock(g_framesMutex);
                while (g_frames.size() >= 4)
                    g_frames.pop_front();
                g_frames.push_back(std::move(snap));
            }

            static std::atomic_flag logged {};
            if (!logged.test_and_set())
                BRIDGE_LOG_INFO("Captured native RE4 FSR2 frame: %ux%u -> %ux%u (sharpness=%.3f)", raw.renderWidth,
                                raw.renderHeight, raw.displayWidth, raw.displayHeight, raw.sharpness);
        }
    }
    return result;
}

void* FindUniquePatternInProcess(const int* pattern, size_t patternLen, const char* name)
{
    const auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (base == nullptr)
        return nullptr;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;

    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const uint8_t* found = nullptr;
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s)
    {
        if ((sections[s].Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0)
            continue;
        const auto* start = base + sections[s].VirtualAddress;
        const size_t size = sections[s].Misc.VirtualSize;

        bool multi = false;
        const uint8_t* hit = ScanUniqueAob(start, size, pattern, patternLen, &multi);
        if (multi)
        {
            BRIDGE_LOG_WARN("Multiple AOB matches for %s in section %u", name, s);
            return nullptr;
        }
        if (hit != nullptr)
        {
            if (found != nullptr)
            {
                BRIDGE_LOG_WARN("%s AOB matched across multiple sections", name);
                return nullptr;
            }
            found = hit;
        }
    }
    return const_cast<uint8_t*>(found);
}

void* FindExecuteFsr2PassInProcess()
{
    // FUN_1447eec50 prologue (re4.exe Steam build 22377325), RIP-relative offsets masked.
    constexpr std::array<int, 47> pattern {
        0x40, 0x55, 0x41, 0x54, 0x41, 0x55, 0x41, 0x57, 0x48, 0x8D, 0x6C, 0x24, 0xE8, 0x48, 0x81, 0xEC,
        0x18, 0x01, 0x00, 0x00, 0x48, 0x8B, 0x05, -1,   -1,   -1,   -1,   0x48, 0x33, 0xC4, 0x48, 0x89,
        0x45, 0xD0, 0x4C, 0x8B, 0xEA, 0x4C, 0x89, 0x4C, 0x24, 0x48, 0x48, 0x8B, 0x15, -1,   -1,
    };
    return FindUniquePatternInProcess(pattern.data(), pattern.size(), "ExecuteFsr2Pass");
}

void* FindGetFsr2ScreenRatioInProcess()
{
    // FUN_1447ee110 (FSR2 quality -> render scale switch, 80 bytes), RIP-relative offsets masked.
    constexpr std::array<int, 80> pattern {
        0x83, 0xF9, 0x05, 0x77, 0x42, 0x8B, 0xC1, 0x48, 0x8D, 0x15, -1,   -1,   -1,   -1,
        0x8B, 0x8C, 0x82, -1,   -1,   -1,   -1,   0x48, 0x03, 0xCA, 0xFF, 0xE1,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
        0xF3, 0x0F, 0x10, 0x05, -1,   -1,   -1,   -1,   0xC3,
    };
    return FindUniquePatternInProcess(pattern.data(), pattern.size(), "GetFsr2ScreenRatio");
}
} // namespace

bool InstallEngineHook()
{
    if (g_engineHookActive.load(std::memory_order_acquire))
        return true;

    void* target = FindExecuteFsr2PassInProcess();
    if (target == nullptr)
    {
        BRIDGE_LOG_ERROR("Could not find RE4 ExecuteFsr2Pass (FUN_1447eec50) AOB in re4.exe");
        return false;
    }

    void* ratioTarget = FindGetFsr2ScreenRatioInProcess();

    LARGE_INTEGER freq {};
    if (QueryPerformanceFrequency(&freq) && freq.QuadPart > 0)
        g_secondsPerTick = 1.0 / static_cast<double>(freq.QuadPart);

    g_originalExecuteFsr2 = reinterpret_cast<ExecuteFsr2PassFn>(target);
    g_originalGetFsr2ScreenRatio = reinterpret_cast<GetFsr2ScreenRatioFn>(ratioTarget);
    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&g_originalExecuteFsr2), ExecuteFsr2PassHook);
    if (g_originalGetFsr2ScreenRatio != nullptr)
        DetourAttach(reinterpret_cast<PVOID*>(&g_originalGetFsr2ScreenRatio), Hook_GetFsr2ScreenRatio);
    if (const auto err = DetourTransactionCommit(); err != NO_ERROR)
    {
        g_originalExecuteFsr2 = nullptr;
        g_originalGetFsr2ScreenRatio = nullptr;
        BRIDGE_LOG_ERROR("DetourAttach failed for ExecuteFsr2Pass: %ld", err);
        return false;
    }

    g_engineHookActive.store(true, std::memory_order_release);
    BRIDGE_LOG_INFO("Hooked RE4 ExecuteFsr2Pass at %p, GetFsr2ScreenRatio at %p", target, ratioTarget);
    return true;
}

bool IsEngineHookActive()
{
    return g_engineHookActive.load(std::memory_order_acquire);
}

bool PopNativeFrame(NativeFrameSnapshot& out)
{
    std::lock_guard lock(g_framesMutex);
    if (g_frames.empty())
        return false;
    out = std::move(g_frames.front());
    g_frames.pop_front();
    return true;
}
} // namespace bridge::re4

#include "mip_bias.h"

#include "fsr2_client.h"
#include "log.h"

#include <detours.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <vector>

namespace bridge::mip_bias
{
using Microsoft::WRL::ComPtr;

namespace
{
struct TrackedSampler
{
    ID3D12Device* dev = nullptr;
    D3D12_SAMPLER_DESC origDesc {};
    D3D12_CPU_DESCRIPTOR_HANDLE cpuHandle {};
};

using D3D12CreateDeviceFn = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using CreateSamplerFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, const D3D12_SAMPLER_DESC*,
                                                 D3D12_CPU_DESCRIPTOR_HANDLE);
using CopyDescriptorsFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   UINT, const D3D12_CPU_DESCRIPTOR_HANDLE*, const UINT*,
                                                   D3D12_DESCRIPTOR_HEAP_TYPE);
using CopyDescriptorsSimpleFn = void(STDMETHODCALLTYPE*)(ID3D12Device*, UINT, D3D12_CPU_DESCRIPTOR_HANDLE,
                                                         D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_DESCRIPTOR_HEAP_TYPE);

D3D12CreateDeviceFn o_D3D12CreateDevice = nullptr;
CreateSamplerFn o_CreateSampler = nullptr;
CopyDescriptorsFn o_CopyDescriptors = nullptr;
CopyDescriptorsSimpleFn o_CopyDescriptorsSimple = nullptr;

std::atomic<bool> g_createDeviceHooked { false };
std::atomic<bool> g_deviceHooked { false };

std::mutex g_samplerMutex;
std::vector<TrackedSampler> g_trackedSamplers;
std::atomic<float> g_appliedMipBias { 0.0f };

void TrackSamplerHandleLocked(ID3D12Device* dev, const D3D12_SAMPLER_DESC& origDesc,
                              D3D12_CPU_DESCRIPTOR_HANDLE handle)
{
    for (auto& e : g_trackedSamplers)
    {
        if (e.cpuHandle.ptr == handle.ptr)
        {
            e.dev = dev;
            e.origDesc = origDesc;
            return;
        }
    }
    g_trackedSamplers.push_back(TrackedSampler { dev, origDesc, handle });
}

void TrackCopiedSamplerLocked(ID3D12Device* dev, SIZE_T srcPtr, SIZE_T dstPtr)
{
    for (size_t i = 0; i < g_trackedSamplers.size(); ++i)
    {
        if (g_trackedSamplers[i].cpuHandle.ptr == srcPtr)
        {
            const D3D12_SAMPLER_DESC orig = g_trackedSamplers[i].origDesc;
            TrackSamplerHandleLocked(dev, orig, D3D12_CPU_DESCRIPTOR_HANDLE { dstPtr });
            return;
        }
    }
}

void STDMETHODCALLTYPE hkCreateSampler(ID3D12Device* dev, const D3D12_SAMPLER_DESC* pDesc,
                                       D3D12_CPU_DESCRIPTOR_HANDLE destDescriptor)
{
    if (pDesc != nullptr && dev != nullptr && IsSceneTextureSampler(*pDesc))
    {
        D3D12_SAMPLER_DESC biased = *pDesc;
        {
            std::lock_guard lock(g_samplerMutex);
            TrackSamplerHandleLocked(dev, *pDesc, destDescriptor);
            const float curBias = g_appliedMipBias.load(std::memory_order_relaxed);
            if (std::fabs(curBias) >= 0.001f)
                biased.MipLODBias = CombineMipLODBias(pDesc->MipLODBias, curBias);
        }
        o_CreateSampler(dev, &biased, destDescriptor);
        return;
    }
    o_CreateSampler(dev, pDesc, destDescriptor);
}

void STDMETHODCALLTYPE hkCopyDescriptorsSimple(ID3D12Device* dev, UINT numDescriptors,
                                               D3D12_CPU_DESCRIPTOR_HANDLE destDescriptorRangeStart,
                                               D3D12_CPU_DESCRIPTOR_HANDLE srcDescriptorRangeStart,
                                               D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType)
{
    o_CopyDescriptorsSimple(dev, numDescriptors, destDescriptorRangeStart, srcDescriptorRangeStart,
                            descriptorHeapsType);
    if (descriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && dev != nullptr && numDescriptors > 0)
    {
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        std::lock_guard lock(g_samplerMutex);
        for (UINT i = 0; i < numDescriptors; ++i)
        {
            TrackCopiedSamplerLocked(dev, srcDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * inc,
                                     destDescriptorRangeStart.ptr + static_cast<SIZE_T>(i) * inc);
        }
    }
}

void STDMETHODCALLTYPE hkCopyDescriptors(ID3D12Device* dev, UINT numDestDescriptorRanges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* pDestDescriptorRangeStarts,
                                         const UINT* pDestDescriptorRangeSizes, UINT numSrcDescriptorRanges,
                                         const D3D12_CPU_DESCRIPTOR_HANDLE* pSrcDescriptorRangeStarts,
                                         const UINT* pSrcDescriptorRangeSizes,
                                         D3D12_DESCRIPTOR_HEAP_TYPE descriptorHeapsType)
{
    o_CopyDescriptors(dev, numDestDescriptorRanges, pDestDescriptorRangeStarts, pDestDescriptorRangeSizes,
                      numSrcDescriptorRanges, pSrcDescriptorRangeStarts, pSrcDescriptorRangeSizes, descriptorHeapsType);
    if (descriptorHeapsType == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER && dev != nullptr &&
        pDestDescriptorRangeStarts != nullptr && pSrcDescriptorRangeStarts != nullptr && numDestDescriptorRanges > 0 &&
        numSrcDescriptorRanges > 0)
    {
        const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        std::lock_guard lock(g_samplerMutex);
        UINT dr = 0, di = 0, sr = 0, si = 0;
        while (dr < numDestDescriptorRanges && sr < numSrcDescriptorRanges)
        {
            const UINT dCount = (pDestDescriptorRangeSizes != nullptr) ? pDestDescriptorRangeSizes[dr] : 1u;
            const UINT sCount = (pSrcDescriptorRangeSizes != nullptr) ? pSrcDescriptorRangeSizes[sr] : 1u;
            if (di >= dCount)
            {
                ++dr;
                di = 0;
                continue;
            }
            if (si >= sCount)
            {
                ++sr;
                si = 0;
                continue;
            }
            TrackCopiedSamplerLocked(dev, pSrcDescriptorRangeStarts[sr].ptr + static_cast<SIZE_T>(si) * inc,
                                     pDestDescriptorRangeStarts[dr].ptr + static_cast<SIZE_T>(di) * inc);
            ++di;
            ++si;
        }
    }
}

HRESULT WINAPI hkD3D12CreateDevice(IUnknown* adapter, D3D_FEATURE_LEVEL minLevel, REFIID riid, void** ppDevice)
{
    const HRESULT hr = o_D3D12CreateDevice(adapter, minLevel, riid, ppDevice);
    if (SUCCEEDED(hr) && ppDevice != nullptr && *ppDevice != nullptr)
    {
        ComPtr<ID3D12Device> dev;
        if (riid == __uuidof(ID3D12Device))
            dev = static_cast<ID3D12Device*>(*ppDevice);
        else
            static_cast<IUnknown*>(*ppDevice)->QueryInterface(IID_PPV_ARGS(&dev));
        if (dev)
        {
            HookDevice(dev.Get());
            bridge::fsr2::EnsureLoaded();
        }
    }
    return hr;
}

void ApplyBias(float desiredBias)
{
    if (o_CreateSampler == nullptr)
        return;
    // Lock-free fast path on steady-state frames
    if (std::fabs(desiredBias - g_appliedMipBias.load(std::memory_order_relaxed)) < 0.001f)
        return;

    std::lock_guard lock(g_samplerMutex);
    if (std::fabs(desiredBias - g_appliedMipBias.load(std::memory_order_relaxed)) < 0.001f)
        return;
    g_appliedMipBias.store(desiredBias, std::memory_order_release);
    for (const auto& entry : g_trackedSamplers)
    {
        if (entry.dev == nullptr)
            continue;
        D3D12_SAMPLER_DESC d = entry.origDesc;
        d.MipLODBias = CombineMipLODBias(entry.origDesc.MipLODBias, desiredBias);
        o_CreateSampler(entry.dev, &d, entry.cpuHandle);
    }
    BRIDGE_LOG_INFO("Updated automatic texture MipLODBias to %.3f across %zu scene samplers", desiredBias,
                    g_trackedSamplers.size());
}
} // namespace

void InstallD3D12DeviceHook()
{
    if (g_createDeviceHooked.exchange(true, std::memory_order_acq_rel))
        return;

    HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
        d3d12Mod = LoadLibraryW(L"d3d12.dll");
    if (d3d12Mod == nullptr)
    {
        g_createDeviceHooked.store(false, std::memory_order_release);
        return;
    }

    o_D3D12CreateDevice = reinterpret_cast<D3D12CreateDeviceFn>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"));
    if (o_D3D12CreateDevice == nullptr)
    {
        g_createDeviceHooked.store(false, std::memory_order_release);
        return;
    }

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_D3D12CreateDevice), hkD3D12CreateDevice);
    if (DetourTransactionCommit() != NO_ERROR)
        g_createDeviceHooked.store(false, std::memory_order_release);
}

void HookDevice(ID3D12Device* dev)
{
    if (dev == nullptr || g_deviceHooked.exchange(true, std::memory_order_acq_rel))
        return;

    auto** vtbl = *reinterpret_cast<void***>(dev);
    o_CreateSampler = reinterpret_cast<CreateSamplerFn>(vtbl[22]);
    o_CopyDescriptors = reinterpret_cast<CopyDescriptorsFn>(vtbl[23]);
    o_CopyDescriptorsSimple = reinterpret_cast<CopyDescriptorsSimpleFn>(vtbl[24]);

    DetourTransactionBegin();
    DetourUpdateThread(GetCurrentThread());
    DetourAttach(reinterpret_cast<PVOID*>(&o_CreateSampler), hkCreateSampler);
    DetourAttach(reinterpret_cast<PVOID*>(&o_CopyDescriptors), hkCopyDescriptors);
    DetourAttach(reinterpret_cast<PVOID*>(&o_CopyDescriptorsSimple), hkCopyDescriptorsSimple);
    if (DetourTransactionCommit() == NO_ERROR)
        BRIDGE_LOG_INFO("Installed automatic MipLODBias hooks on ID3D12Device sampler vtable");
    else
        g_deviceHooked.store(false, std::memory_order_release);
}

void Update(uint32_t renderWidth, uint32_t displayWidth)
{
    ApplyBias(ComputeMipLODBias(renderWidth, displayWidth));
}

void Reset()
{
    ApplyBias(0.0f);
}
} // namespace bridge::mip_bias

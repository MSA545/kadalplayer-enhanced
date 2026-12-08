// RTX Video SDK NGX wrapper for D3D12 - combined VSR + TrueHDR.
//
// The NVIDIA SDK ships an MSVC-only static import library (nvsdk_ngx_s.lib)
// which the project's zig (lld-link) toolchain cannot link, so the NGX Core
// DLL loaded from the NVIDIA driver store is driven manually at runtime.
//
// Feature DLLs (nvngx_vsr.dll, nvngx_truehdr.dll) must be colocated with the
// executable; the NGX Core loads them at Init (the official samples do this).
// Copy bin/Windows/x64/rel/nvngx_vsr.dll and nvngx_truehdr.dll next to
// nvdec_present_probe.exe before running with --upscale / --truehdr.
//
// ABI note: the header declares overloaded virtual Set()/Get() members. The
// official samples call them through the MSVC virtual interface; zig x64
// (Itanium) cannot do this directly. Parameter Set/Get is driven through an
// explicit MSVC-layout vtable (exactly the layout the NVIDIA SDK code uses).
// The SDK-side function exports are reached via GetProcAddress.
//
// License: NVIDIA proprietary - NVIDIA_RTX_Video_SDK_License.pdf. Acceptance of
// the EULA and any distribution/use decision are the user's responsibility.

#pragma once

#include <d3d12.h>
#include <windows.h>
#include <cstdint>
#include <string>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs_vsr.h>
#include <nvsdk_ngx_defs_truehdr.h>

class RtlNGX {
    struct Params {
        struct VTable {
            void (*Set_void_ptr)(void*, const char*, void*);
            void (*Set_d3d12_resource)(void*, const char*, ID3D12Resource*);
            void (*Set_d3d11_resource)(void*, const char*, ID3D11Resource*);
            void (*Set_int)(void*, const char*, int);
            void (*Set_uint)(void*, const char*, unsigned int);
            void (*Set_double)(void*, const char*, double);
            void (*Set_float)(void*, const char*, float);
            void (*Set_ull)(void*, const char*, unsigned long long);
            int (*Get_void_ptr)(const void*, const char*, void**);
            int (*Get_d3d12_resource)(const void*, const char*, ID3D12Resource**);
            int (*Get_d3d11_resource)(const void*, const char*, ID3D11Resource**);
            int (*Get_int)(const void*, const char*, int*);
            int (*Get_uint)(const void*, const char*, unsigned int*);
            int (*Get_double)(const void*, const char*, double*);
            int (*Get_float)(const void*, const char*, float*);
            int (*Get_ull)(const void*, const char*, unsigned long long*);
            void (*Reset)(void*);
        };
    };
public:
    using ResultFn       = int (*)(unsigned long long, const wchar_t*, ID3D12Device*, const void*, unsigned int);
    using GetCapFn       = int (*)(NVSDK_NGX_Parameter**);
    using GetScratchFn   = int (*)(NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, size_t*);
    using CreateFn       = int (*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, const NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using EvalFn         = int (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
    using DestroyParamsFn = int (*)(NVSDK_NGX_Parameter*);
    using ShutdownFn     = int (*)(ID3D12Device*, unsigned int*);
    using ReleaseFeatureFn = int (*)(NVSDK_NGX_Handle*);

    // Load the NGX Core DLL from the NVIDIA driver store (registry path).
    bool load() {
        auto folder = registryFullPath();
        if (folder.empty()) {
            std::fprintf(stderr, "RTX NGX: cannot read NGXCore registry path (HKLM\\SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore)\n");
            return false;
        }
        const wchar_t* candidates[] = { L"_nvngx.dll", L"nvngx.dll" };
        for (const wchar_t* name : candidates) {
            auto path = folder + L"\\" + name;
            dll = LoadLibraryW(path.c_str());
            if (dll) break;
        }
        if (!dll) {
            std::fprintf(stderr, "RTX NGX: could not load NGX Core DLL from %ls (tried _nvngx.dll, nvngx.dll)\n", folder.c_str());
            return false;
        }
        initFn = (ResultFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_Init");
        getCapFn = (GetCapFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_GetCapabilityParameters");
        getScratchFn = (GetScratchFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_GetScratchBufferSize");
        createFn = (CreateFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_CreateFeature");
        evalFn = (EvalFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_EvaluateFeature");
        destroyParamsFn = (DestroyParamsFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_DestroyParameters");
        shutdownFn = (ShutdownFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_Shutdown1");
        releaseFeatureFn = (ReleaseFeatureFn)GetProcAddress(dll, "NVSDK_NGX_D3D12_ReleaseFeature");
        if (!initFn || !getCapFn || !getScratchFn || !createFn || !evalFn || !destroyParamsFn
            || !shutdownFn || !releaseFeatureFn) {
            std::fprintf(stderr, "RTX NGX: missing required NGX Core exports\n");
            FreeLibrary(dll); dll = nullptr; return false;
        }
        return true;
    }

    // Set up the SDK plus the requested features. Features that are unavailable
    // or cannot be created are degraded (reported as disabled via vsrOut /
    // truehdrOut) instead of failing the whole init, so the caller can play
    // SDR without RTX features. Returns false only when the SDK itself is
    // unusable or no feature could be created.
    bool init(ID3D12Device* device, ID3D12CommandQueue* queue, const wchar_t* appPath,
              bool vsrRequested, bool truehdrRequested,
              bool* vsrOut, bool* truehdrOut) {
        m_device = device;
        m_device->AddRef();
        m_queue = queue;
        m_queue->AddRef();
        m_vsrEnabled = false;
        m_truehdrEnabled = false;
        m_ngxInited = false;
        m_slot = 0;
        m_allocFence[0] = m_allocFence[1] = 0;
        for (int i = 0; i < 2; ++i) {
            if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&m_allocators[i])))) {
                std::fprintf(stderr, "RTX NGX: CreateCommandAllocator failed\n"); return fail();
            }
        }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, m_allocators[0], nullptr, IID_PPV_ARGS(&m_list)))) { std::fprintf(stderr, "RTX NGX: CreateCommandList failed\n"); return fail(); }
        if (FAILED(m_list->Close())) { std::fprintf(stderr, "RTX NGX: Close failed\n"); return fail(); }
        if (FAILED(m_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&m_fence)))) { std::fprintf(stderr, "RTX NGX: CreateFence failed\n"); return fail(); }
        m_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!m_event) { std::fprintf(stderr, "RTX NGX: CreateEvent failed\n"); return fail(); }
        const wchar_t* path = (appPath && *appPath) ? appPath : L".";
        if (initFn(0, path, device, nullptr, NVSDK_NGX_Version_API) != 1) {
            std::fprintf(stderr, "RTX NGX: NVSDK_NGX_D3D12_Init failed\n");
            return fail();
        }
        m_ngxInited = true;
        if (getCapFn(&m_params) != 1) {
            std::fprintf(stderr, "RTX NGX: GetCapabilityParameters failed\n");
            return fail();
        }
        // Per-feature availability, degraded (not fatal) per feature
        bool vsr = vsrRequested;
        if (vsr) {
            int available = 0;
            int vsrGet = paramGetInt(m_params, "VSR.Available", &available);
            size_t byteSize = 0;
            bool ok = (vsrGet == 1 && available)
                      && getScratchFn(NVSDK_NGX_Feature_VSR, m_params, &byteSize) == 1
                      && byteSize == 0;
            if (!ok) {
                std::fprintf(stderr, "RTX NGX: VSR unavailable on this system (Get=%d, VSR.Available=%d) - VSR disabled\n", vsrGet, available);
                vsr = false;
            }
        }
        bool truehdr = truehdrRequested;
        if (truehdr) {
            int available = 0;
            int truehdrGet = paramGetInt(m_params, "TrueHDR.Available", &available);
            size_t byteSize = 0;
            bool ok = (truehdrGet == 1 && available)
                      && getScratchFn(NVSDK_NGX_Feature_TrueHDR, m_params, &byteSize) == 1
                      && byteSize == 0;
            if (!ok) {
                std::fprintf(stderr, "RTX NGX: TrueHDR unavailable on this system (Get=%d, TrueHDR.Available=%d) - TrueHDR disabled\n", truehdrGet, available);
                truehdr = false;
            }
        }
        m_vsrEnabled = vsr;
        m_truehdrEnabled = truehdr;
        if (vsrOut) *vsrOut = vsr;
        if (truehdrOut) *truehdrOut = truehdr;
        if (!vsr && !truehdr) {
            std::fprintf(stderr, "RTX NGX: no available features - continuing without RTX features\n");
            return fail();
        }
        paramSetUint(m_params, "CreationNodeMask", 1);
        paramSetUint(m_params, "VisibilityNodeMask", 1);
        if (FAILED(m_allocators[0]->Reset())) { std::fprintf(stderr, "RTX NGX: allocator Reset failed\n"); return fail(); }
        if (FAILED(m_list->Reset(m_allocators[0], nullptr))) { std::fprintf(stderr, "RTX NGX: list Reset failed\n"); return fail(); }
        // create the still-enabled features on the same open list, mirroring the official dx12_api_impl
        if (vsr) {
            if (createFn(m_list, NVSDK_NGX_Feature_VSR, m_params, &m_vsrFeature) != 1) {
                std::fprintf(stderr, "RTX NGX: create VSR feature failed - VSR disabled\n");
                m_vsrEnabled = false; if (vsrOut) *vsrOut = false; m_vsrFeature = nullptr;
            }
        }
        if (truehdr) {
            if (createFn(m_list, NVSDK_NGX_Feature_TrueHDR, m_params, &m_truehdrFeature) != 1) {
                std::fprintf(stderr, "RTX NGX: create TrueHDR feature failed - TrueHDR disabled\n");
                m_truehdrEnabled = false; if (truehdrOut) *truehdrOut = false; m_truehdrFeature = nullptr;
            }
        }
        if (!m_vsrEnabled && !m_truehdrEnabled) {
            std::fprintf(stderr, "RTX NGX: no features created - continuing without RTX features\n");
            m_list->Close();
            return fail();
        }
        if (FAILED(m_list->Close())) { std::fprintf(stderr, "RTX NGX: feature-create Close failed\n"); return fail(); }
        ID3D12CommandList* lists[] = { m_list };
        m_queue->ExecuteCommandLists(1, lists);
        // CPU-side drain: the init command list must finish on the GPU before the
        // allocator is Reset by the first evaluateChain - a queue-side Wait would
        // not block the CPU and Reset() would then be D3D12 UB.
        ++m_fenceValue;
        if (FAILED(m_queue->Signal(m_fence, m_fenceValue))) { std::fprintf(stderr, "RTX NGX: drain Signal failed\n"); return fail(); }
        if (FAILED(m_fence->SetEventOnCompletion(m_fenceValue, m_event))) { std::fprintf(stderr, "RTX NGX: drain event failed\n"); return fail(); }
        const DWORD drainWait = WaitForSingleObject(m_event, 5000);
        if (drainWait != WAIT_OBJECT_0) { std::fprintf(stderr, "RTX NGX: drain wait timed out (%lu)\n", drainWait); return fail(); }
        initialized = true;
        return true;
    }

    // Evaluate the chained pipeline in one command list:
    //   VSR (if enabled): input (srcW x srcH, UNORM) -> vsrOutput (dstW x dstH, UNORM)
    //   TrueHDR (if enabled): (vsrOutput or input) -> hdrOutput (dstW x dstH, R10G10B10A2_UNORM)
    // Returns false on any failure.
    bool evaluateChain(ID3D12Resource* input, ID3D12Resource* vsrOutput, ID3D12Resource* hdrOutput,
                       unsigned int srcW, unsigned int srcH,
                       unsigned int dstW, unsigned int dstH,
                       int qualityLevel,
                       unsigned int contrast, unsigned int saturation,
                       unsigned int middleGray, unsigned int maxLuminance,
                       ID3D12Fence* inputReadyFence, UINT64 inputReadyValue) {
        if (!initialized) return false;
        const unsigned int slot = m_slot;
        m_slot ^= 1u;
        if (m_allocFence[slot] > 0 && m_fence->GetCompletedValue() < m_allocFence[slot]) {
            if (FAILED(m_fence->SetEventOnCompletion(m_allocFence[slot], m_event))) return false;
            DWORD waitResult = WaitForSingleObject(m_event, 5000);
            if (waitResult != WAIT_OBJECT_0) {
                std::fprintf(stderr, "RTX NGX: allocator fence wait timed out (%lu)\n", waitResult);
                return false;
            }
        }
        // Wait on GPU for CUDA output texture before NGX reads it
        if (inputReadyFence && FAILED(m_queue->Wait(inputReadyFence, inputReadyValue))) return false;
        if (FAILED(m_allocators[slot]->Reset())) return false;
        if (FAILED(m_list->Reset(m_allocators[slot], nullptr))) return false;
        ID3D12Resource* vsrInput = input;
        unsigned int vsrSrcW = srcW, vsrSrcH = srcH;
        if (m_vsrEnabled) {
            paramSetD3d12Resource(m_params, "Input1", input);
            paramSetD3d12Resource(m_params, "Output", vsrOutput);
            paramSetUint(m_params, "Rect.X", 0);
            paramSetUint(m_params, "Rect.Y", 0);
            paramSetUint(m_params, "Rect.W", srcW);
            paramSetUint(m_params, "Rect.H", srcH);
            paramSetUint(m_params, "OutRect.X", 0);
            paramSetUint(m_params, "OutRect.Y", 0);
            paramSetUint(m_params, "OutRect.W", dstW);
            paramSetUint(m_params, "OutRect.H", dstH);
            paramSetUint(m_params, "VSR.QualityLevel", (unsigned int)qualityLevel);
            if (evalFn(m_list, m_vsrFeature, m_params, nullptr) != 1) { m_list->Close(); return false; }
            vsrInput = vsrOutput;
            vsrSrcW = dstW;
            vsrSrcH = dstH;
        }
        if (m_truehdrEnabled) {
            paramSetD3d12Resource(m_params, "Input1", vsrInput);
            paramSetD3d12Resource(m_params, "Output", hdrOutput);
            paramSetUint(m_params, "TrueHDR.InLeft", 0);
            paramSetUint(m_params, "TrueHDR.InTop", 0);
            paramSetUint(m_params, "TrueHDR.InRight", vsrSrcW);
            paramSetUint(m_params, "TrueHDR.InBottom", vsrSrcH);
            paramSetUint(m_params, "TrueHDR.OutLeft", 0);
            paramSetUint(m_params, "TrueHDR.OutTop", 0);
            paramSetUint(m_params, "TrueHDR.OutRight", dstW);
            paramSetUint(m_params, "TrueHDR.OutBottom", dstH);
            paramSetUint(m_params, "TrueHDR.Contrast", contrast);
            paramSetUint(m_params, "TrueHDR.Saturation", saturation);
            paramSetUint(m_params, "TrueHDR.MiddleGray", middleGray);
            paramSetUint(m_params, "TrueHDR.MaxLuminance", maxLuminance);
            if (evalFn(m_list, m_truehdrFeature, m_params, nullptr) != 1) { m_list->Close(); return false; }
        }
        if (FAILED(m_list->Close())) return false;
        ID3D12CommandList* lists[] = { m_list };
        m_queue->ExecuteCommandLists(1, lists);
        ++m_fenceValue;
        if (FAILED(m_queue->Signal(m_fence, m_fenceValue))) return false;
        m_allocFence[slot] = m_fenceValue;
        return true;
    }

    void release() {
        // mirror the official wrapper's ReleaseFeature: signal + wait for the queue
        // to fully drain before touching NGX. Bounded + HRESULT-checked like the
        // init/allocator drains so a failed event arm or GPU hang cannot block exit.
        if (m_queue && m_fence && m_event) {
            ++m_fenceValue;
            if (!FAILED(m_queue->Signal(m_fence, m_fenceValue))) {
                if (m_fence->GetCompletedValue() < m_fenceValue) {
                    if (FAILED(m_fence->SetEventOnCompletion(m_fenceValue, m_event))) {
                        std::fprintf(stderr, "RTX NGX: release event arm failed\n");
                    } else {
                        const DWORD drainWait = WaitForSingleObject(m_event, 5000);
                        if (drainWait != WAIT_OBJECT_0) {
                            std::fprintf(stderr, "RTX NGX: release drain wait timed out (%lu)\n", drainWait);
                        }
                    }
                }
            }
        }
        if (m_vsrFeature) { releaseFeatureFn(m_vsrFeature); m_vsrFeature = nullptr; }
        if (m_truehdrFeature) { releaseFeatureFn(m_truehdrFeature); m_truehdrFeature = nullptr; }
        if (m_device) { if (m_ngxInited) { unsigned int remaining = 0; shutdownFn(m_device, &remaining); m_ngxInited = false; } m_device->Release(); m_device = nullptr; }
        if (m_params) { destroyParamsFn(m_params); m_params = nullptr; }
        if (m_list) { m_list->Release(); m_list = nullptr; }
        for (int i = 0; i < 2; ++i) { if (m_allocators[i]) { m_allocators[i]->Release(); m_allocators[i] = nullptr; } m_allocFence[i] = 0; }
        if (m_queue) m_queue->Release(); m_queue = nullptr;
        if (m_fence) { m_fence->Release(); m_fence = nullptr; }
        if (m_event) { CloseHandle(m_event); m_event = nullptr; }
        if (dll) { FreeLibrary(dll); dll = nullptr; }
        initFn = nullptr; getCapFn = nullptr; getScratchFn = nullptr;
        createFn = nullptr; evalFn = nullptr; destroyParamsFn = nullptr;
        shutdownFn = nullptr; releaseFeatureFn = nullptr;
        initialized = false;
        m_ngxInited = false;
        m_vsrEnabled = false;
        m_truehdrEnabled = false;
    }

private:
    static std::wstring registryFullPath() {
        HKEY hKey{};
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            return {};
        wchar_t path[MAX_PATH * 4]{};
        DWORD size = sizeof(path);
        if (RegQueryValueExW(hKey, L"FullPath", nullptr, nullptr, reinterpret_cast<LPBYTE>(path), &size) != ERROR_SUCCESS) {
            RegCloseKey(hKey); return {};
        }
        RegCloseKey(hKey);
        size /= sizeof(wchar_t);
        while (size > 0 && path[size - 1] == L'\0') --size;
        return std::wstring(path, size);
    }

    static inline Params::VTable* paramsVtable(const void* obj) {
        return reinterpret_cast<Params::VTable*>(*reinterpret_cast<void**>(const_cast<void*>(obj)));
    }

    static inline void paramSetUint(const void* obj, const char* name, unsigned int value) {
        auto* vt = paramsVtable(obj);
        vt->Set_uint(const_cast<void*>(obj), name, value);
    }

    static inline void paramSetD3d12Resource(const void* obj, const char* name, ID3D12Resource* r) {
        auto* vt = paramsVtable(obj);
        vt->Set_d3d12_resource(const_cast<void*>(obj), name, r);
    }

    static inline int paramGetInt(const void* obj, const char* name, int* out) {
        auto* vt = paramsVtable(obj);
        return vt->Get_int(obj, name, out);
    }

    bool fail() {
        release();
        return false;
    }

    HMODULE dll{};
    ResultFn initFn{}; GetCapFn getCapFn{}; GetScratchFn getScratchFn{};
    CreateFn createFn{}; EvalFn evalFn{}; DestroyParamsFn destroyParamsFn{};
    ShutdownFn shutdownFn{}; ReleaseFeatureFn releaseFeatureFn{};

    ID3D12Device* m_device{};
    ID3D12CommandQueue* m_queue{};
    ID3D12CommandAllocator* m_allocators[2]{};
    UINT64 m_allocFence[2]{};
    unsigned int m_slot{};
    ID3D12GraphicsCommandList* m_list{};
    ID3D12Fence* m_fence{};
    HANDLE m_event{};
    UINT64 m_fenceValue{};
    NVSDK_NGX_Parameter* m_params{};
    NVSDK_NGX_Handle* m_vsrFeature{};
    NVSDK_NGX_Handle* m_truehdrFeature{};
    bool initialized{};
    bool m_ngxInited{};
    bool m_vsrEnabled{};
    bool m_truehdrEnabled{};
};

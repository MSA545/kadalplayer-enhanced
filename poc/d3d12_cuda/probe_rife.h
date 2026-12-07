#pragma once

struct RifeState {
    // ORT device-tensor RIFE session (native device path, Gate 5)
    HMODULE ortH{};
    HMODULE cudnnH{};
    const OrtApiBase* base{};
    const OrtApi* api{};
    OrtEnv* env{};
    OrtSessionOptions* sessionOptions{};
    OrtSession* session{};
    OrtMemoryInfo* memInfo{};
    // CUDA buffers (device-side)
    CUdeviceptr currentBuf{};   // 3*H*W fp32 -> latest NV12 frame converted
    CUdeviceptr prevBuf{};      // 3*H*W fp32 -> previous frame (after inference)
    CUdeviceptr packBuf{};      // 7*H*W fp32 -> packed [1,7,H,W] model input
    CUdeviceptr outBuf{};       // 3*H*W fp32 -> inference output (interp frame)
    // nv12_rgb kernels (from nv12_rgb.ptx)
    CUmodule module{};
    CUfunction nv12ToRgbFloat{};
    CUfunction packPrevCurrent{};
    CUfunction copyPrevFromCurrent{};
    CUfunction rgbFloatToRgba8{};
    CUfunction rgbFloatToRgba10{};
    CUmodule p016FloatModule{};
    CUfunction p016ToRgbFloat{};
    // Model input value (persistent; packBuf content rewritten per frame)
    OrtValue* inputValue{};
    OrtValue* outputValue{};
    // Bookkeeping
    unsigned int width=0, height=0;
    size_t npix=0;
    bool hasPrevFrame=false;
    int64_t prevFramePts=-1;
    bool initialized=false;
    bool ortTimedOut=false;
    unsigned long long inferredFrames=0;
};
static bool initRife(RifeState& r,const NvApi& api,unsigned int width,unsigned int height,unsigned int bitDepthMinus8,int cudaDeviceId,const std::filesystem::path& repoPath){
    if(!loadPtxFile(api, repoPath / L"poc" / L"d3d12_cuda" / L"nv12_rgb.ptx", &r.module, "Load RIFE CUDA PTX")) return false;
    if(!cuok(api.getFunction(&r.nv12ToRgbFloat, r.module, "nv12_to_rgb_float"), "Get nv12_to_rgb_float")) return false;
    if(!cuok(api.getFunction(&r.packPrevCurrent, r.module, "pack_prev_current"), "Get pack_prev_current")) return false;
    if(!cuok(api.getFunction(&r.copyPrevFromCurrent, r.module, "copy_prev_from_current"), "Get copy_prev_from_current")) return false;
    if(!cuok(api.getFunction(&r.rgbFloatToRgba8, r.module, "rgb_float_to_rgba8"), "Get rgb_float_to_rgba8")) return false;
    // Native 10-bit path: p016 -> RGB float for inference + float -> 10-bit RGBA for display
    r.rgbFloatToRgba10 = 0; r.p016ToRgbFloat = 0; r.p016FloatModule = 0;
    if(bitDepthMinus8==2){
        if(!cuok(api.getFunction(&r.rgbFloatToRgba10, r.module, "rgb_float_to_rgba10"), "Get rgb_float_to_rgba10")) return false;
        if(!loadPtxFile(api, repoPath / L"poc" / L"d3d12_cuda" / L"p016_to_rgb_float.ptx", &r.p016FloatModule, "Load P016->RGB-float PTX")) return false;
        if(!cuok(api.getFunction(&r.p016ToRgbFloat, r.p016FloatModule, "p016_to_rgb_float"), "Get p016_to_rgb_float")) return false;
    }

    const size_t npix = (size_t)width * (size_t)height;
    r.npix = npix; r.width = width; r.height = height;
    const size_t rgbFloatBytes = 3 * npix * sizeof(float);
    const size_t packBytes = 7 * npix * sizeof(float);
    if(!cuok(api.memAlloc(&r.currentBuf, rgbFloatBytes), "cuMemAlloc currentBuf")) return false;
    if(!cuok(api.memAlloc(&r.prevBuf, rgbFloatBytes), "cuMemAlloc prevBuf")) return false;
    if(!cuok(api.memAlloc(&r.packBuf, packBytes), "cuMemAlloc packBuf")) return false;
    if(!cuok(api.memAlloc(&r.outBuf, rgbFloatBytes), "cuMemAlloc outBuf")) return false;

    // ORT native device path (Gate 5) — auto-discover VS root and RIFE model under tools/vs
    std::filesystem::path pluginsDir = repoPath / L"tools" / L"vs" / L"vapoursynth" / L"vapoursynth64" / L"plugins";
    std::error_code vsEc;
    const auto vsBase = repoPath / L"tools" / L"vs";
    if (!std::filesystem::is_directory(pluginsDir, vsEc) && std::filesystem::is_directory(vsBase, vsEc)) {
        for (const auto& e : std::filesystem::directory_iterator(vsBase, vsEc)) {
            auto cand = e.path() / L"vapoursynth64" / L"plugins";
            if (e.is_directory() && std::filesystem::is_directory(cand, vsEc)) { pluginsDir = cand; break; }
        }
    }
    const auto vsortDir = pluginsDir / L"vsort";
    const auto vsmlrtDir = pluginsDir / L"vsmlrt-cuda";
    // Keep vsmlrtDir as the DLL directory for the whole run: ORT's CUDA EP loads
    // cudnn64_9.dll by name at first inference, so this must not be restored to
    // the FFmpeg directory mid-run (verified: restoring stalls the first RIFE run).
    SetDllDirectoryW(vsmlrtDir.c_str());
    r.cudnnH = LoadLibraryW((vsmlrtDir / L"cudnn64_9.dll").c_str());
    if (!r.cudnnH) std::fprintf(stderr, "cudnn preload FAILED: %lu\n", GetLastError());
    const auto dllPath = vsortDir / L"onnxruntime.dll";
    HMODULE h = LoadLibraryW(dllPath.c_str());
    if (!h) { std::fprintf(stderr, "Unable to load ORT: %ls\n", dllPath.c_str()); return false; }
    r.ortH = h;
    auto p_GetApiBase = loadProc<decltype(&OrtGetApiBase)>(h, "OrtGetApiBase");
    if (!p_GetApiBase) { std::fprintf(stderr, "OrtGetApiBase not found\n"); return false; }
    const OrtApiBase* base = p_GetApiBase();
    r.base = base;
    r.api = base->GetApi(32);
    if (!r.api) { std::fprintf(stderr, "GetApi(32) returned NULL\n"); return false; }
    const OrtApi* ortapi = r.api;
    std::printf("ORT version: %s (GetApi(32) OK)\n", base->GetVersionString());

    OrtStatus* status = nullptr;
    status = ortapi->CreateEnv(ORT_LOGGING_LEVEL_WARNING, "rife_probe", &r.env);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CreateEnv FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);

    status = ortapi->CreateSessionOptions(&r.sessionOptions);
    if (status) ortapi->ReleaseStatus(status);

    // Register CUDA EP explicitly: bundled ORT auto-load of the EP DLL fails on this distro.
    // ORT 1.32 internally narrows the EP library path to ANSI ACP, so convert to 8.3 short path
    // when available (or preload + bare filename if 8.3 names are disabled) for non-ASCII install dirs.
    const auto cudaEpFull = vsortDir / L"onnxruntime_providers_cuda.dll";
    std::wstring cudaEpArg = cudaEpFull.wstring();
    auto fitsAcp = [](const std::wstring& w) {
        BOOL usedDefault = FALSE;
        const int len = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, w.c_str(), -1, nullptr, 0, nullptr, &usedDefault);
        return len > 0 && !usedDefault;
    };
    if (!fitsAcp(cudaEpArg)) {
        wchar_t shortBuf[MAX_PATH]{};
        if (DWORD n = GetShortPathNameW(cudaEpArg.c_str(), shortBuf, MAX_PATH); n > 0 && n < MAX_PATH) {
            cudaEpArg.assign(shortBuf, n);
        }
    }
    struct DosDevGuard {
        std::wstring name;
        ~DosDevGuard() { if (!name.empty()) DefineDosDeviceW(DDD_REMOVE_DEFINITION, name.c_str(), nullptr); }
    } dosGuard;
    if (!fitsAcp(cudaEpArg)) {
        const std::wstring devName = L"KadalOrt_" + std::to_wstring(GetCurrentProcessId());
        if (DefineDosDeviceW(0, devName.c_str(), vsortDir.c_str())) {
            dosGuard.name = devName;
            cudaEpArg = L"\\\\.\\" + devName + L"\\onnxruntime_providers_cuda.dll";
        }
    }
    status = ortapi->RegisterExecutionProviderLibrary(r.env, "CUDAExecutionProvider", cudaEpArg.c_str());
    if (status && ortapi->GetErrorCode(status) != ORT_OK) {
        std::fprintf(stderr, "RegisterExecutionProviderLibrary(CUDA) FAILED: %s\n", ortapi->GetErrorMessage(status));
        ortapi->ReleaseStatus(status);
        return false;
    }
    if (status) ortapi->ReleaseStatus(status);

    OrtCUDAProviderOptions cuda{};
    cuda.device_id = cudaDeviceId;
    status = ortapi->SessionOptionsAppendExecutionProvider_CUDA(r.sessionOptions, &cuda);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CUDA EP FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);

    std::filesystem::path modelFull = pluginsDir / L"models" / L"rife_v2" / L"rife_v4.25.onnx";
    if (!std::filesystem::exists(modelFull, vsEc) && std::filesystem::is_directory(pluginsDir, vsEc)) {
        for (const auto& e : std::filesystem::recursive_directory_iterator(pluginsDir, vsEc)) {
            if (e.is_regular_file() && e.path().extension() == L".onnx" && e.path().filename().wstring().rfind(L"rife_v", 0) == 0) {
                modelFull = e.path(); break;
            }
        }
    }
    status = ortapi->CreateSession(r.env, modelFull.c_str(), r.sessionOptions, &r.session);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CreateSession FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);
    std::printf("RIFE session created (CUDA EP)\n");

    status = ortapi->CreateMemoryInfo_V2("cuda", OrtMemoryInfoDeviceType_GPU, 0x10de /* vendorId */, cudaDeviceId, OrtDeviceMemoryType_DEFAULT, 0, OrtDeviceAllocator, &r.memInfo);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CreateMemoryInfo_V2 FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);

    const int64_t inShape[4] = {1, 7, (int64_t)height, (int64_t)width};
    const size_t inputBytes = (size_t)7 * height * width * sizeof(float);
    status = ortapi->CreateTensorWithDataAsOrtValue(r.memInfo, (void*)r.packBuf, inputBytes, inShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &r.inputValue);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CreateTensorWithDataAsOrtValue FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);

    const int64_t outShape[4] = {1, 3, (int64_t)height, (int64_t)width};
    const size_t outputBytes = (size_t)3 * height * width * sizeof(float);
    status = ortapi->CreateTensorWithDataAsOrtValue(r.memInfo, (void*)r.outBuf, outputBytes, outShape, 4, ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT, &r.outputValue);
    if (status && ortapi->GetErrorCode(status) != ORT_OK) { std::fprintf(stderr, "CreateTensorWithDataAsOrtValue(output) FAILED: %s\n", ortapi->GetErrorMessage(status)); ortapi->ReleaseStatus(status); return false; }
    if (status) ortapi->ReleaseStatus(status);

    r.initialized = true;
    r.hasPrevFrame = false;
    return true;
}

static void cleanupRife(RifeState& r,const NvApi* api){
    const OrtApi* ortapi = r.api;
    if (!r.ortTimedOut) {
        if (r.outputValue && ortapi) { ortapi->ReleaseValue(r.outputValue); r.outputValue = nullptr; }
        if (r.inputValue && ortapi) { ortapi->ReleaseValue(r.inputValue); r.inputValue = nullptr; }
        if (r.memInfo && ortapi) { ortapi->ReleaseMemoryInfo(r.memInfo); r.memInfo = nullptr; }
        if (r.session && ortapi) { ortapi->ReleaseSession(r.session); r.session = nullptr; }
        if (r.sessionOptions && ortapi) { ortapi->ReleaseSessionOptions(r.sessionOptions); r.sessionOptions = nullptr; }
        if (r.env && ortapi) { ortapi->ReleaseEnv(r.env); r.env = nullptr; }
        if (r.ortH) { FreeLibrary(r.ortH); r.ortH = nullptr; }
        if (r.cudnnH) { FreeLibrary(r.cudnnH); r.cudnnH = nullptr; }
        if (r.packBuf && api) { api->memFree(r.packBuf); r.packBuf = 0; }
        if (r.outBuf && api) { api->memFree(r.outBuf); r.outBuf = 0; }
        r.api = nullptr; r.base = nullptr;
    }
    if (r.currentBuf && api) { api->memFree(r.currentBuf); r.currentBuf = 0; }
    if (r.prevBuf && api) { api->memFree(r.prevBuf); r.prevBuf = 0; }
    if (r.module && api) { api->unloadModule(r.module); r.module = 0; }
    if (r.p016FloatModule && api) { api->unloadModule(r.p016FloatModule); r.p016FloatModule = 0; }
    r.p016ToRgbFloat = 0; r.nv12ToRgbFloat = 0; r.packPrevCurrent = 0;
    r.copyPrevFromCurrent = 0; r.rgbFloatToRgba8 = 0; r.rgbFloatToRgba10 = 0;
    r.initialized = false; r.hasPrevFrame = false;
}

// Pack stage (worker thread): prevBuf + currentBuf -> packBuf. Fast GPU submit, no present calls.
static bool packInference(RifeState& r,const NvApi& api,CUstream stream,TimingMetric& packMetric,float timestep){
    unsigned int w=r.width,h=r.height;
    auto packStart = std::chrono::steady_clock::now();
    void* argsPack[] = {&r.prevBuf, &r.currentBuf, &r.packBuf, (void*)&h, (void*)&w, &timestep};
    unsigned int packTotal = 7u * h * w;
    CUresult lr = api.launchKernel(r.packPrevCurrent, (packTotal+255)/256, 1, 1, 256, 1, 1, 0, stream, argsPack, nullptr);
    packMetric.add(std::chrono::steady_clock::now() - packStart);
    if(lr != CUDA_SUCCESS){cuok(lr,"Pack kernel launch");return false;}
    if(!cuok(api.syncStream(stream),"Sync stream after pack kernel")) return false;
    return true;
}

// ORT stage (interp dispatch thread): sentinel-fill + RunAsync + first-interp verify. No swapchain/present calls.
static bool interpRunORT(RifeState& r,const NvApi& api,CUstream stream,TimingMetric& inferenceMetric){
    static bool outVerified = false;
    struct AsyncCtx { std::atomic<int> done{0}; OrtStatus* status{}; };
    auto cb = [](void* user_data, OrtValue** outputs, size_t num_outputs, OrtStatusPtr status) {
        auto* holder = static_cast<std::shared_ptr<AsyncCtx>*>(user_data);
        (*holder)->status = status;
        (*holder)->done.store(1);
        delete holder;
    };
    // Sentinel-fill the first output buffer so the first interp run can be proven to have written it
    if (!outVerified) {
        float sentinel = -777.0f; unsigned int sentinelBits; std::memcpy(&sentinelBits, &sentinel, sizeof(float));
        CUresult msRc = api.memsetD32(r.outBuf, sentinelBits, (size_t)3 * r.height * r.width, stream);
        if (msRc != CUDA_SUCCESS) { cuok(msRc, "Sentinel fill outBuf"); return false; }
        if (!cuok(api.syncStream(stream), "Sync sentinel fill")) return false;
    }
    // ORT RunAsync (device-tensor input -> device-resident output)
    const char* inNames[] = {"input"};
    const char* outNames[] = {"output"};
    const OrtValue* inVals[] = {r.inputValue};
    OrtValue* outVals[1] = {r.outputValue};
    auto asyncCtx = std::make_shared<AsyncCtx>();
    // Callback owns one reference so AsyncCtx outlives this frame on timeout (fixes UAF).
    auto* ctxRef = new std::shared_ptr<AsyncCtx>(asyncCtx);
    OrtStatus* st = nullptr;
    auto stageStart = std::chrono::steady_clock::now();
    st = r.api->RunAsync(r.session, nullptr, inNames, inVals, 1, outNames, 1, outVals, cb, ctxRef);
    if (st && r.api->GetErrorCode(st) != ORT_OK) { delete ctxRef; std::fprintf(stderr, "RunAsync FAILED: %s\n", r.api->GetErrorMessage(st)); r.api->ReleaseStatus(st); return false; }
    if (st) r.api->ReleaseStatus(st);
    for (int i = 0; i < 3000 && !asyncCtx->done.load(); i++) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (!asyncCtx->done.load()) { r.ortTimedOut = true; std::fprintf(stderr, "RunAsync did not complete within timeout\n"); return false; }
    if (asyncCtx->status && r.api->GetErrorCode(asyncCtx->status) != ORT_OK) { std::fprintf(stderr, "RunAsync status: %s\n", r.api->GetErrorMessage(asyncCtx->status)); r.api->ReleaseStatus(asyncCtx->status); return false; }
    if (asyncCtx->status) r.api->ReleaseStatus(asyncCtx->status);
    inferenceMetric.add(std::chrono::steady_clock::now() - stageStart);
    // Verify the GPU-resident output was actually written by ORT (first interp only)
    if (!outVerified) {
        const size_t outBytes = (size_t)3 * r.height * r.width * sizeof(float);
        std::vector<float> hostOut((size_t)3 * r.height * r.width);
        if (!cuok(api.copyDtoH(hostOut.data(), r.outBuf, outBytes), "D2H copy first interp output")) return false;
        size_t finite = 0, changed = 0;
        for (const float v : hostOut) {
            if (std::isfinite(v)) finite++;
            if (v != -777.0f) changed++;
        }
        const size_t npixLocal = (size_t)r.height * r.width;
        double rSum=0,gSum=0,bSum=0; for (size_t i=0;i<npixLocal;++i){ rSum+=hostOut[i]; gSum+=hostOut[npixLocal+i]; bSum+=hostOut[2*npixLocal+i]; }
        std::vector<float> hostPack((size_t)7 * r.height * r.width);
        if (!cuok(api.copyDtoH(hostPack.data(), r.packBuf, (size_t)7 * r.height * r.width * sizeof(float)), "D2H copy pack input")) return false;
        const size_t nPack = (size_t)r.height * r.width;
        double ch0=0,ch1=0,ch2=0,ch3=0,ch4=0,ch5=0,ch6=0;
        for (size_t i=0;i<nPack;++i){ ch0+=hostPack[i]; ch1+=hostPack[nPack+i]; ch2+=hostPack[2*nPack+i]; ch3+=hostPack[3*nPack+i]; ch4+=hostPack[4*nPack+i]; ch5+=hostPack[5*nPack+i]; ch6+=hostPack[6*nPack+i]; }
        std::printf("Pack input mean: prevR=%.3f prevG=%.3f prevB=%.3f currR=%.3f currG=%.3f currB=%.3f timestep=%.3f\n", ch0/nPack, ch1/nPack, ch2/nPack, ch3/nPack, ch4/nPack, ch5/nPack, ch6/nPack);
        std::vector<float> hostCur((size_t)3 * r.height * r.width);
        if (!cuok(api.copyDtoH(hostCur.data(), r.currentBuf, (size_t)3 * r.height * r.width * sizeof(float)), "D2H copy currentBuf")) return false;
        const size_t curNP = (size_t)r.height * r.width;
        double cr=0,cg=0,cb=0; for (size_t i=0;i<curNP;++i){ cr+=hostCur[i]; cg+=hostCur[curNP+i]; cb+=hostCur[2*curNP+i]; }
        std::printf("currentBuf mean: R=%.3f G=%.3f B=%.3f\n", cr/curNP, cg/curNP, cb/curNP);
        std::printf("currentBuf px[0]: R=%.3f G=%.3f B=%.3f\n", hostCur[0], hostCur[curNP], hostCur[2*curNP]);
        double rMean=rSum/npixLocal, gMean=gSum/npixLocal, bMean=bSum/npixLocal;
        const bool ok = (finite == hostOut.size()) && (changed >= (size_t)(0.9 * hostOut.size()));
        std::printf("RIFE output verified (first interp): finite=%zu/%zu changed=%zu/%zu meanR=%.3f meanG=%.3f meanB=%.3f\n", finite, hostOut.size(), changed, hostOut.size(), rMean, gMean, bMean);
        if (!ok) { std::fprintf(stderr, "RIFE output verification FAILED: finite=%zu changed=%zu of %zu\n", finite, changed, hostOut.size()); return false; }
        outVerified = true;
    }
    return true;
}

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <nvrtc.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

template<class T> static T proc(HMODULE m, const char* n) {
    return reinterpret_cast<T>(GetProcAddress(m, n));
}

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "Usage: compile_nvrtc.exe <nvrtc-bin-dir> <cuda-include-dir> <input.cu>\n");
        return 2;
    }
    const std::filesystem::path binDir = argv[1];
    const std::filesystem::path sourcePath = argv[3];
    const auto ptxPath = sourcePath.parent_path() / (sourcePath.stem().string() + ".ptx");
    const auto absoluteBinDir = std::filesystem::absolute(binDir);
    std::filesystem::path builtinsDll, nvrtcDll;
    for (const auto& e : std::filesystem::directory_iterator(absoluteBinDir)) {
        if (!e.is_regular_file()) continue;
        const auto name = e.path().filename().wstring();
        if (name.rfind(L"nvrtc-builtins64_", 0) == 0 && e.path().extension() == L".dll") builtinsDll = e.path();
        else if (name.rfind(L"nvrtc64_", 0) == 0 && e.path().extension() == L".dll") nvrtcDll = e.path();
    }
    HMODULE builtins = builtinsDll.empty() ? nullptr : LoadLibraryExW(builtinsDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!builtins) {
        std::fprintf(stderr, "LoadLibrary NVRTC builtins failed: %lu\n", GetLastError());
        return 4;
    }
    HMODULE dll = nvrtcDll.empty() ? nullptr : LoadLibraryExW(nvrtcDll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) {
        std::fprintf(stderr, "LoadLibrary NVRTC failed: %lu\n", GetLastError());
        FreeLibrary(builtins);
        return 4;
    }
    using CreateProgram = decltype(&nvrtcCreateProgram);
    using CompileProgram = decltype(&nvrtcCompileProgram);
    using GetProgramLogSize = decltype(&nvrtcGetProgramLogSize);
    using GetProgramLog = decltype(&nvrtcGetProgramLog);
    using GetPtxSize = decltype(&nvrtcGetPTXSize);
    using GetPtx = decltype(&nvrtcGetPTX);
    using DestroyProgram = decltype(&nvrtcDestroyProgram);
    using GetErrorString = decltype(&nvrtcGetErrorString);
    auto create = proc<CreateProgram>(dll, "nvrtcCreateProgram");
    auto compile = proc<CompileProgram>(dll, "nvrtcCompileProgram");
    auto getLogSize = proc<GetProgramLogSize>(dll, "nvrtcGetProgramLogSize");
    auto getLog = proc<GetProgramLog>(dll, "nvrtcGetProgramLog");
    auto getPtxSize = proc<GetPtxSize>(dll, "nvrtcGetPTXSize");
    auto getPtx = proc<GetPtx>(dll, "nvrtcGetPTX");
    auto destroy = proc<DestroyProgram>(dll, "nvrtcDestroyProgram");
    auto getErrorString = proc<GetErrorString>(dll, "nvrtcGetErrorString");
    if (!create || !compile || !getLogSize || !getLog || !getPtxSize || !getPtx || !destroy || !getErrorString) {
        std::fprintf(stderr, "A required NVRTC export is missing\n");
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 5;
    }
    std::ifstream input(sourcePath, std::ios::binary);
    if (!input) {
        std::fprintf(stderr, "Cannot read CUDA source: %s\n", sourcePath.string().c_str());
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 6;
    }
    const std::string source((std::istreambuf_iterator<char>(input)), {});
    nvrtcProgram program{};
    nvrtcResult result = create(&program, source.c_str(), sourcePath.filename().string().c_str(), 0, nullptr, nullptr);
    if (result != NVRTC_SUCCESS) {
        std::fprintf(stderr, "nvrtcCreateProgram: %s\n", getErrorString(result));
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 7;
    }
    const std::string includeArg = std::string("-I") + std::filesystem::absolute(argv[2]).string();
    // compute_75: lowest arch CUDA 13 supports; PTX JIT-loads on every RTX (sm_75+).
    const char* options[] = {"--gpu-architecture=compute_75", "--std=c++17", includeArg.c_str()};
    result = compile(program, 3, options);
    size_t logSize = 0;
    getLogSize(program, &logSize);
    if (logSize > 1) {
        std::string log(logSize, '\0');
        getLog(program, log.data());
        std::fputs(log.c_str(), result == NVRTC_SUCCESS ? stdout : stderr);
    }
    if (result != NVRTC_SUCCESS) {
        std::fprintf(stderr, "nvrtcCompileProgram: %s\n", getErrorString(result));
        destroy(&program);
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 8;
    }
    size_t ptxSize = 0;
    result = getPtxSize(program, &ptxSize);
    std::vector<char> ptx(ptxSize);
    if (result == NVRTC_SUCCESS) result = getPtx(program, ptx.data());
    if (result != NVRTC_SUCCESS) {
        std::fprintf(stderr, "NVRTC PTX extraction: %s\n", getErrorString(result));
        destroy(&program);
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 9;
    }
    std::string ptxStr(ptx.data(), ptx.size() > 0 ? ptx.size() - 1 : 0);
    // NVRTC stamps its toolkit PTX ISA (e.g. 9.1 for CUDA 13.1), which blocks older drivers
    // even when kernels only use PTX 7.0 instructions. Clamp header to 7.0 (validated by ptxas).
    const size_t verPos = ptxStr.find(".version ");
    if (verPos != std::string::npos) {
        const size_t lineEnd = ptxStr.find('\n', verPos);
        if (lineEnd != std::string::npos) {
            ptxStr.replace(verPos, lineEnd - verPos, ".version 7.0");
        }
    }
    std::ofstream output(ptxPath, std::ios::binary);
    output.write(ptxStr.data(), static_cast<std::streamsize>(ptxStr.size()));
    if (!output) {
        std::fprintf(stderr, "Cannot write PTX: %s\n", ptxPath.string().c_str());
        destroy(&program);
        FreeLibrary(dll);
        FreeLibrary(builtins);
        return 10;
    }
    std::printf("NVRTC compiled %s -> %s (%zu bytes)\n", sourcePath.string().c_str(), ptxPath.string().c_str(), ptxStr.size());
    destroy(&program);
    FreeLibrary(dll);
    FreeLibrary(builtins);
    return 0;
}

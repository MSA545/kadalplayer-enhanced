#define WIN32_LEAN_AND_MEAN
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>
#include <cuda.h>
#include <cuviddec.h>
#include <nvcuvid.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/bsf.h>
#include <libavutil/error.h>
#include <libavutil/mathematics.h>
#include <libavcodec/avcodec.h>
#include <libswresample/swresample.h>
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/mem.h>
}
#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <vector>
#include <thread>
#include <unordered_map>
#include <utility>
#include <memory>
#include "onnxruntime_c_api.h"
#include "rtx_ngx_wrapper.h"

template<class T> static T loadProc(HMODULE m,const char* n){return reinterpret_cast<T>(GetProcAddress(m,n));}
#define CUDA_STR_INNER(n) #n
#define CUDA_STR(n) CUDA_STR_INNER(n)
#define CUDA_FN(n) const auto p_##n=loadProc<decltype(&n)>(cuda,CUDA_STR(n))
#define CUVID_FN(n) const auto p_##n=loadProc<decltype(&n)>(nvcuvid,CUDA_STR(n))
static bool cuok(CUresult r,const char* at){if(r==CUDA_SUCCESS)return true;std::fprintf(stderr,"%s: CUDA driver error %d\n",at,(int)r);return false;}
static bool hr(HRESULT r,const char* at){if(SUCCEEDED(r))return true;std::fprintf(stderr,"%s: HRESULT 0x%08lx\n",at,(unsigned long)r);return false;}
static std::string avError(int e){char b[AV_ERROR_MAX_STRING_SIZE]{};av_strerror(e,b,sizeof(b));return b;}
#include "probe_color.h"
#include "probe_audio.h"
static std::atomic<bool> windowClosed{false};
static std::atomic<bool> paused{false};
static std::atomic<int> seekRequest{0}; // -1 seek back, +1 seek forward
static std::atomic<bool> resizePending{false};static std::atomic<long long> resizeSize{0};
static const cudaVideoCodec kCodecAV1=static_cast<cudaVideoCodec>(11); // AV1 per ffnvcodec cuviddec.h (VP9=10, AV1=11); bundled nvdec-sdk header predates AV1
static HWND osdHwnd=nullptr;static HFONT osdFont=nullptr;static HBRUSH osdBrush=nullptr;static int osdW=0,osdH=0;
static void positionOsd(HWND owner){if(!osdHwnd)return;if(IsIconic(owner)){ShowWindow(osdHwnd,SW_HIDE);return;}ShowWindow(osdHwnd,SW_SHOWNOACTIVATE);RECT rc{};GetClientRect(owner,&rc);POINT tl{rc.left,rc.top};ClientToScreen(owner,&tl);SetWindowPos(osdHwnd,nullptr,tl.x+rc.right-osdW-16,tl.y+16,0,0,SWP_NOSIZE|SWP_NOACTIVATE);}
static LRESULT CALLBACK osdWndProc(HWND w,UINT m,WPARAM a,LPARAM b){
    if(m==WM_PAINT){wchar_t buf[64]{};GetWindowTextW(w,buf,64);PAINTSTRUCT ps{};HDC dc=BeginPaint(w,&ps);HGDIOBJ old=osdFont?SelectObject(dc,osdFont):nullptr;SetTextColor(dc,RGB(255,255,255));SetBkMode(dc,TRANSPARENT);RECT rc{};GetClientRect(w,&rc);DrawTextW(dc,buf,-1,&rc,DT_CENTER|DT_VCENTER|DT_SINGLELINE);if(old)SelectObject(dc,old);EndPaint(w,&ps);return 0;}
    return DefWindowProcW(w,m,a,b);}
static LRESULT CALLBACK presentWndProc(HWND w,UINT m,WPARAM a,LPARAM b){if(m==WM_DESTROY){if(osdHwnd){DestroyWindow(osdHwnd);osdHwnd=nullptr;}if(osdFont){DeleteObject(osdFont);osdFont=nullptr;}if(osdBrush){DeleteObject(osdBrush);osdBrush=nullptr;}windowClosed.store(true);PostQuitMessage(0);return 0;}if(m==WM_SIZE){RECT rc{};GetClientRect(w,&rc);if(rc.right>0&&rc.bottom>0){resizeSize.store(((long long)(unsigned int)rc.right<<32)|(unsigned int)rc.bottom);resizePending.store(true);}positionOsd(w);return DefWindowProcW(w,m,a,b);}if(m==WM_MOVE){positionOsd(w);return DefWindowProcW(w,m,a,b);}if(m==WM_KEYDOWN&&a==VK_SPACE){paused.store(!paused.load());return 0;}if(m==WM_KEYDOWN&&a==VK_LEFT){seekRequest.fetch_add(-1);return 0;}if(m==WM_KEYDOWN&&a==VK_RIGHT){seekRequest.fetch_add(1);return 0;}return DefWindowProcW(w,m,a,b);}

struct TimingMetric {
    static constexpr size_t maxSamples=65536;
    unsigned long long count=0;
    double totalUs=0.0,minUs=0.0,maxUs=0.0;
    std::vector<double> samples;
    void reserve(){samples.reserve(256);}
    void add(std::chrono::steady_clock::duration duration){
        const double us=std::chrono::duration<double,std::micro>(duration).count();
        ++count;totalUs+=us;if(count==1||us<minUs)minUs=us;if(count==1||us>maxUs)maxUs=us;
        if(samples.size()<maxSamples)samples.push_back(us);
    }
    void report(const char* name)const{
        if(!count){std::printf("Timing %s: count=0\n",name);return;}
        auto ordered=samples;std::sort(ordered.begin(),ordered.end());
        const size_t rank=(ordered.size()*95+99)/100;
        const double p95=ordered.empty()?0.0:ordered[rank?rank-1:0];
        std::printf("Timing %s: count=%llu samples=%zu mean=%.1fus p95=%.1fus max=%.1fus total=%.1fms\n",name,count,ordered.size(),totalUs/static_cast<double>(count),p95,maxUs,totalUs/1000.0);
    }
};

struct PresenterTimings {
    TimingMetric cudaWaitSubmit,kernelLaunchSubmit,cudaSignalSubmit,cudaStreamSync;
    TimingMetric d3dQueueWaitSubmit,backbufferAcquire,commandObjects,commandRecordClose,executeSubmit,signalSubmit;
    TimingMetric presentCall,fenceArm,fenceWait,rgbaReadback;
    TimingMetric rtxEvaluate;
    std::unordered_map<long,unsigned long long> presentResults;
    void reserve(){cudaWaitSubmit.reserve();kernelLaunchSubmit.reserve();cudaSignalSubmit.reserve();cudaStreamSync.reserve();d3dQueueWaitSubmit.reserve();backbufferAcquire.reserve();commandObjects.reserve();commandRecordClose.reserve();executeSubmit.reserve();signalSubmit.reserve();presentCall.reserve();fenceArm.reserve();fenceWait.reserve();rgbaReadback.reserve();rtxEvaluate.reserve();}
};

struct NvApi {
    decltype(&cuvidGetDecoderCaps) getCaps{};decltype(&cuvidCreateDecoder) createDecoder{};decltype(&cuvidDestroyDecoder) destroyDecoder{};
    decltype(&cuvidDecodePicture) decodePicture{};decltype(&cuvidMapVideoFrame) mapFrame{};decltype(&cuvidUnmapVideoFrame) unmapFrame{};
    decltype(&cuvidCreateVideoParser) createParser{};decltype(&cuvidParseVideoData) parseData{};decltype(&cuvidDestroyVideoParser) destroyParser{};
    decltype(&cuImportExternalMemory) importMemory{};decltype(&cuExternalMemoryGetMappedMipmappedArray) mapMipArray{};decltype(&cuMipmappedArrayGetLevel) getArrayLevel{};decltype(&cuDestroyExternalMemory) destroyMemory{};decltype(&cuMipmappedArrayDestroy) destroyMipArray{};
    decltype(&cuImportExternalSemaphore) importSemaphore{};decltype(&cuWaitExternalSemaphoresAsync) waitSemaphores{};decltype(&cuSignalExternalSemaphoresAsync) signalSemaphores{};decltype(&cuDestroyExternalSemaphore) destroySemaphore{};
    decltype(&cuSurfObjectCreate) createSurface{};decltype(&cuSurfObjectDestroy) destroySurface{};decltype(&cuStreamCreate) createStream{};decltype(&cuStreamSynchronize) syncStream{};decltype(&cuStreamDestroy) destroyStream{};
    decltype(&cuModuleLoadData) loadModuleData{};decltype(&cuModuleGetFunction) getFunction{};decltype(&cuModuleUnload) unloadModule{};decltype(&cuLaunchKernel) launchKernel{};decltype(&cuMemcpyDtoH) copyDtoH{};
    decltype(&cuMemAlloc) memAlloc{};decltype(&cuMemFree) memFree{};decltype(&cuMemsetD32Async) memsetD32{};
    decltype(&cuCtxSetCurrent) setCurrent{};
};
static bool loadPtxFile(const NvApi& api,const std::filesystem::path& ptxPath,CUmodule* outMod,const char* label){
    std::ifstream f(ptxPath,std::ios::binary);
    if(!f){std::fprintf(stderr,"%s: cannot open PTX file\n",label);return false;}
    std::string buf((std::istreambuf_iterator<char>(f)),{});buf.push_back('\0');
    return cuok(api.loadModuleData(outMod,buf.data()),label);
}
#include "probe_rife.h"
static const char* kBlitVS="struct VSOut{float4 pos:SV_Position;float2 uv:TEXCOORD0;};VSOut main(uint id:SV_VertexID){float2 uv=float2((id<<1u)&2u,id&2u);VSOut o;o.pos=float4(uv*float2(2,-2)+float2(-1,1),0,1);o.uv=uv;return o;}";
static const char* kBlitPS="Texture2D tex:register(t0);SamplerState samp:register(s0);struct VSOut{float4 pos:SV_Position;float2 uv:TEXCOORD0;};float4 main(VSOut i):SV_Target{return tex.Sample(samp,i.uv);}";
struct Presenter {
    NvApi* api{};IDXGIAdapter1* adapter{};ID3D12Device* device{};ID3D12CommandQueue* queue{};IDXGISwapChain3* swap{};ID3D12Resource* texture{};ID3D12Resource* backbuffer{};ID3D12Resource* diagnosticReadback{};ID3D12Resource* upscaleOutput{};ID3D12Fence* fence{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT diagnosticFootprint{};UINT64 diagnosticReadbackSize{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT upscaleFootprint{};UINT64 upscaleReadbackSize{};ID3D12Resource* upscaleReadback{};
    HANDLE textureHandle{};HANDLE fenceHandle{};HANDLE completionEvent{};HWND window{};CUexternalMemory external{};CUmipmappedArray mip{};CUarray array{};CUsurfObject surface{};CUexternalSemaphore semaphore{};CUstream stream{};CUmodule module{};CUfunction kernel{};CUmodule p016ConvModule{};CUfunction p016ConvKernel{};bool p016Mode=false;unsigned int bitDepthMinus8=0;
    UINT64 cudaReadyValue=1,cudaDoneValue=2,copyDoneValue=3,lastCopyDoneValue=1;
    ID3D12CommandAllocator* copyAllocs[2]{};UINT64 copyAllocFence[2]{0,0};UINT copySlot=0;ID3D12GraphicsCommandList* copyList{};
    unsigned int width{},height{},matrix{};bool fullRange{};bool initialized=false;
    // RTX NGX (upscale + TrueHDR) state
    RtlNGX rtxNGX{};
    bool rtxVsrEnabled=false;
    bool rtxTruehdrEnabled=false;
    bool rtxLiveHdr=false;
    int hdrSourceType=0; // 0=SDR, 1=PQ (ST.2084), 2=HLG (ARIB STD-B67)
    int hdrConvertMode=0; // 0=none/passthrough, 1=PQ->SDR, 2=HLG->SDR, 3=HLG->PQ
    int rtxQuality=4;
    unsigned int rtxHdrContrast=100,rtxHdrSaturation=100,rtxHdrMiddleGray=50,rtxHdrMaxLuminance=1000;
    ID3D12Resource* hdrOutput{};
    ID3D12Resource* hdrReadback{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT hdrFootprint{};
    UINT64 hdrReadbackSize{};
    unsigned int outputWidth{},outputHeight{};
    unsigned int swapW=0,swapH=0;DXGI_FORMAT swapFmt=DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12RootSignature* blitRootSig{};ID3D12DescriptorHeap* rtvHeap{};ID3D12DescriptorHeap* srvHeap{};ID3D12PipelineState* blitPso{};D3D12_CPU_DESCRIPTOR_HANDLE rtvHandles[2]{};bool blitReady=false;HMODULE d3dCompilerLib{};
    PresenterTimings timings{};
    bool init(NvApi* a,IDXGIAdapter1* ad,unsigned int w,unsigned int h,unsigned int mat,bool full,unsigned int upOutW=0,unsigned int upOutH=0,int quality=4,bool truehdr=false,bool liveHdr=false,unsigned int bitDepthMinus8=0,int hdrSrcType=0){
        if(bitDepthMinus8>2){std::fprintf(stderr,"Native presenter supports 8-bit and 10-bit decode only (got %u-bit)\n",bitDepthMinus8+8);return false;}
        api=a;adapter=ad;width=w;height=h;matrix=mat;fullRange=full;
        p016Mode=(bitDepthMinus8==2);
        this->bitDepthMinus8=bitDepthMinus8;
        hdrSourceType=hdrSrcType;hdrConvertMode=0;
        outputWidth=w;outputHeight=h;rtxVsrEnabled=false;rtxTruehdrEnabled=false;rtxLiveHdr=false;rtxQuality=quality;
        wchar_t exePath[MAX_PATH]{};GetModuleFileNameW(nullptr,exePath,MAX_PATH);
        auto exeDir=std::filesystem::path(exePath).parent_path();
        IDXGIFactory4* factory=nullptr;if(!hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"CreateDXGIFactory1"))return false;
        if(!hr(D3D12CreateDevice(adapter,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)),"D3D12CreateDevice")){factory->Release();return false;}
        D3D12_COMMAND_QUEUE_DESC qd{};qd.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;if(!hr(device->CreateCommandQueue(&qd,IID_PPV_ARGS(&queue)),"CreateCommandQueue")){factory->Release();return false;}

        // RTX NGX features (upscale + TrueHDR) - each feature degraded gracefully when unavailable
        bool wantVsr=(upOutW>0 && upOutH>0);
        double upScale=0.0;
        if(wantVsr){double sx=(double)upOutW/w,sy=(double)upOutH/h;upScale=(sx<sy)?sx:sy;if(upScale<=1.0){std::fprintf(stderr,"RTX VSR: source %ux%u already at/above target %ux%u - no upscale\n",w,h,upOutW,upOutH);wantVsr=false;}}
        bool wantTruhdr=truehdr;
        if(wantVsr || wantTruhdr){
            auto vsrDllPath=exeDir/L"nvngx_vsr.dll";
            auto truehdrDllPath=exeDir/L"nvngx_truehdr.dll";
            if(wantVsr && !std::filesystem::exists(vsrDllPath)){std::fprintf(stderr,"RTX VSR: nvngx_vsr.dll not found next to the exe (%ls) - VSR disabled\n",vsrDllPath.c_str());wantVsr=false;}
            if(wantTruhdr && !std::filesystem::exists(truehdrDllPath)){std::fprintf(stderr,"RTX TrueHDR: nvngx_truehdr.dll not found next to the exe (%ls) - TrueHDR disabled\n",truehdrDllPath.c_str());wantTruhdr=false;}
            if(wantVsr || wantTruhdr){
                bool vsrOn=false,thOn=false;
                if(!rtxNGX.load()){
                    std::fprintf(stderr,"RTX NGX: failed to load NGX Core DLL - RTX features disabled, playing SDR\n");
                }else if(!rtxNGX.init(device,queue,exeDir.c_str(),wantVsr,wantTruhdr,&vsrOn,&thOn)){
                    std::fprintf(stderr,"RTX NGX: SDK init failed - RTX features disabled, playing SDR\n");
                    vsrOn=false;thOn=false;
                }
                rtxVsrEnabled=vsrOn;rtxTruehdrEnabled=thOn;
                if(rtxVsrEnabled){unsigned int ow=(unsigned int)((double)w*upScale+0.5)&~1u,oh=(unsigned int)((double)h*upScale+0.5)&~1u;if(ow>=2&&oh>=2){outputWidth=ow;outputHeight=oh;}else{outputWidth=upOutW;outputHeight=upOutH;}}
                if(wantVsr && !vsrOn){std::fprintf(stderr,"RTX VSR: unavailable on this system - disabled, playing SDR\n");}
                if(wantTruhdr && !thOn){std::fprintf(stderr,"RTX TrueHDR: unavailable on this system - disabled, playing SDR\n");}
                if(rtxVsrEnabled || rtxTruehdrEnabled){
                    std::printf("RTX NGX enabled: VSR=%d (%ux%u -> %ux%u, quality=%d) TrueHDR=%d (contrast=%u saturation=%u middleGray=%u maxLum=%u)\n",rtxVsrEnabled?1:0,width,height,outputWidth,outputHeight,rtxQuality,rtxTruehdrEnabled?1:0,rtxHdrContrast,rtxHdrSaturation,rtxHdrMiddleGray,rtxHdrMaxLuminance);
                }
            }
        }
        const bool hdrSource=(hdrSourceType!=0);
        if(liveHdr && !rtxTruehdrEnabled && !hdrSource){std::fprintf(stderr,"RTX live HDR unavailable - presenting SDR\n");liveHdr=false;}
        rtxLiveHdr=liveHdr && (rtxTruehdrEnabled || hdrSource);
        WNDCLASSEXW wc{};wc.cbSize=sizeof(wc);wc.lpfnWndProc=presentWndProc;wc.hInstance=GetModuleHandleW(nullptr);wc.lpszClassName=L"KadalNVDECD3D12Sequential";wc.hCursor=LoadCursorW(nullptr,MAKEINTRESOURCEW(32512));if(!RegisterClassExW(&wc)){std::fprintf(stderr,"RegisterClassEx: %lu\n",GetLastError());factory->Release();return false;}
        RECT rect{0,0,(LONG)outputWidth,(LONG)outputHeight};AdjustWindowRect(&rect,WS_OVERLAPPEDWINDOW,FALSE);window=CreateWindowExW(0,wc.lpszClassName,L"KadalPlayer NVDEC to D3D12 sequential-frame probe",WS_OVERLAPPEDWINDOW,CW_USEDEFAULT,CW_USEDEFAULT,rect.right-rect.left,rect.bottom-rect.top,nullptr,nullptr,wc.hInstance,nullptr);if(!window){std::fprintf(stderr,"CreateWindowEx: %lu\n",GetLastError());factory->Release();return false;}ShowWindow(window,SW_SHOW);UpdateWindow(window);
        DXGI_SWAP_CHAIN_DESC1 sd{};sd.Width=outputWidth;sd.Height=outputHeight;sd.Format=rtxLiveHdr?DXGI_FORMAT_R10G10B10A2_UNORM:(p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM);sd.SampleDesc.Count=1;sd.BufferUsage=DXGI_USAGE_RENDER_TARGET_OUTPUT;sd.BufferCount=2;sd.SwapEffect=DXGI_SWAP_EFFECT_FLIP_DISCARD;IDXGISwapChain1* swap1=nullptr;if(!hr(factory->CreateSwapChainForHwnd(queue,window,&sd,nullptr,nullptr,&swap1),"CreateSwapChainForHwnd")){factory->Release();return false;}if(!hr(swap1->QueryInterface(IID_PPV_ARGS(&swap)),"QueryInterface swapchain")){swap1->Release();factory->Release();return false;}swap1->Release();
        if(rtxLiveHdr){
            HRESULT cs=swap->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
            if(FAILED(cs)){
                std::fprintf(stderr,"RTX live HDR: SetColorSpace1 failed 0x%08lX - presenting SDR\n",(unsigned long)cs);
                rtxLiveHdr=false;swap->Release();swap=nullptr;
                sd.Format=p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
                swap1=nullptr;
                if(!hr(factory->CreateSwapChainForHwnd(queue,window,&sd,nullptr,nullptr,&swap1),"CreateSwapChainForHwnd (SDR fallback)")){factory->Release();return false;}
                if(!hr(swap1->QueryInterface(IID_PPV_ARGS(&swap)),"QueryInterface swapchain")){swap1->Release();factory->Release();return false;}
                swap1->Release();
            }else{
                std::fprintf(stderr,"RTX live HDR: color space RGB_FULL_G2084_NONE_P2020 set\n");
                IDXGISwapChain4* swap4=nullptr;
                if(SUCCEEDED(swap->QueryInterface(IID_IDXGISwapChain4,reinterpret_cast<void**>(&swap4)))&&swap4){
                    DXGI_HDR_METADATA_HDR10 m{};
                    m.RedPrimary[0]=35400;m.RedPrimary[1]=14600;
                    m.GreenPrimary[0]=8500;m.GreenPrimary[1]=39850;
                    m.BluePrimary[0]=6550;m.BluePrimary[1]=2300;
                    m.WhitePoint[0]=15635;m.WhitePoint[1]=16450;
                    m.MaxMasteringLuminance=rtxHdrMaxLuminance;
                    m.MinMasteringLuminance=10;
                    m.MaxContentLightLevel=rtxHdrMaxLuminance;
                    m.MaxFrameAverageLightLevel=rtxHdrMaxLuminance;
                    if(FAILED(swap4->SetHDRMetaData(DXGI_HDR_METADATA_TYPE_HDR10,sizeof(m),&m))){std::fprintf(stderr,"RTX live HDR: SetHDRMetaData failed\n");}else{std::fprintf(stderr,"RTX live HDR: HDR10 metadata set\n");}
                    swap4->Release();
                }else{std::fprintf(stderr,"RTX live HDR: IDXGISwapChain4 unavailable - no HDR metadata set\n");}
            }
        }
        hdrConvertMode=(hdrSourceType==1)?(rtxLiveHdr?0:1):((hdrSourceType==2)?(rtxLiveHdr?3:2):0);
        if(hdrSourceType==1){std::printf("HDR10 mode: %s\n",rtxLiveHdr?"PASSTHROUGH (PQ -> R10G10B10A2 G2084_NONE_P2020)":"ST.2084 TONE-MAP (PQ BT.2020 -> SDR BT.709)");}
        else if(hdrSourceType==2){std::printf("HLG mode: %s\n",rtxLiveHdr?"HLG -> PQ HDR10 (R10G10B10A2 G2084_NONE_P2020)":"HLG TONE-MAP (ARIB STD-B67 -> SDR BT.709)");}
        if(rtxVsrEnabled||rtxLiveHdr){std::wstring osdText;if(rtxVsrEnabled)osdText=L"RTX VSR";if(rtxLiveHdr){if(!osdText.empty())osdText+=L" + ";osdText+=L"RTX HDR";}if(!osdFont)osdFont=CreateFontW(-22,0,0,0,FW_BOLD,FALSE,FALSE,FALSE,DEFAULT_CHARSET,OUT_DEFAULT_PRECIS,CLIP_DEFAULT_PRECIS,DEFAULT_QUALITY,DEFAULT_PITCH,L"Segoe UI");if(!osdBrush)osdBrush=CreateSolidBrush(RGB(80,80,80));RECT tr{0,0,0,0};HDC mdc=GetDC(nullptr);if(mdc){HGDIOBJ oldFont=osdFont?SelectObject(mdc,osdFont):nullptr;DrawTextW(mdc,osdText.c_str(),-1,&tr,DT_CALCRECT|DT_SINGLELINE);if(oldFont)SelectObject(mdc,oldFont);ReleaseDC(nullptr,mdc);}osdW=tr.right+28;osdH=tr.bottom+14;static bool osdClassRegistered=false;if(!osdClassRegistered){WNDCLASSEXW ow{};ow.cbSize=sizeof(ow);ow.lpfnWndProc=osdWndProc;ow.hInstance=GetModuleHandleW(nullptr);ow.lpszClassName=L"KadalOsdBadge";ow.hbrBackground=osdBrush;osdClassRegistered=RegisterClassExW(&ow)!=0;if(!osdClassRegistered)std::fprintf(stderr,"RegisterClassEx osd: %lu\n",GetLastError());}osdHwnd=osdClassRegistered?CreateWindowExW(WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_TOOLWINDOW|WS_EX_NOACTIVATE,L"KadalOsdBadge",osdText.c_str(),WS_POPUP,0,0,osdW,osdH,window,nullptr,GetModuleHandleW(nullptr),nullptr):nullptr;if(!osdHwnd){std::fprintf(stderr,"CreateWindowEx osd: %lu\n",GetLastError());}else{SetLayeredWindowAttributes(osdHwnd,0,215,LWA_ALPHA);positionOsd(window);}}
        factory->Release();
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;heap.CreationNodeMask=heap.VisibleNodeMask=1;D3D12_RESOURCE_DESC td{};td.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;td.Width=width;td.Height=height;td.DepthOrArraySize=1;td.MipLevels=1;td.Format=p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;td.SampleDesc.Count=1;td.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;if(!hr(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&td,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&texture)),"Create shared output texture"))return false;
        UINT rows=0;UINT64 rowBytes=0;device->GetCopyableFootprints(&td,0,1,0,&diagnosticFootprint,&rows,&rowBytes,&diagnosticReadbackSize);D3D12_HEAP_PROPERTIES readbackHeap{};readbackHeap.Type=D3D12_HEAP_TYPE_READBACK;readbackHeap.CreationNodeMask=readbackHeap.VisibleNodeMask=1;D3D12_RESOURCE_DESC readbackDesc{};readbackDesc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;readbackDesc.Width=diagnosticReadbackSize;readbackDesc.Height=1;readbackDesc.DepthOrArraySize=1;readbackDesc.MipLevels=1;readbackDesc.SampleDesc.Count=1;readbackDesc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;if(!hr(device->CreateCommittedResource(&readbackHeap,D3D12_HEAP_FLAG_NONE,&readbackDesc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&diagnosticReadback)),"Create diagnostic readback buffer"))return false;
        const auto allocation=device->GetResourceAllocationInfo(0,1,&td);if(allocation.SizeInBytes==UINT64_MAX||!hr(device->CreateSharedHandle(texture,nullptr,GENERIC_ALL,nullptr,&textureHandle),"CreateSharedHandle texture"))return false;CUDA_EXTERNAL_MEMORY_HANDLE_DESC md{};md.type=CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;md.handle.win32.handle=textureHandle;md.size=allocation.SizeInBytes;md.flags=CUDA_EXTERNAL_MEMORY_DEDICATED;if(!cuok(api->importMemory(&external,&md),"Import D3D12 texture"))return false;
        CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC ma{};ma.arrayDesc.Width=width;ma.arrayDesc.Height=height;ma.arrayDesc.Format=p016Mode?CU_AD_FORMAT_UNSIGNED_INT32:CU_AD_FORMAT_UNSIGNED_INT8;ma.arrayDesc.NumChannels=p016Mode?1:4;ma.arrayDesc.Flags=CUDA_ARRAY3D_SURFACE_LDST;ma.numLevels=1;if(!cuok(api->mapMipArray(&mip,external,&ma),"Map D3D12 texture as CUDA array")||!cuok(api->getArrayLevel(&array,mip,0),"Get output CUDA array"))return false;CUDA_RESOURCE_DESC rd{};rd.resType=CU_RESOURCE_TYPE_ARRAY;rd.res.array.hArray=array;if(!cuok(api->createSurface(&surface,&rd),"Create output CUDA surface"))return false;
        if(!hr(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&fence)),"Create shared D3D12 fence")||!hr(device->CreateSharedHandle(fence,nullptr,GENERIC_ALL,nullptr,&fenceHandle),"CreateSharedHandle fence"))return false;CUDA_EXTERNAL_SEMAPHORE_HANDLE_DESC sh{};sh.type=CU_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D12_FENCE;sh.handle.win32.handle=fenceHandle;if(!cuok(api->importSemaphore(&semaphore,&sh),"Import D3D12 fence"))return false;
        if(!cuok(api->createStream(&stream,CU_STREAM_NON_BLOCKING),"Create CUDA processing stream"))return false;
        if(p016Mode){
            if(!loadPtxFile(*api,exeDir/L"p016_to_rgba10.ptx",&p016ConvModule,"Load P016->RGBA10 conversion PTX")||!cuok(api->getFunction(&p016ConvKernel,p016ConvModule,"p016_to_rgba10"),"Load p016_to_rgba10 kernel"))return false;
        }else{
            if(!loadPtxFile(*api,exeDir/L"nv12_rgba8.ptx",&module,"Load NV12 conversion PTX")||!cuok(api->getFunction(&kernel,module,"nv12_to_rgba8"),"Load nv12_to_rgba8 kernel"))return false;
        }
        completionEvent=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!completionEvent){std::fprintf(stderr,"CreateEvent: %lu\n",GetLastError());return false;}
        if(rtxVsrEnabled || rtxTruehdrEnabled){
            D3D12_HEAP_PROPERTIES outHeap{};outHeap.Type=D3D12_HEAP_TYPE_DEFAULT;outHeap.CreationNodeMask=1;outHeap.VisibleNodeMask=1;
            D3D12_RESOURCE_DESC outDesc{};outDesc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;outDesc.Width=outputWidth;outDesc.Height=outputHeight;outDesc.DepthOrArraySize=1;outDesc.MipLevels=1;
            outDesc.Format=p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;outDesc.SampleDesc.Count=1;outDesc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;outDesc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if(rtxVsrEnabled && !hr(device->CreateCommittedResource(&outHeap,D3D12_HEAP_FLAG_NONE,&outDesc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&upscaleOutput)),"Create upscale output texture"))return false;
            if(rtxTruehdrEnabled){
                D3D12_RESOURCE_DESC hdrDesc{};hdrDesc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;hdrDesc.Width=outputWidth;hdrDesc.Height=outputHeight;hdrDesc.DepthOrArraySize=1;hdrDesc.MipLevels=1;
                hdrDesc.Format=DXGI_FORMAT_R10G10B10A2_UNORM;hdrDesc.SampleDesc.Count=1;hdrDesc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;hdrDesc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                if(!hr(device->CreateCommittedResource(&outHeap,D3D12_HEAP_FLAG_NONE,&hdrDesc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&hdrOutput)),"Create HDR output texture"))return false;
                UINT hdrRows=0;UINT64 hdrRowBytes=0;device->GetCopyableFootprints(&hdrDesc,0,1,0,&hdrFootprint,&hdrRows,&hdrRowBytes,&hdrReadbackSize);D3D12_HEAP_PROPERTIES hdrHeap{};hdrHeap.Type=D3D12_HEAP_TYPE_READBACK;hdrHeap.CreationNodeMask=1;hdrHeap.VisibleNodeMask=1;D3D12_RESOURCE_DESC hdrRdesc{};hdrRdesc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;hdrRdesc.Width=hdrReadbackSize;hdrRdesc.Height=1;hdrRdesc.DepthOrArraySize=1;hdrRdesc.MipLevels=1;hdrRdesc.SampleDesc.Count=1;hdrRdesc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;if(!hr(device->CreateCommittedResource(&hdrHeap,D3D12_HEAP_FLAG_NONE,&hdrRdesc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&hdrReadback)),"Create HDR readback buffer"))return false;
            }
            if(rtxVsrEnabled){
                UINT upRows=0;UINT64 upRowBytes=0;device->GetCopyableFootprints(&outDesc,0,1,0,&upscaleFootprint,&upRows,&upRowBytes,&upscaleReadbackSize);D3D12_HEAP_PROPERTIES upHeap{};upHeap.Type=D3D12_HEAP_TYPE_READBACK;upHeap.CreationNodeMask=1;upHeap.VisibleNodeMask=1;D3D12_RESOURCE_DESC upDesc{};upDesc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;upDesc.Width=upscaleReadbackSize;upDesc.Height=1;upDesc.DepthOrArraySize=1;upDesc.MipLevels=1;upDesc.SampleDesc.Count=1;upDesc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;if(!hr(device->CreateCommittedResource(&upHeap,D3D12_HEAP_FLAG_NONE,&upDesc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&upscaleReadback)),"Create upscale readback buffer"))return false;
            }
        }
        // Window-resize support: letterboxed shader blit presented after ResizeBuffers.
        // The equal-size path keeps CopyResource; this activates only when the window
        // aspect differs from the output. D3DCompile loads dynamically; without it
        // blitReady stays false and resize degrades to the previous stretch behavior.
        swapW=outputWidth;swapH=outputHeight;swapFmt=rtxLiveHdr?DXGI_FORMAT_R10G10B10A2_UNORM:(p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM);
        d3dCompilerLib=LoadLibraryW(L"d3dcompiler_47.dll");
        auto compileFn=d3dCompilerLib?loadProc<decltype(&D3DCompile)>(d3dCompilerLib,"D3DCompile"):nullptr;
        ID3DBlob* vsBlob=nullptr;ID3DBlob* psBlob=nullptr;ID3DBlob* errBlob=nullptr;
        if(compileFn){
            HRESULT ch=compileFn(kBlitVS,strlen(kBlitVS),nullptr,nullptr,nullptr,"main","vs_5_0",0,0,&vsBlob,&errBlob);
            if(SUCCEEDED(ch))ch=compileFn(kBlitPS,strlen(kBlitPS),nullptr,nullptr,nullptr,"main","ps_5_0",0,0,&psBlob,&errBlob);
            if(FAILED(ch))std::fprintf(stderr,"Blit shader compile failed: 0x%08lx %s\n",(unsigned long)ch,errBlob&&errBlob->GetBufferSize()?static_cast<const char*>(errBlob->GetBufferPointer()):"");
            else{
                D3D12_ROOT_SIGNATURE_DESC rsd{};D3D12_DESCRIPTOR_RANGE dr{};
                dr.RangeType=D3D12_DESCRIPTOR_RANGE_TYPE_SRV;dr.NumDescriptors=1;dr.BaseShaderRegister=0;dr.RegisterSpace=0;dr.OffsetInDescriptorsFromTableStart=D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
                D3D12_ROOT_PARAMETER rp{};rp.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;rp.DescriptorTable.pDescriptorRanges=&dr;rp.DescriptorTable.NumDescriptorRanges=1;rp.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
                D3D12_STATIC_SAMPLER_DESC ss{};ss.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;ss.AddressU=ss.AddressV=ss.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;ss.ComparisonFunc=D3D12_COMPARISON_FUNC_NEVER;ss.MinLOD=0;ss.MaxLOD=D3D12_FLOAT32_MAX;ss.RegisterSpace=0;ss.ShaderRegister=0;ss.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
                rsd.NumParameters=1;rsd.pParameters=&rp;rsd.NumStaticSamplers=1;rsd.pStaticSamplers=&ss;rsd.Flags=D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
                ID3DBlob* rsBlob=nullptr;
                if(SUCCEEDED(D3D12SerializeRootSignature(&rsd,D3D_ROOT_SIGNATURE_VERSION_1_0,&rsBlob,nullptr))&&SUCCEEDED(device->CreateRootSignature(0,rsBlob->GetBufferPointer(),rsBlob->GetBufferSize(),IID_PPV_ARGS(&blitRootSig)))){
                    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
                    pd.pRootSignature=blitRootSig;
                    pd.VS.pShaderBytecode=vsBlob->GetBufferPointer();pd.VS.BytecodeLength=(UINT)vsBlob->GetBufferSize();
                    pd.PS.pShaderBytecode=psBlob->GetBufferPointer();pd.PS.BytecodeLength=(UINT)psBlob->GetBufferSize();
                    pd.SampleMask=UINT_MAX;pd.SampleDesc.Count=1;pd.NodeMask=1;pd.NumRenderTargets=1;pd.RTVFormats[0]=swapFmt;
                    pd.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                    pd.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;pd.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
                    pd.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
                    if(SUCCEEDED(device->CreateGraphicsPipelineState(&pd,IID_PPV_ARGS(&blitPso))))blitReady=true;
                    else std::fprintf(stderr,"Blit PSO creation failed\n");
                }
                if(rsBlob)rsBlob->Release();
            }
        }
        if(vsBlob)vsBlob->Release();if(psBlob)psBlob->Release();if(errBlob)errBlob->Release();
        D3D12_DESCRIPTOR_HEAP_DESC shd{};shd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;shd.NumDescriptors=3;shd.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if(SUCCEEDED(device->CreateDescriptorHeap(&shd,IID_PPV_ARGS(&srvHeap)))){
            const SIZE_T inc=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_CPU_DESCRIPTOR_HANDLE h=srvHeap->GetCPUDescriptorHandleForHeapStart();
            const DXGI_FORMAT srcFmt=p016Mode?DXGI_FORMAT_R10G10B10A2_UNORM:DXGI_FORMAT_R8G8B8A8_UNORM;
            ID3D12Resource* srcs[3]={texture,upscaleOutput,hdrOutput};
            for(UINT i=0;i<3;++i){
                if(srcs[i]){D3D12_SHADER_RESOURCE_VIEW_DESC svd{};svd.Format=(srcs[i]==hdrOutput)?DXGI_FORMAT_R10G10B10A2_UNORM:srcFmt;svd.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;svd.Texture2D.MipLevels=1;svd.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;device->CreateShaderResourceView(srcs[i],&svd,h);}
                h.ptr+=inc;
            }
        }
        D3D12_DESCRIPTOR_HEAP_DESC rhd{};rhd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;rhd.NumDescriptors=2;
        if(SUCCEEDED(device->CreateDescriptorHeap(&rhd,IID_PPV_ARGS(&rtvHeap)))){
            const SIZE_T rinc=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            for(UINT i=0;i<2;++i){rtvHandles[i]=rtvHeap->GetCPUDescriptorHandleForHeapStart();rtvHandles[i].ptr+=i*rinc;ID3D12Resource* bb=nullptr;if(SUCCEEDED(swap->GetBuffer(i,IID_PPV_ARGS(&bb)))){device->CreateRenderTargetView(bb,nullptr,rtvHandles[i]);bb->Release();}}
        }
        blitReady=blitReady&&srvHeap&&rtvHeap;
        if(!hr(queue->Signal(fence,1),"Prime CUDA/D3D12 fence"))return false;initialized=true;return true;
    }
    void drainQueue(){
        if(queue&&fence&&completionEvent&&fence->GetCompletedValue()<lastCopyDoneValue){
            if(SUCCEEDED(fence->SetEventOnCompletion(lastCopyDoneValue,completionEvent))){
                const DWORD wr=WaitForSingleObject(completionEvent,5000);
                if(wr!=WAIT_OBJECT_0)std::fprintf(stderr,"drainQueue: fence wait incomplete (res=%lu, completed=%llu, target=%llu)\n",(unsigned long)wr,(unsigned long long)fence->GetCompletedValue(),(unsigned long long)lastCopyDoneValue);
            }
        }
    }
    bool applyPendingResize(){
        if(!resizePending.exchange(false))return true;
        const long long packed=resizeSize.load();
        const unsigned int nw=(unsigned int)(packed>>32),nh=(unsigned int)(packed&0xFFFFFFFFll);
        if(nw==0||nh==0||(nw==swapW&&nh==swapH))return true;
        if(!blitReady)return true;
        drainQueue();
        const HRESULT rr=swap->ResizeBuffers(2,nw,nh,swapFmt,0);
        if(FAILED(rr)){std::fprintf(stderr,"ResizeBuffers to %ux%u failed: 0x%08lx - keeping %ux%u\n",nw,nh,(unsigned long)rr,swapW,swapH);return true;}
        swapW=nw;swapH=nh;
        ID3D12DescriptorHeap* newHeap=nullptr;
        D3D12_DESCRIPTOR_HEAP_DESC rhd{};rhd.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;rhd.NumDescriptors=2;
        if(FAILED(device->CreateDescriptorHeap(&rhd,IID_PPV_ARGS(&newHeap)))){std::fprintf(stderr,"RTV heap re-creation failed after resize to %ux%u\n",nw,nh);return false;}
        if(rtvHeap)rtvHeap->Release();rtvHeap=newHeap;
        const SIZE_T rinc=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for(UINT i=0;i<2;++i){rtvHandles[i]=rtvHeap->GetCPUDescriptorHandleForHeapStart();rtvHandles[i].ptr+=i*rinc;ID3D12Resource* bb=nullptr;if(SUCCEEDED(swap->GetBuffer(i,IID_PPV_ARGS(&bb)))){device->CreateRenderTargetView(bb,nullptr,rtvHandles[i]);bb->Release();}}
        std::printf("Resize: %ux%u (letterboxed blit)\n",nw,nh);
        return true;
    }
    bool presentFrame(CUdeviceptr src,unsigned int pitch,unsigned int surfaceHeight,std::vector<unsigned char>* rgbaDiagnostic){
        using Clock=std::chrono::steady_clock;
        auto begin=Clock::now();
        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};wp.params.fence.value=cudaReadyValue;
        const CUresult waitResult=api->waitSemaphores(&semaphore,&wp,1,stream);timings.cudaWaitSubmit.add(Clock::now()-begin);
        if(!cuok(waitResult,"CUDA wait for D3D12 availability"))return false;

        unsigned int w=width,h=height,sh=surfaceHeight,p=pitch,m=matrix,full=fullRange?1u:0u;unsigned long long surf=surface;
        begin=Clock::now();CUresult launchResult;
        if(p016Mode){
            unsigned int bd=bitDepthMinus8;int hm=hdrConvertMode;
            void* args[]={&src,&p,&sh,&w,&h,&bd,&m,&full,&surf,&hm};
            // args packed above
            launchResult=api->launchKernel(p016ConvKernel,(width+15)/16,(height+15)/16,1,16,16,1,0,stream,args,nullptr);
        }else{
            void* args[]={&src,&p,&sh,&w,&h,&surf,&m,&full};
            launchResult=api->launchKernel(kernel,(width+15)/16,(height+15)/16,1,16,16,1,0,stream,args,nullptr);
        }
        timings.kernelLaunchSubmit.add(Clock::now()-begin);
        if(!cuok(launchResult,p016Mode?"Launch P016->RGBA10 kernel":"Launch NV12 conversion kernel"))return false;
        return presentAfterKernel(rgbaDiagnostic,true);
    }
    bool presentInterpFrame(CUfunction kernelFn,void** launchArgs,unsigned int gridX,unsigned int gridY,std::vector<unsigned char>* rgbaDiagnostic){
        using Clock=std::chrono::steady_clock;
        auto begin=Clock::now();
        CUDA_EXTERNAL_SEMAPHORE_WAIT_PARAMS wp{};wp.params.fence.value=cudaReadyValue;
        const CUresult waitResult=api->waitSemaphores(&semaphore,&wp,1,stream);timings.cudaWaitSubmit.add(Clock::now()-begin);
        if(!cuok(waitResult,"CUDA wait for D3D12 availability"))return false;
        begin=Clock::now();const CUresult launchResult=api->launchKernel(kernelFn,gridX,gridY,1,16,16,1,0,stream,launchArgs,nullptr);timings.kernelLaunchSubmit.add(Clock::now()-begin);
        if(!cuok(launchResult,"Launch RGB float conversion kernel"))return false;
        return presentAfterKernel(rgbaDiagnostic,false);
    }
    bool presentAfterKernel(std::vector<unsigned char>* rgbaDiagnostic,bool waitCudaSync){
        using Clock=std::chrono::steady_clock;
        auto begin=Clock::now();
        CUDA_EXTERNAL_SEMAPHORE_SIGNAL_PARAMS sp{};sp.params.fence.value=cudaDoneValue;
        begin=Clock::now();const CUresult signalResult=api->signalSemaphores(&semaphore,&sp,1,stream);timings.cudaSignalSubmit.add(Clock::now()-begin);
        if(!cuok(signalResult,"CUDA signal converted frame"))return false;
        if(waitCudaSync){
            begin=Clock::now();const CUresult syncResult=api->syncStream(stream);timings.cudaStreamSync.add(Clock::now()-begin);
            if(!cuok(syncResult,"Wait for CUDA frame before unmap"))return false;
        }

        begin=Clock::now();const HRESULT queueWaitResult=queue->Wait(fence,cudaDoneValue);timings.d3dQueueWaitSubmit.add(Clock::now()-begin);
        if(!hr(queueWaitResult,"D3D12 wait for CUDA frame"))return false;
        if(rtxVsrEnabled || rtxTruehdrEnabled){
            begin=Clock::now();
            if(!rtxNGX.evaluateChain(texture,upscaleOutput,hdrOutput,width,height,outputWidth,outputHeight,rtxQuality,rtxHdrContrast,rtxHdrSaturation,rtxHdrMiddleGray,rtxHdrMaxLuminance,fence,cudaDoneValue)){std::fprintf(stderr,"RTX NGX evaluate failed\n");return false;}
            timings.rtxEvaluate.add(Clock::now()-begin);
        }
        const UINT index=swap->GetCurrentBackBufferIndex();
        begin=Clock::now();const HRESULT backbufferResult=swap->GetBuffer(index,IID_PPV_ARGS(&backbuffer));timings.backbufferAcquire.add(Clock::now()-begin);
        if(!hr(backbufferResult,"Get swapchain backbuffer"))return false;
        const UINT slot=copySlot;copySlot^=1u;
        if(!copyAllocs[slot]){if(!hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&copyAllocs[slot])),"Create command allocator"))return false;}
        if(copyAllocFence[slot]>0&&fence->GetCompletedValue()<copyAllocFence[slot]){
            begin=Clock::now();const HRESULT armResult=fence->SetEventOnCompletion(copyAllocFence[slot],completionEvent);timings.fenceArm.add(Clock::now()-begin);
            if(!hr(armResult,"Arm allocator fence"))return false;
            begin=Clock::now();const DWORD waitRes=WaitForSingleObject(completionEvent,5000);timings.fenceWait.add(Clock::now()-begin);
            if(waitRes!=WAIT_OBJECT_0){std::fprintf(stderr,"Timed out waiting for D3D12 allocator fence (wait=%lu)\n",waitRes);return false;}
        }
        ID3D12CommandAllocator* alloc=copyAllocs[slot];
        const bool firstCopyFrame=!copyList;
        if(firstCopyFrame){if(!hr(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,alloc,nullptr,IID_PPV_ARGS(&copyList)),"Create command list"))return false;}
        ID3D12GraphicsCommandList* list=copyList;
        if(!firstCopyFrame){
            begin=Clock::now();const HRESULT allocatorResult=alloc->Reset();timings.commandObjects.add(Clock::now()-begin);
            if(!hr(allocatorResult,"Reset copy allocator"))return false;
            begin=Clock::now();const HRESULT listResult=list->Reset(alloc,nullptr);timings.commandObjects.add(Clock::now()-begin);
            if(!hr(listResult,"Reset copy list"))return false;
        }
        begin=Clock::now();
        ID3D12Resource* copySrc=(rtxLiveHdr&&rtxTruehdrEnabled)?hdrOutput:(rtxVsrEnabled?upscaleOutput:texture);
        D3D12_RESOURCE_DESC bbd{};backbuffer->GetDesc(&bbd);
        const bool useBlit=blitReady&&rgbaDiagnostic==nullptr&&(bbd.Width!=outputWidth||bbd.Height!=outputHeight);
        if(useBlit){
            const UINT bw=(UINT)bbd.Width,bh=(UINT)bbd.Height;
            const double blitScale=std::min((double)bw/outputWidth,(double)bh/outputHeight);
            const UINT vw=std::max(1u,(UINT)(outputWidth*blitScale+0.5)),vh=std::max(1u,(UINT)(outputHeight*blitScale+0.5));
            const UINT vx=(bw-vw)/2,vy=(bh-vh)/2;
            D3D12_RESOURCE_BARRIER bl[2]{};
            bl[0].Type=bl[1].Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            bl[0].Transition={copySrc,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            bl[1].Transition={backbuffer,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_RENDER_TARGET};
            list->ResourceBarrier(2,bl);
            const UINT srcSlot=(copySrc==hdrOutput)?2u:((copySrc==upscaleOutput)?1u:0u);
            const SIZE_T srvInc=device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_GPU_DESCRIPTOR_HANDLE gh=srvHeap->GetGPUDescriptorHandleForHeapStart();gh.ptr+=(UINT64)srcSlot*srvInc;
            list->SetPipelineState(blitPso);
            list->SetGraphicsRootSignature(blitRootSig);
            ID3D12DescriptorHeap* blitHeaps[]={srvHeap};list->SetDescriptorHeaps(1,blitHeaps);
            list->SetGraphicsRootDescriptorTable(0,gh);
            list->OMSetRenderTargets(1,&rtvHandles[index],FALSE,nullptr);
            const FLOAT black[4]={0.0f,0.0f,0.0f,0.0f};
            list->ClearRenderTargetView(rtvHandles[index],black,0,nullptr);
            const D3D12_VIEWPORT vp{(FLOAT)vx,(FLOAT)vy,(FLOAT)vw,(FLOAT)vh,0.0f,1.0f};
            list->RSSetViewports(1,&vp);
            const D3D12_RECT sc{(LONG)vx,(LONG)vy,(LONG)(vx+vw),(LONG)(vy+vh)};
            list->RSSetScissorRects(1,&sc);
            list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            list->DrawInstanced(3,1,0,0);
            bl[0].Transition.StateBefore=D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;bl[0].Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON;
            bl[1].Transition.StateBefore=D3D12_RESOURCE_STATE_RENDER_TARGET;bl[1].Transition.StateAfter=D3D12_RESOURCE_STATE_PRESENT;
            list->ResourceBarrier(2,bl);
        }else{
        D3D12_RESOURCE_BARRIER bars[3]{};bars[0].Type=bars[1].Type=bars[2].Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;bars[0].Transition={copySrc,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};bars[1].Transition={backbuffer,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_PRESENT,D3D12_RESOURCE_STATE_COPY_DEST};bool hdrReadbackBarrier=rtxTruehdrEnabled&&rgbaDiagnostic&&!rtxLiveHdr;bars[2].Transition={hdrOutput,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE};list->ResourceBarrier(hdrReadbackBarrier?3:2,bars);list->CopyResource(backbuffer,copySrc);
        if(rgbaDiagnostic){D3D12_TEXTURE_COPY_LOCATION source{};source.pResource=texture;source.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;source.SubresourceIndex=0;D3D12_TEXTURE_COPY_LOCATION destination{};destination.pResource=diagnosticReadback;destination.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;destination.PlacedFootprint=diagnosticFootprint;list->CopyTextureRegion(&destination,0,0,0,&source,nullptr);if(rtxVsrEnabled){D3D12_TEXTURE_COPY_LOCATION usrc{};usrc.pResource=upscaleOutput;usrc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;usrc.SubresourceIndex=0;D3D12_TEXTURE_COPY_LOCATION udst{};udst.pResource=upscaleReadback;udst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;udst.PlacedFootprint=upscaleFootprint;list->CopyTextureRegion(&udst,0,0,0,&usrc,nullptr);}if(rtxTruehdrEnabled){D3D12_TEXTURE_COPY_LOCATION hsrc{};hsrc.pResource=hdrOutput;hsrc.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;hsrc.SubresourceIndex=0;D3D12_TEXTURE_COPY_LOCATION hdst{};hdst.pResource=hdrReadback;hdst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;hdst.PlacedFootprint=hdrFootprint;list->CopyTextureRegion(&hdst,0,0,0,&hsrc,nullptr);}}
        bars[0].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;bars[0].Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON;bars[1].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_DEST;bars[1].Transition.StateAfter=D3D12_RESOURCE_STATE_PRESENT;if(hdrReadbackBarrier){bars[2].Transition.StateBefore=D3D12_RESOURCE_STATE_COPY_SOURCE;bars[2].Transition.StateAfter=D3D12_RESOURCE_STATE_COMMON;list->ResourceBarrier(3,bars);}else{list->ResourceBarrier(2,bars);}
        }
        const HRESULT closeResult=list->Close();timings.commandRecordClose.add(Clock::now()-begin);
        if(!hr(closeResult,"Close present list"))return false;
        ID3D12CommandList* lists[]={list};begin=Clock::now();queue->ExecuteCommandLists(1,lists);timings.executeSubmit.add(Clock::now()-begin);
        begin=Clock::now();const HRESULT copySignalResult=queue->Signal(fence,copyDoneValue);timings.signalSubmit.add(Clock::now()-begin);
        if(!hr(copySignalResult,"Signal copy completion"))return false;
        copyAllocFence[slot]=copyDoneValue;lastCopyDoneValue=copyDoneValue;
        begin=Clock::now();const HRESULT presentResult=swap->Present(1,0);timings.presentCall.add(Clock::now()-begin);++timings.presentResults[static_cast<long>(presentResult)];
        if(FAILED(presentResult)){std::fprintf(stderr,"D3D12 Present failed: HRESULT 0x%08lx",static_cast<unsigned long>(presentResult));return false;}
        if(rgbaDiagnostic){
            begin=Clock::now();const HRESULT armResult=fence->SetEventOnCompletion(copyDoneValue,completionEvent);timings.fenceArm.add(Clock::now()-begin);
            if(!hr(armResult,"Arm copy completion"))return false;
            begin=Clock::now();const DWORD fenceWaitResult=WaitForSingleObject(completionEvent,5000);timings.fenceWait.add(Clock::now()-begin);
            if(fenceWaitResult!=WAIT_OBJECT_0){std::fprintf(stderr,"Timed out waiting for D3D12 copy completion (wait=%lu)\n",fenceWaitResult);return false;}
        }
        if(rgbaDiagnostic){
            begin=Clock::now();D3D12_RANGE readRange{0,static_cast<SIZE_T>(diagnosticReadbackSize)};void* mapped=nullptr;
            if(!hr(diagnosticReadback->Map(0,&readRange,&mapped),"Map diagnostic RGBA readback")){timings.rgbaReadback.add(Clock::now()-begin);return false;}
            rgbaDiagnostic->resize(static_cast<size_t>(width)*height*4);const auto* bytes=static_cast<const unsigned char*>(mapped);
            for(unsigned int y=0;y<height;++y)std::memcpy(rgbaDiagnostic->data()+static_cast<size_t>(y)*width*4,bytes+diagnosticFootprint.Offset+static_cast<size_t>(y)*diagnosticFootprint.Footprint.RowPitch,static_cast<size_t>(width)*4);
            D3D12_RANGE writtenRange{0,0};diagnosticReadback->Unmap(0,&writtenRange);timings.rgbaReadback.add(Clock::now()-begin);
            auto luma10=[&](const unsigned char* px){const unsigned int w10=(unsigned int)px[0]|((unsigned int)px[1]<<8)|((unsigned int)px[2]<<16)|((unsigned int)px[3]<<24);return 0.299*((w10&0x3FF)*(255.0/1023.0))+0.587*(((w10>>10)&0x3FF)*(255.0/1023.0))+0.114*(((w10>>20)&0x3FF)*(255.0/1023.0));};
            auto luma=[&](const unsigned char* px){if(p016Mode)return luma10(px);return 0.299*px[0]+0.587*px[1]+0.114*px[2];};
            const size_t inN=static_cast<size_t>(width)*height;
            double meanIn=0;for(size_t i=0;i<inN;++i)meanIn+=luma(rgbaDiagnostic->data()+i*4);meanIn/=inN;
            double varIn=0;for(size_t i=0;i<inN;++i){const double d=luma(rgbaDiagnostic->data()+i*4)-meanIn;varIn+=d*d;}
            const double stddevIn=std::sqrt(varIn/inN);
            if(rtxVsrEnabled){
                begin=Clock::now();D3D12_RANGE upRange{0,static_cast<SIZE_T>(upscaleReadbackSize)};void* upMapped=nullptr;
                if(!hr(upscaleReadback->Map(0,&upRange,&upMapped),"Map upscale RGBA readback")){timings.rgbaReadback.add(Clock::now()-begin);return false;}
                const auto* upBytes=static_cast<const unsigned char*>(upMapped);
                std::vector<unsigned char> upOut(static_cast<size_t>(outputWidth)*outputHeight*4);
                for(unsigned int y=0;y<outputHeight;++y)std::memcpy(upOut.data()+static_cast<size_t>(y)*outputWidth*4,upBytes+upscaleFootprint.Offset+static_cast<size_t>(y)*upscaleFootprint.Footprint.RowPitch,static_cast<size_t>(outputWidth)*4);
                D3D12_RANGE upWritten{0,0};upscaleReadback->Unmap(0,&upWritten);timings.rgbaReadback.add(Clock::now()-begin);
                const size_t outN=static_cast<size_t>(outputWidth)*outputHeight;
                double meanOut=0;for(size_t i=0;i<outN;++i)meanOut+=luma(upOut.data()+i*4);meanOut/=outN;
                double varOut=0;for(size_t i=0;i<outN;++i){const double d=luma(upOut.data()+i*4)-meanOut;varOut+=d*d;}
                const double stddevOut=std::sqrt(varOut/outN);
                const bool nonBlack=(meanIn<=1.0)||(meanOut>1.0);
                const bool matchesBrightness=std::abs(meanOut-meanIn)<=25.0;
                const bool matchesStructure=stddevOut>=0.5*stddevIn;
                const bool checkOk=nonBlack&&matchesBrightness&&matchesStructure;
                std::printf("RTX VSR readback check: input %ux%u meanLuma=%.2f stddev=%.2f | output %ux%u meanLuma=%.2f stddev=%.2f nonBlack=%s matchesBrightness=%s matchesStructure=%s result=%s\n",width,height,meanIn,stddevIn,outputWidth,outputHeight,meanOut,stddevOut,nonBlack?"yes":"no",matchesBrightness?"yes":"no",matchesStructure?"yes":"no",checkOk?"PASS":"FAIL");
                if(!checkOk){std::fprintf(stderr,"RTX VSR upscale output readback check FAILED (input %ux%u -> output %ux%u)\n",width,height,outputWidth,outputHeight);return false;}
            }
            if(rtxTruehdrEnabled){
                begin=Clock::now();D3D12_RANGE hdrRange{0,static_cast<SIZE_T>(hdrReadbackSize)};void* hdrMapped=nullptr;
                if(!hr(hdrReadback->Map(0,&hdrRange,&hdrMapped),"Map HDR readback")){timings.rgbaReadback.add(Clock::now()-begin);return false;}
                const auto* hdrBytes=static_cast<const unsigned char*>(hdrMapped);
                double meanL=0,varL=0;const size_t hdrN=static_cast<size_t>(outputWidth)*outputHeight;
                for(size_t y=0;y<static_cast<size_t>(outputHeight);++y){const unsigned char* row=hdrBytes+hdrFootprint.Offset+static_cast<size_t>(y)*hdrFootprint.Footprint.RowPitch;for(unsigned int x=0;x<outputWidth;++x)meanL+=luma10(row+x*4);}
                meanL/=hdrN;
                for(size_t y=0;y<static_cast<size_t>(outputHeight);++y){const unsigned char* row=hdrBytes+hdrFootprint.Offset+static_cast<size_t>(y)*hdrFootprint.Footprint.RowPitch;for(unsigned int x=0;x<outputWidth;++x){const double d=luma10(row+x*4)-meanL;varL+=d*d;}}
                const double stddevL=std::sqrt(varL/hdrN);
                D3D12_RANGE hdrWritten{0,0};hdrReadback->Unmap(0,&hdrWritten);timings.rgbaReadback.add(Clock::now()-begin);
                const bool hdrNonBlack=(meanIn<=1.0)||(meanL>0.5);
                const bool hdrStructured=(stddevIn<=0.5)||(stddevL>0.5);
                const bool hdrOk=hdrNonBlack&&hdrStructured;
                std::printf("RTX TrueHDR readback check: output %ux%u meanLuma=%.2f stddev=%.2f nonBlack=%s structured=%s result=%s\n",outputWidth,outputHeight,meanL,stddevL,hdrNonBlack?"yes":"no",hdrStructured?"yes":"no",hdrOk?"PASS":"FAIL");
                if(!hdrOk){std::fprintf(stderr,"RTX TrueHDR output readback check FAILED (output %ux%u)\n",outputWidth,outputHeight);return false;}
            }
        }
        backbuffer->Release();backbuffer=nullptr;cudaReadyValue=copyDoneValue;cudaDoneValue=cudaReadyValue+1;copyDoneValue=cudaReadyValue+2;return true;
    }
    void cleanup(){if(stream)api->syncStream(stream);drainQueue();if(copyList)copyList->Release();for(int i=0;i<2;++i){if(copyAllocs[i]){copyAllocs[i]->Release();copyAllocs[i]=nullptr;}}if(window && IsWindow(window)){MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}}if(rtxVsrEnabled || rtxTruehdrEnabled){rtxNGX.release();}
        if(blitRootSig)blitRootSig->Release();if(blitPso)blitPso->Release();if(rtvHeap)rtvHeap->Release();if(srvHeap)srvHeap->Release();if(d3dCompilerLib)FreeLibrary(d3dCompilerLib);
        if(module)api->unloadModule(module);if(p016ConvModule){api->unloadModule(p016ConvModule);p016ConvModule=0;p016ConvKernel=0;}if(surface)api->destroySurface(surface);if(semaphore)api->destroySemaphore(semaphore);if(stream)api->destroyStream(stream);if(mip)api->destroyMipArray(mip);if(external)api->destroyMemory(external);if(fenceHandle)CloseHandle(fenceHandle);if(textureHandle)CloseHandle(textureHandle);if(completionEvent)CloseHandle(completionEvent);if(rtxVsrEnabled){if(upscaleOutput)upscaleOutput->Release();upscaleOutput=nullptr;if(upscaleReadback)upscaleReadback->Release();upscaleReadback=nullptr;}if(hdrOutput)hdrOutput->Release();if(hdrReadback)hdrReadback->Release();if(fence)fence->Release();if(texture)texture->Release();if(diagnosticReadback)diagnosticReadback->Release();if(backbuffer)backbuffer->Release();if(swap)swap->Release();if(queue)queue->Release();if(device)device->Release();if(window)DestroyWindow(window);UnregisterClassW(L"KadalNVDECD3D12Sequential",GetModuleHandleW(nullptr));}
};
struct QueuedAudio { int64_t ts; AVPacket* pkt; };

struct DecodeState {
    NvApi* api{};IDXGIAdapter1* adapter{};CUcontext context{};int cudaDeviceId=0;Presenter presenter{};unsigned int matrix=1;bool fullRange=false;CUvideodecoder decoder{};std::atomic<bool> failed{false};std::string failure;
    unsigned long long displayed=0,presented=0;unsigned int width=0,height=0,pitch=0;cudaVideoSurfaceFormat outputFormat{};unsigned int bitDepthMinus8=0;bool colorValidated=false,colorPassed=false;unsigned int maxColorError=0;unsigned long long colorErrorsOverOneLsb=0;bool truehdr=false,liveHdr=false;int hdrSourceType=0;
    CUvideotimestamp firstTimestamp=0,lastTimestamp=0;bool haveTimestamp=false;
    std::chrono::steady_clock::time_point firstPresentStart{};std::chrono::steady_clock::time_point lastPresentEnd{};bool haveFirstPresentStart=false,haveLastPresentEnd=false;
    std::mutex queueMutex;std::condition_variable queueChanged;std::deque<CUVIDPARSERDISPINFO> displayQueue;std::unordered_map<int,unsigned int> outstandingPictures;std::thread mappingThread;std::atomic<bool> stopMapping{false};std::atomic<bool> abortMapping{false};std::atomic<bool> stopParsing{false};static constexpr size_t maxQueuedFrames=3;
    AudioOutput* audio = nullptr;  // host-owned; consumed paced in the worker thread
    const AVFormatContext* input = nullptr;int audioIndex = -1;
    std::mutex audioQueueMutex;std::condition_variable audioQueueChanged;std::deque<QueuedAudio> audioQueue;static constexpr size_t maxQueuedAudioPackets=3072;
    bool popAudio(int64_t limitTs, QueuedAudio& out){
        {std::unique_lock<std::mutex> lock(audioQueueMutex);
        if(audioQueue.empty())return false;
        if(audioQueue.front().ts > limitTs)return false;
        out = audioQueue.front();audioQueue.pop_front();}
        audioQueueChanged.notify_all();
        return true;
    }
    std::mutex handoffMutex;std::condition_variable handoffChanged;bool handoffReady=false,handoffComplete=false;
    bool pacingAnchored=false;CUvideotimestamp pacingPtsAnchor=0;std::chrono::steady_clock::time_point pacingWallAnchor{};
    TimingMetric queueIdleWait,decodeBackpressureWait,displayBackpressureWait,paceWait,workerFrame,mapFrame,diagnosticNv12Copy,diagnosticCompare,presentFrame,unmapFrame,parseSubmit,presenterInit,drain;
    unsigned long long paceFrames=0,paceWaitDeadlines=0,paceLateFrames=0,paceInvalidTimestamps=0;size_t maxDisplayQueueDepth=0;
    void reserveTimingSamples(){queueIdleWait.reserve();decodeBackpressureWait.reserve();displayBackpressureWait.reserve();paceWait.reserve();workerFrame.reserve();mapFrame.reserve();diagnosticNv12Copy.reserve();diagnosticCompare.reserve();presentFrame.reserve();unmapFrame.reserve();parseSubmit.reserve();presenterInit.reserve();drain.reserve();presenter.timings.reserve();packKernel.reserve();inference.reserve();presentInterp.reserve();copyPrev.reserve();nv12RgbFloat.reserve();origPresentLatency.reserve();interpPresentLatency.reserve();dequeueMidpointGap.reserve();}
    TimingMetric origPresentLatency,interpPresentLatency,dequeueMidpointGap;
    unsigned long long interpSkipped=0;
    std::thread interpThread;
    std::mutex interpMutex;
    std::condition_variable interpReady,interpDone;
    std::atomic<bool> interpInFlight{false};
    int interpReadySlot=-1;
    int interpDoneSlot=-1;
    RifeState rife{};
    bool rifeMode=false;
    unsigned int rifeMult=2;
    unsigned int upscaleW=0,upscaleH=0;
    unsigned long long presentedInterp=0;
    TimingMetric packKernel,inference,presentInterp,copyPrev,nv12RgbFloat;
    // Stale-skip filter: after a seek, frames from the landing keyframe before the
    // target point are consumed but never presented. -1 disables the filter.
    int64_t seekTargetPts=-1;
    unsigned long long staleSkipped=0;
    std::atomic<bool> parserThreadExited{false};
    std::atomic<bool> workerExited{false};
};
static constexpr unsigned long kDecodeSurfaces=20;

static void setFailure(DecodeState& s,const char* message){
    bool expected=false;
    {std::lock_guard<std::mutex> lock(s.interpMutex);if(s.failed.compare_exchange_strong(expected,true))s.failure=message;}
    {std::lock_guard<std::mutex> lock(s.queueMutex);s.queueChanged.notify_all();}
    s.interpReady.notify_all();
}
static void releaseOutstandingPicture(DecodeState& s,int pictureIndex){
    {std::lock_guard<std::mutex> lock(s.queueMutex);auto it=s.outstandingPictures.find(pictureIndex);if(it!=s.outstandingPictures.end()){if(--it->second==0)s.outstandingPictures.erase(it);}}
    s.queueChanged.notify_all();
}
static bool paceFrame(DecodeState& s,CUvideotimestamp pts){
    ++s.paceFrames;
    if(pts<0){++s.paceInvalidTimestamps;return true;}
    const auto now=std::chrono::steady_clock::now();
    int64_t audioPts=0;
    if(s.audio&&getAudioClockPts(*s.audio,&audioPts)&&std::abs(pts-audioPts)<50000000LL){
        ++s.audio->masterClockHits;
        s.pacingWallAnchor=now;s.pacingPtsAnchor=audioPts;s.pacingAnchored=true;
        const int64_t diff100ns=pts-audioPts;
        if(diff100ns<=0){++s.paceLateFrames;return !s.abortMapping.load()&&!s.failed.load();}
        ++s.paceWaitDeadlines;
        const auto deadline=now+std::chrono::nanoseconds(diff100ns*100LL);
        std::unique_lock<std::mutex> lock(s.queueMutex);
        const auto waitStart=std::chrono::steady_clock::now();
        s.queueChanged.wait_until(lock,deadline,[&]{return s.abortMapping.load()||s.failed.load();});
        s.paceWait.add(std::chrono::steady_clock::now()-waitStart);
        return !s.abortMapping.load()&&!s.failed.load();
    }
    if(!s.pacingAnchored||pts<s.pacingPtsAnchor){s.pacingWallAnchor=now;s.pacingPtsAnchor=pts;s.pacingAnchored=true;return true;}
    const auto delta=std::chrono::nanoseconds((static_cast<long long>(pts)-static_cast<long long>(s.pacingPtsAnchor))*100);
    const auto deadline=s.pacingWallAnchor+delta;
    if(deadline<=now){++s.paceLateFrames;}else ++s.paceWaitDeadlines;
    std::unique_lock<std::mutex> lock(s.queueMutex);
    if(deadline>now){const auto waitStart=std::chrono::steady_clock::now();s.queueChanged.wait_until(lock,deadline,[&]{return s.abortMapping.load()||s.failed.load();});s.paceWait.add(std::chrono::steady_clock::now()-waitStart);}
    return !s.abortMapping.load()&&!s.failed.load();
}

// Interp dispatch thread: waits for handoff, runs ORT, signals done. No swapchain/present calls.
static void mappingInterpThreadMain(DecodeState* state){
    auto& s = *state;
    if(!s.failed.load()){
        if(!cuok(s.api->setCurrent(s.context),"cuCtxSetCurrent interp thread")){{std::unique_lock<std::mutex> lock(s.interpMutex);s.interpInFlight.store(false);s.interpReadySlot = -1;s.interpDone.notify_all();}setFailure(s,"Could not make CUDA context current on interp dispatch thread");return;}
        for(;;){
            int slot = -1;
            {
                std::unique_lock<std::mutex> lock(s.interpMutex);
                s.interpReady.wait(lock,[&]{return s.stopMapping.load()||s.abortMapping.load()||s.failed.load()||s.interpReadySlot >= 0;});
                if(s.abortMapping.load()||s.failed.load()||s.stopMapping.load()){s.interpInFlight.store(false);s.interpReadySlot = -1;s.interpDone.notify_all();return;}
                if(s.interpReadySlot < 0) continue;
                slot = s.interpReadySlot;
                s.interpReadySlot = -1;
            }
            const bool ok = interpRunORT(s.rife, *s.api, s.presenter.stream, s.inference);
            {
                std::unique_lock<std::mutex> lock(s.interpMutex);
                s.interpInFlight.store(false);
                s.interpDoneSlot = slot;
                s.interpDone.notify_all();
            }
            if(!ok) setFailure(s, "Native RIFE ORT inference failed on interp thread");
        }
    }
}

static void mappingThreadMain(DecodeState* state){
    auto& s=*state;
    if(!cuok(s.api->setCurrent(s.context),"cuCtxSetCurrent mapping thread")){setFailure(s,"Could not make CUDA context current on NVDEC mapping thread");s.workerExited.store(true);return;}
    // Audio setup/teardown happen on this thread so WASAPI/COM state stays on one thread
    if(s.audio && s.audioIndex>=0 && s.input){audioSetup(*s.audio, s.input, s.audioIndex);}
    if(s.rifeMode && s.rife.initialized){s.interpThread = std::thread([state]{mappingInterpThreadMain(state);});}
    for(;;){
        bool audioPaused=false;
        while(paused.load()){
            if(s.abortMapping.load()||s.failed.load()||s.stopMapping.load())break;
            if(s.presented>0&&!s.presenter.applyPendingResize()){setFailure(s,"window resize failed");break;}
            s.pacingAnchored=false;
            if(!audioPaused&&s.audio&&s.audio->enabled&&s.audio->audioClient&&s.audio->started){s.audio->audioClient->Stop();audioPaused=true;}
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        if(audioPaused&&!s.abortMapping.load()&&!s.failed.load()&&!s.stopMapping.load()){if(s.audio&&s.audio->enabled&&s.audio->audioClient&&s.audio->started){s.audio->audioClient->Start();}}
        if(s.abortMapping.load()||s.failed.load())break;
        if(s.presented>0&&!s.presenter.applyPendingResize()){setFailure(s,"window resize failed");break;}
        CUVIDPARSERDISPINFO info{};bool haveFrame=false;
        {std::unique_lock<std::mutex> lock(s.queueMutex);const auto waitStart=std::chrono::steady_clock::now();s.queueChanged.wait_for(lock,std::chrono::milliseconds(10),[&]{return s.abortMapping.load()||!s.displayQueue.empty()||s.stopMapping.load()||s.failed.load();});s.queueIdleWait.add(std::chrono::steady_clock::now()-waitStart);
            if(s.abortMapping.load()||s.failed.load())break;
            if(s.displayQueue.empty()){if(s.stopMapping.load()){break;}continue;}
            info=s.displayQueue.front();s.displayQueue.pop_front();haveFrame=true;s.queueChanged.notify_all();}
        if(!haveFrame)continue;
        // After a seek the demuxer lands on the keyframe before the target — the
        // frames from that keyframe to the target point are stale content. Consume
        // them (map + unmap + release so the dpb drains) but never pace/present/drain
        // audio for them, so the video jumps to the target.
        if(s.seekTargetPts >= 0 && info.timestamp < s.seekTargetPts){
            QueuedAudio qa;
            while(s.popAudio(s.seekTargetPts - 1, qa)){ av_packet_free(&qa.pkt); }
            CUdeviceptr stalePtr=0;unsigned int stalePitch=0;
            CUVIDPROCPARAMS proc{};proc.progressive_frame=info.progressive_frame;proc.top_field_first=info.top_field_first;proc.unpaired_field=info.repeat_first_field==-1;proc.output_stream=s.presenter.stream;
            auto stageStart=std::chrono::steady_clock::now();CUresult r=s.api->mapFrame(s.decoder,info.picture_index,reinterpret_cast<unsigned long long*>(&stalePtr),&stalePitch,&proc);s.mapFrame.add(std::chrono::steady_clock::now()-stageStart);
            if(r==CUDA_SUCCESS)s.api->unmapFrame(s.decoder,stalePtr);
            ++s.staleSkipped;
            releaseOutstandingPicture(s,info.picture_index);
            continue;
        }
        const auto workerStart=std::chrono::steady_clock::now();
        CUdeviceptr devicePtr=0;unsigned int pitch=0;CUVIDPROCPARAMS proc{};proc.progressive_frame=info.progressive_frame;proc.top_field_first=info.top_field_first;proc.unpaired_field=info.repeat_first_field==-1;proc.output_stream=s.presenter.stream;
        auto stageStart=std::chrono::steady_clock::now();CUresult r=s.api->mapFrame(s.decoder,info.picture_index,reinterpret_cast<unsigned long long*>(&devicePtr),&pitch,&proc);s.mapFrame.add(std::chrono::steady_clock::now()-stageStart);
        if(r!=CUDA_SUCCESS){releaseOutstandingPicture(s,info.picture_index);setFailure(s,"cuvidMapVideoFrame failed");cuok(r,"cuvidMapVideoFrame");break;}
        s.pitch=pitch;s.lastTimestamp=info.timestamp;if(!s.haveTimestamp){s.firstTimestamp=info.timestamp;s.haveTimestamp=true;}
        // Target reached — release the stale filter and drain any stale audio that
        // could be queued for audio already past the target (landing keyframe may be
        // at/after the target point).
        if(s.seekTargetPts >= 0){QueuedAudio qa;while(s.popAudio(s.seekTargetPts - 1, qa)){av_packet_free(&qa.pkt);}s.seekTargetPts = -1;}
        // Keep WASAPI ring buffer topped up (~250ms lookahead) so master audio clock anchors immediately and never starves
        if(!s.failed.load() && s.audio && info.timestamp>=0){
            QueuedAudio qa;
            const int64_t limitTs=info.timestamp+2500000LL;
            while(s.popAudio(limitTs, qa)){ audioDecodePacket(*s.audio, qa.pkt, qa.ts); av_packet_free(&qa.pkt); }
        }
        CUdeviceptr srcPtr=devicePtr;unsigned int srcPitch=pitch;
        if(s.bitDepthMinus8==2){
            // Native 10-bit: pass the NVDEC P016 surface straight through the
            // presenter (no 8-bit conversion); the presenter launches the native
            // p016 -> 10-bit RGBA kernel against the 10-bit output texture.
        }
        if (!s.failed.load() && s.rifeMode && s.rife.initialized) {
            stageStart = std::chrono::steady_clock::now();
            unsigned int w = s.width, h = s.height, sh = h, p = srcPitch, m = s.matrix, full = s.fullRange ? 1u : 0u;
            CUresult r3;
            if(s.bitDepthMinus8==2 && s.rife.p016ToRgbFloat){
                unsigned int bd = s.bitDepthMinus8;int hm = s.presenter.hdrConvertMode;
                void* argsRgb10[] = {&srcPtr, &p, &sh, &w, &h, &bd, &m, &full, (void*)&s.rife.currentBuf, &hm};
                r3 = s.api->launchKernel(s.rife.p016ToRgbFloat, (w+15)/16, (h+15)/16, 1, 16, 16, 1, 0, s.presenter.stream, argsRgb10, nullptr);
            } else {
                void* argsRgb[] = {&srcPtr, &p, &sh, &w, &h, &m, &full, (void*)&s.rife.currentBuf};
                r3 = s.api->launchKernel(s.rife.nv12ToRgbFloat, (w+15)/16, (h+15)/16, 1, 16, 16, 1, 0, s.presenter.stream, argsRgb, nullptr);
            }
            s.nv12RgbFloat.add(std::chrono::steady_clock::now() - stageStart);
            if(r3 != CUDA_SUCCESS) { cuok(r3, (s.bitDepthMinus8==2 && s.rife.p016ToRgbFloat) ? "Launch p016_to_rgb_float kernel" : "Launch nv12_to_rgb_float kernel"); setFailure(s, "rgb_float kernel launch failed"); }
            else if (s.rife.hasPrevFrame) {
                const unsigned int subFrames = (s.rifeMult >= 4u) ? 3u : 1u;
                const int64_t deltaPts = (s.rife.prevFramePts >= 0 && info.timestamp > s.rife.prevFramePts && (info.timestamp - s.rife.prevFramePts) <= 2500000)
                    ? (info.timestamp - s.rife.prevFramePts)
                    : (s.presented > 0 ? (int64_t)((double)(info.timestamp - s.firstTimestamp) / (double)s.presented + 0.5) : 416667);
                const int64_t basePts = (s.rife.prevFramePts >= 0 && info.timestamp > s.rife.prevFramePts) ? s.rife.prevFramePts : (info.timestamp - deltaPts);
                for (unsigned int k = 1u; k <= subFrames && !s.failed.load() && !s.stopMapping.load() && !s.abortMapping.load(); ++k) {
                    const float t = (float)k / (float)(subFrames + 1u);
                    if (s.interpInFlight.load()) { s.interpSkipped++; continue; }
                    if (!packInference(s.rife, *s.api, s.presenter.stream, s.packKernel, t)) { setFailure(s, "Native RIFE pack kernel failed"); break; }
                    { std::unique_lock<std::mutex> lock(s.interpMutex); s.interpReadySlot = (int)k; s.interpInFlight.store(true); s.interpReady.notify_all(); }
                    bool interpDone = false;
                    { std::unique_lock<std::mutex> lock(s.interpMutex); s.interpDone.wait_for(lock, std::chrono::milliseconds(60), [&]{ return !s.interpInFlight.load() || s.stopMapping.load() || s.abortMapping.load() || s.failed.load(); }); interpDone = !s.interpInFlight.load(); }
                    if (!interpDone || s.failed.load()) { s.interpSkipped++; continue; }
                    if (s.pacingAnchored && info.timestamp >= 0 && s.presented > 0) {
                        const int64_t subPts = basePts + (deltaPts * (int64_t)k) / (int64_t)(subFrames + 1u);
                        const auto interpTarget = s.pacingWallAnchor + std::chrono::nanoseconds((static_cast<long long>(subPts) - static_cast<long long>(s.pacingPtsAnchor)) * 100);
                        s.dequeueMidpointGap.add(interpTarget - workerStart);
                        s.interpPresentLatency.add(std::chrono::steady_clock::now() - interpTarget);
                        if (paceFrame(s, subPts)) {
                            unsigned long long surf = s.presenter.surface;
                            void* argsOut[] = {&s.rife.outBuf, &s.width, &s.height, &surf};
                            if (!s.presenter.presentInterpFrame(s.bitDepthMinus8 == 2 ? s.rife.rgbFloatToRgba10 : s.rife.rgbFloatToRgba8, argsOut, (s.width + 15) / 16, (s.height + 15) / 16, nullptr)) {
                                setFailure(s, "Interp frame presentation failed");
                                break;
                            }
                            ++s.presentedInterp; s.rife.inferredFrames++;
                        }
                    }
                }
            }
        }
        if(!paceFrame(s,info.timestamp)){s.api->unmapFrame(s.decoder,devicePtr);releaseOutstandingPicture(s,info.picture_index);break;}
        const bool captureDiagnostic=!s.colorValidated;std::vector<unsigned char> nv12Diagnostic,rgbaDiagnostic;
        if(captureDiagnostic){const size_t sourceBytes=static_cast<size_t>(pitch)*(s.height+(s.height+1u)/2u);
            stageStart=std::chrono::steady_clock::now();const CUresult syncResult=s.api->syncStream(s.presenter.stream);s.diagnosticNv12Copy.add(std::chrono::steady_clock::now()-stageStart);
            if(!cuok(syncResult,"Sync output stream before diagnostic readback")){setFailure(s,"Could not sync output stream for diagnostic reference");}
            else if(s.bitDepthMinus8==2){
                if(pitch<s.width*2u){setFailure(s,"NVDEC pitch is smaller than the visible width for 10-bit");}
                else{
                    std::vector<unsigned char> p016Raw(sourceBytes);
                    stageStart=std::chrono::steady_clock::now();const CUresult copyResult=s.api->copyDtoH(p016Raw.data(),devicePtr,sourceBytes);s.diagnosticNv12Copy.add(std::chrono::steady_clock::now()-stageStart);
                    if(!cuok(copyResult,"Copy first P016 frame for diagnostic color reference")){setFailure(s,"Could not copy diagnostic P016 reference");}
                    else{
                        std::vector<unsigned char> hostPacked(static_cast<size_t>(s.width)*s.height*4);
                        hostConvertP016ToRgba10(p016Raw.data(),pitch,s.height /*surfaceHeight*/,s.bitDepthMinus8,s.fullRange,s.matrix,s.width,s.height,hostPacked.data(),s.presenter.hdrConvertMode);
                        nv12Diagnostic=hostPacked;
                    }
                }
            }
            else{
                if(pitch<s.width){setFailure(s,"NVDEC pitch is smaller than the visible width");}
                else{
                    nv12Diagnostic.resize(sourceBytes);
                    stageStart=std::chrono::steady_clock::now();const CUresult copyResult=s.api->copyDtoH(nv12Diagnostic.data(),devicePtr,sourceBytes);s.diagnosticNv12Copy.add(std::chrono::steady_clock::now()-stageStart);
                    if(!cuok(copyResult,"Copy first NV12 frame for diagnostic color reference")){setFailure(s,"Could not copy diagnostic NV12 reference");}
                }
            }
        }
        if(!s.failed.load()){if(!s.haveFirstPresentStart){s.firstPresentStart=std::chrono::steady_clock::now();s.haveFirstPresentStart=true;}stageStart=std::chrono::steady_clock::now();const bool presentOk=s.presenter.presentFrame(srcPtr,srcPitch,s.height,captureDiagnostic?&rgbaDiagnostic:nullptr);s.presentFrame.add(std::chrono::steady_clock::now()-stageStart);if(!presentOk)setFailure(s,"CUDA conversion or D3D12 presentation failed");else{++s.presented;const auto origActual=std::chrono::steady_clock::now();s.lastPresentEnd=origActual;s.haveLastPresentEnd=true;if(s.pacingAnchored&&info.timestamp>=0){const auto origTarget=s.pacingWallAnchor+std::chrono::nanoseconds((static_cast<long long>(info.timestamp)-static_cast<long long>(s.pacingPtsAnchor))*100);s.origPresentLatency.add(origActual-origTarget);}}}
        if (!s.failed.load() && s.rifeMode && s.rife.initialized) {
            stageStart = std::chrono::steady_clock::now();
            unsigned int copyTotal = 3u * s.height * s.width;
            void* argsCopy[] = {&s.rife.currentBuf, &s.rife.prevBuf, (void*)&s.height, (void*)&s.width};
            s.api->launchKernel(s.rife.copyPrevFromCurrent, (copyTotal+255)/256, 1, 1, 256, 1, 1, 0, s.presenter.stream, argsCopy, nullptr);
            s.copyPrev.add(std::chrono::steady_clock::now() - stageStart);
            s.rife.hasPrevFrame = true;
            s.rife.prevFramePts = info.timestamp;
        }
        if(!s.failed.load()&&captureDiagnostic){stageStart=std::chrono::steady_clock::now();ColorCheckResult check;if(s.bitDepthMinus8==2){check=comparePacked10ToHost(nv12Diagnostic.data(),rgbaDiagnostic.data(),s.width,s.height);}else{check=compareNv12ToRgba8(nv12Diagnostic.data(),rgbaDiagnostic.data(),srcPitch,s.height,s.width,s.height,s.matrix,s.fullRange);}s.diagnosticCompare.add(std::chrono::steady_clock::now()-stageStart);s.colorValidated=true;s.maxColorError=check.maxChannelError;s.colorErrorsOverOneLsb=check.channelsOverOneLsb;s.colorPassed=check.maxChannelError<=1;std::printf("Diagnostic color check: channels=%llu maxChannelError=%u LSB channelsOver1LSB=%llu tolerance=1LSB reference=BT.%s %s (%s host readback only)\n",static_cast<unsigned long long>(s.width)*s.height*4,check.maxChannelError,check.channelsOverOneLsb,s.matrix==0?"601":s.matrix==2?"2020":"709",s.fullRange?"full":"limited",s.bitDepthMinus8==2?"10-bit":"8-bit");if(!s.colorPassed)setFailure(s,s.bitDepthMinus8==2?"GPU 10-bit RGBA output differs from the CPU reference by more than 1 LSB":"GPU NV12-to-RGBA8 output differs from the CPU reference by more than 1 LSB");}
        if(s.presented==1)std::printf("Presented first NVDEC frame: %ux%u pitch=%u PTS10MHz=%lld matrix=%s range=%s bitDepth=%u\n",s.width,s.height,srcPitch,(long long)info.timestamp,s.matrix==0?"BT.601":s.matrix==2?"BT.2020":"BT.709",s.fullRange?"full":"limited",(unsigned int)(s.bitDepthMinus8+8));
        // (Audio already fed ahead of paceFrame above to drive WASAPI master clock)
        stageStart=std::chrono::steady_clock::now();r=s.api->unmapFrame(s.decoder,devicePtr);s.unmapFrame.add(std::chrono::steady_clock::now()-stageStart);releaseOutstandingPicture(s,info.picture_index);if(r!=CUDA_SUCCESS){setFailure(s,"cuvidUnmapVideoFrame failed");cuok(r,"cuvidUnmapVideoFrame");break;}
        s.workerFrame.add(std::chrono::steady_clock::now()-workerStart);
        if(s.failed.load())break;
    }
    if(s.audio){
        const bool drainAudio = !s.abortMapping.load() && !s.failed.load();
        QueuedAudio qa;
        if(drainAudio){while(s.popAudio(INT64_MAX, qa)){audioDecodePacket(*s.audio, qa.pkt);av_packet_free(&qa.pkt);}}
        else {while(s.popAudio(INT64_MAX, qa)){av_packet_free(&qa.pkt);}}
        if(drainAudio){audioFlush(*s.audio);}
        std::printf("Audio: frames=%llu samples=%lld masterClockHits=%llu enabled=%s\n",s.audio->framesWritten,(long long)s.audio->samplesWritten,s.audio->masterClockHits,s.audio->enabled?"yes":"no");
        
        teardownAudio(*s.audio);
        s.audio = nullptr;
        s.input = nullptr;
        s.audioIndex = -1;
    }
    s.queueChanged.notify_all();
    // Signal interp dispatch thread to exit and join it (worker owns it)
    { std::lock_guard<std::mutex> lock(s.interpMutex); s.stopMapping.store(true); }
    s.interpReady.notify_all();
    
    if(s.interpThread.joinable()){s.interpThread.join();}
    const CUresult clearResult=s.api->setCurrent(nullptr);if(clearResult!=CUDA_SUCCESS)cuok(clearResult,"Clear CUDA context on mapping thread");
    s.workerExited.store(true);
}
static void stopMapping(DecodeState& s,bool abort){
    {std::lock_guard<std::mutex> lock(s.queueMutex);s.stopMapping.store(true);s.abortMapping.store(abort);if(abort){s.displayQueue.clear();s.outstandingPictures.clear();}}
    s.queueChanged.notify_all();
    if(s.mappingThread.joinable())s.mappingThread.join();
}

static int CUDAAPI onSequence(void* user,CUVIDEOFORMAT* f){
    auto& s=*static_cast<DecodeState*>(user);if(s.stopParsing.load()){s.workerExited.store(true);return 0;}if(!cuok(s.api->setCurrent(s.context),"cuCtxSetCurrent parser thread")){setFailure(s,"Could not make CUDA context current on parser thread");return 0;}CUVIDDECODECAPS caps{};caps.eCodecType=f->codec;caps.eChromaFormat=f->chroma_format;caps.nBitDepthMinus8=f->bit_depth_luma_minus8;
    CUresult r=s.api->getCaps(&caps);if(r!=CUDA_SUCCESS||!caps.bIsSupported){std::fprintf(stderr,"NVDEC caps: r=%d supported=%d maxW=%u maxH=%u minW=%u minH=%u (codec=%d chroma=%d bitDepthMinus8=%u)\n",(int)r,(int)caps.bIsSupported,caps.nMaxWidth,caps.nMaxHeight,caps.nMinWidth,caps.nMinHeight,(int)f->codec,(int)f->chroma_format,(unsigned int)f->bit_depth_luma_minus8);setFailure(s,"NVDEC reports codec/chroma/bit-depth unsupported");return 0;}
    if(f->chroma_format!=cudaVideoChromaFormat_420||f->bit_depth_luma_minus8>2||(f->codec!=cudaVideoCodec_H264&&f->codec!=cudaVideoCodec_HEVC&&f->codec!=cudaVideoCodec_VP9&&f->codec!=kCodecAV1)){setFailure(s,"one-frame presentation POC currently supports H.264/HEVC/VP9/AV1 4:2:0 8/10-bit only");return 0;}
    if(f->coded_width>caps.nMaxWidth||f->coded_height>caps.nMaxHeight||f->coded_width<caps.nMinWidth||f->coded_height<caps.nMinHeight){setFailure(s,"coded resolution is outside NVDEC capability limits");return 0;}
    if(s.decoder){setFailure(s,"midstream format change is outside this first POC");return 0;}
    s.width=f->display_area.right-f->display_area.left;s.height=f->display_area.bottom-f->display_area.top;s.bitDepthMinus8=f->bit_depth_luma_minus8;
    s.outputFormat=s.bitDepthMinus8?cudaVideoSurfaceFormat_P016:cudaVideoSurfaceFormat_NV12;
    // Native 10-bit path: the presenter keeps the P016 surface on the GPU —
    // no 8-bit conversion buffer is allocated.
    {std::lock_guard<std::mutex> lh(s.handoffMutex);s.handoffReady=true;}s.handoffChanged.notify_all();
    {std::unique_lock<std::mutex> lh(s.handoffMutex);s.handoffChanged.wait(lh,[&]{return s.handoffComplete||s.failed.load();});}
    if(s.failed.load())return 0;
    // This first probe intentionally uses a conservative fixed DPB size for the
    // older stable NVDECODE headers used here. Production must size surfaces from
    // the active SDK's sequence metadata and actual codec/profile capabilities.
    CUVIDDECODECREATEINFO ci{};ci.ulWidth=f->coded_width;ci.ulHeight=f->coded_height;ci.ulNumDecodeSurfaces=kDecodeSurfaces;ci.CodecType=f->codec;ci.ChromaFormat=f->chroma_format;ci.ulCreationFlags=cudaVideoCreate_PreferCUVID;ci.bitDepthMinus8=s.bitDepthMinus8;ci.OutputFormat=s.outputFormat;ci.DeinterlaceMode=cudaVideoDeinterlaceMode_Weave;ci.ulNumOutputSurfaces=4;ci.ulTargetWidth=s.width;ci.ulTargetHeight=s.height;ci.display_area={(short)f->display_area.left,(short)f->display_area.top,(short)f->display_area.right,(short)f->display_area.bottom};
    r=s.api->createDecoder(&s.decoder,&ci);if(r!=CUDA_SUCCESS){setFailure(s,"cuvidCreateDecoder failed");cuok(r,"cuvidCreateDecoder");return 0;}
    std::printf("NVDEC sequence: codec=%d coded=%ux%u display=%ux%u chroma=%d bitDepth=%u output=%s decodeSurfaces=%lu\n",(int)f->codec,f->coded_width,f->coded_height,s.width,s.height,(int)f->chroma_format,s.bitDepthMinus8+8,s.outputFormat==cudaVideoSurfaceFormat_NV12?"NV12":"P016",kDecodeSurfaces);
    s.workerExited.store(false);
    try{s.mappingThread=std::thread(mappingThreadMain,&s);}catch(...){setFailure(s,"Could not start NVDEC mapping thread");s.workerExited.store(true);return 0;}
    return 1; // keep parser's explicitly supplied decode-surface count
}
static int CUDAAPI onDecode(void* user,CUVIDPICPARAMS* pic){auto& s=*static_cast<DecodeState*>(user);{std::unique_lock<std::mutex> lock(s.queueMutex);const auto waitStart=std::chrono::steady_clock::now();s.queueChanged.wait(lock,[&]{return s.failed.load()||s.stopParsing.load()||s.outstandingPictures.find(pic->CurrPicIdx)==s.outstandingPictures.end();});s.decodeBackpressureWait.add(std::chrono::steady_clock::now()-waitStart);}if(s.failed.load()||s.stopParsing.load())return 0;CUresult r=s.api->decodePicture(s.decoder,pic);if(r!=CUDA_SUCCESS){setFailure(s,"cuvidDecodePicture failed");cuok(r,"cuvidDecodePicture");return 0;}return 1;}
static int CUDAAPI onDisplay(void* user,CUVIDPARSERDISPINFO* info){auto& s=*static_cast<DecodeState*>(user);if(!info)return 1;if(s.failed.load()||s.stopParsing.load())return 0;++s.displayed;{std::unique_lock<std::mutex> lock(s.queueMutex);const auto waitStart=std::chrono::steady_clock::now();s.queueChanged.wait(lock,[&]{return s.failed.load()||s.stopParsing.load()||s.displayQueue.size()<DecodeState::maxQueuedFrames;});s.displayBackpressureWait.add(std::chrono::steady_clock::now()-waitStart);if(s.failed.load()||s.stopParsing.load())return 0;s.displayQueue.push_back(*info);++s.outstandingPictures[info->picture_index];s.maxDisplayQueueDepth=std::max(s.maxDisplayQueueDepth,s.displayQueue.size());}s.queueChanged.notify_all();return 1;}

static void reportTimings(const DecodeState& s,double elapsedSeconds){
    std::printf("Timing overview: totalElapsed=%.3fs presenterInit=%.3fms drain=%.3fms maxDisplayQueue=%zu paceFrames=%llu paceWaitDeadlines=%llu paceLateFrames(worker-start)=%llu paceInvalidTimestamps=%llu\n",elapsedSeconds,s.presenterInit.totalUs/1000.0,s.drain.totalUs/1000.0,s.maxDisplayQueueDepth,s.paceFrames,s.paceWaitDeadlines,s.paceLateFrames,s.paceInvalidTimestamps);
    s.origPresentLatency.report("Original present latency vs target PTS (completion after presentFrame)");
    if(s.rifeMode){s.interpPresentLatency.report("Interp present completion offset vs ESTIMATED midpoint between prev and current frames (period estimate; not the exact prev/current midpoint)");s.dequeueMidpointGap.report("Worker dequeue→midpoint-target gap (positive = worker dequeued before midpoint)");}
    s.parseSubmit.report("parserSubmit (includes callback/backpressure time)");
    s.queueIdleWait.report("mappingWorkerQueueWait");s.displayBackpressureWait.report("displayCallbackBackpressure");s.decodeBackpressureWait.report("decodeCallbackBackpressure");s.paceWait.report("paceFrameActualWait");
    s.workerFrame.report("mappingWorkerFrame (pace through unmap)");s.mapFrame.report("cuvidMapVideoFrame");s.diagnosticNv12Copy.report("firstFrameNV12DiagnosticCopy");s.diagnosticCompare.report("firstFrameCPUColorCompare");s.presentFrame.report("presentFrameTotal");s.unmapFrame.report("cuvidUnmapVideoFrame");s.presenterInit.report("presenterInit");s.drain.report("stopMappingDrain");
    const auto& t=s.presenter.timings;
    t.cudaWaitSubmit.report("cuWaitExternalSemaphoresAsync API");t.kernelLaunchSubmit.report("cuLaunchKernel API");t.cudaSignalSubmit.report("cuSignalExternalSemaphoresAsync API");t.cudaStreamSync.report("cuStreamSynchronize blocking");
    t.d3dQueueWaitSubmit.report("ID3D12CommandQueue::Wait API");t.backbufferAcquire.report("swapchainGetBuffer");t.commandObjects.report("CreateCommandAllocator+CreateCommandList");t.commandRecordClose.report("commandRecord+Close");t.executeSubmit.report("ExecuteCommandLists API");t.signalSubmit.report("queueSignal API");t.presentCall.report("IDXGISwapChain::Present(1,0) CPU call");t.fenceArm.report("SetEventOnCompletion API");t.fenceWait.report("WaitForSingleObject fence");t.rgbaReadback.report("firstFrameRGBADiagnosticReadback");
    t.rtxEvaluate.report("RTX VSR evaluate (sync wait)");
    for(const auto& result:t.presentResults)std::printf("Present HRESULT: 0x%08lx count=%llu\n",static_cast<unsigned long>(result.first),result.second);
    if(s.rifeMode){
        std::printf("RIFE mode: %ux currentBuf->ORT->%s surface; orig frames presented via existing %s path\n",s.rifeMult,s.bitDepthMinus8==2?"RGBA10":"RGBA8",s.bitDepthMinus8==2?"p016_to_rgba10":"nv12_rgba8");
        std::printf("RIFE inference: mult=%ux presentedInterp=%llu interpSkipped=%llu inferenceTotal=%.1fms copyPrev=%.1fms nv12RgbFloat=%.1fms\n",s.rifeMult,s.presentedInterp,s.interpSkipped,s.inference.totalUs/1000.0,s.copyPrev.totalUs/1000.0,s.nv12RgbFloat.totalUs/1000.0);
        s.nv12RgbFloat.report(s.bitDepthMinus8==2?"p016_to_rgb_float kernel (into currentBuf)":"nv12_to_rgb_float kernel (into currentBuf)");
        s.packKernel.report("pack_prev_current kernel (prev+current -> packBuf)");
        s.inference.report("Native RIFE inference (pack + ORT + present interp)");
        s.copyPrev.report("copy_prev_from_current kernel (current -> prev)");
    }
    std::printf("Timing note: asynchronous API submit times do not measure GPU execution; presentFrameTotal contains its substage metrics, and parserSubmit overlaps the mapping worker, so these values must not be summed as disjoint wall time. Percentiles use at most %zu samples per metric.\n",TimingMetric::maxSamples);
}


static LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* ep){
    auto ctx = ep->ExceptionRecord;
    void* addr = ep->ContextRecord ? (void*)(uintptr_t)ep->ContextRecord->Rip : nullptr;
    HMODULE mod = NULL;
    DWORD rva = 0;
    if (addr) {
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (const char*)addr, &mod)) {
            char modNameA[MAX_PATH] = {};
            GetModuleFileNameA(mod, modNameA, MAX_PATH);
            rva = (DWORD)((unsigned char*)addr - (unsigned char*)mod);
            std::fprintf(stderr, "UNHANDLED: code=0x%08lX flags=0x%08lX addr=0x%p mod=%s rva=0x%lX\n",
                (unsigned long)ctx->ExceptionCode, (unsigned long)ctx->ExceptionFlags, addr, modNameA, (unsigned long)rva);
            return EXCEPTION_CONTINUE_SEARCH;
        }
        std::fprintf(stderr, "UNHANDLED: code=0x%08lX flags=0x%08lX addr=0x%p mod=<unknown>\n",
            (unsigned long)ctx->ExceptionCode, (unsigned long)ctx->ExceptionFlags, addr);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    std::fprintf(stderr, "UNHANDLED: code=0x%08lX flags=0x%08lX addr=<null>\n",
        (unsigned long)ctx->ExceptionCode, (unsigned long)ctx->ExceptionFlags);
    return EXCEPTION_CONTINUE_SEARCH;
}

static std::string wideToUtf8(const std::wstring& w){
    if(w.empty())return{};
    const int n=WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,nullptr,0,nullptr,nullptr);
    if(n<=0)return{};
    std::string s; s.resize(static_cast<size_t>(n)-1);
    WideCharToMultiByte(CP_UTF8,0,w.c_str(),-1,s.data(),n,nullptr,nullptr);
    return s;
}
int wmain(int argc,wchar_t** argv){
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetUnhandledExceptionFilter(unhandledExceptionFilter);
    std::setvbuf(stdout,nullptr,_IONBF,0);std::setvbuf(stderr,nullptr,_IONBF,0);
    if(argc<4){std::fprintf(stderr,"Usage: nvdec_present_probe.exe <video-file> <601|709|2020|auto> <limited|full|auto> [--rife] [--rife-mult <2|4>] [--upscale <WxH>] [--truehdr] [--live-hdr] [--display-hdr]\n");return 2;}
    const std::string matrixArg=wideToUtf8(argv[2]),rangeArg=wideToUtf8(argv[3]);
    if(matrixArg!="601"&&matrixArg!="709"&&matrixArg!="2020"&&matrixArg!="auto"){std::fprintf(stderr,"Usage: <601|709|2020|auto>\n");return 2;}
    if(rangeArg!="limited"&&rangeArg!="full"&&rangeArg!="auto"){std::fprintf(stderr,"Usage: <limited|full|auto>\n");return 2;}
    bool rifeMode = false;
    unsigned int rifeMult = 2;
    unsigned int upscaleW=0,upscaleH=0;
    bool truehdr=false,liveHdr=false,displayHdr=false;
    for(int i=4;i<argc;++i){
        std::string a=wideToUtf8(argv[i]);
        if(a=="--rife"){rifeMode=true;}
        else if(a=="--rife-mult"){
            if(i+1>=argc){std::fprintf(stderr,"--rife-mult requires <2|4>\n");return 2;}
            std::string v=wideToUtf8(argv[++i]);
            if(v=="2"){rifeMode=true;rifeMult=2;}
            else if(v=="4"){rifeMode=true;rifeMult=4;}
            else{std::fprintf(stderr,"--rife-mult supports 2 or 4 (got %s)\n",v.c_str());return 2;}
        }
        else if(a=="--truehdr"){truehdr=true;}
        else if(a=="--live-hdr"){truehdr=true;liveHdr=true;displayHdr=true;}
        else if(a=="--display-hdr"){displayHdr=true;}
        else if(a=="--upscale"){
            if(i+1>=argc){std::fprintf(stderr,"--upscale requires <WxH>\n");return 2;}
            std::string v=wideToUtf8(argv[i+1]);unsigned int w=0,h=0;
            if(std::sscanf(v.c_str(),"%ux%u",&w,&h)!=2||w==0||h==0){std::fprintf(stderr,"--upscale requires <W>x<H>, e.g. 2560x1440\n");return 2;}
            upscaleW=w;upscaleH=h;i++;
        }else{std::fprintf(stderr,"Unknown option: %s\n",a.c_str());return 2;}
    }
    wchar_t modulePath[MAX_PATH]{};GetModuleFileNameW(nullptr,modulePath,MAX_PATH);auto exe=std::filesystem::path(modulePath);auto repo=exe.parent_path().parent_path().parent_path();
    auto ffmpegBase=repo/L"poc"/L"toolchain"/L"ffmpeg";std::filesystem::path ffmpegRoot=ffmpegBase/L"_missing";std::error_code fec;if(std::filesystem::is_directory(ffmpegBase,fec)){for(const auto& e:std::filesystem::directory_iterator(ffmpegBase,fec)){if(e.is_directory()&&e.path().filename().wstring().rfind(L"ffmpeg-",0)==0&&std::filesystem::is_directory(e.path()/L"bin",fec)){ffmpegRoot=e.path();break;}}}auto ffmpegBin=ffmpegRoot/L"bin";
    if(!SetDllDirectoryW(ffmpegBin.c_str())){std::fprintf(stderr,"SetDllDirectory for bundled FFmpeg failed: %lu\n",GetLastError());return 3;}
    HMODULE cuda=LoadLibraryW(L"nvcuda.dll");HMODULE nvcuvid=LoadLibraryW(L"nvcuvid.dll");if(!cuda||!nvcuvid){std::fprintf(stderr,"Could not load NVIDIA driver DLLs (nvcuda/nvcuvid): %lu\n",GetLastError());return 4;}
    CUDA_FN(cuInit);CUDA_FN(cuDeviceGetCount);CUDA_FN(cuDeviceGet);CUDA_FN(cuDeviceGetLuid);CUDA_FN(cuDevicePrimaryCtxRetain);CUDA_FN(cuDevicePrimaryCtxRelease);CUDA_FN(cuCtxSetCurrent);
    CUVID_FN(cuvidGetDecoderCaps);CUVID_FN(cuvidCreateDecoder);CUVID_FN(cuvidDestroyDecoder);CUVID_FN(cuvidDecodePicture);CUVID_FN(cuvidMapVideoFrame);CUVID_FN(cuvidUnmapVideoFrame);CUVID_FN(cuvidCreateVideoParser);CUVID_FN(cuvidParseVideoData);CUVID_FN(cuvidDestroyVideoParser);
    CUDA_FN(cuMemAlloc);CUDA_FN(cuMemFree);CUDA_FN(cuMemsetD32Async);
    CUDA_FN(cuImportExternalMemory);CUDA_FN(cuExternalMemoryGetMappedMipmappedArray);CUDA_FN(cuMipmappedArrayGetLevel);CUDA_FN(cuDestroyExternalMemory);CUDA_FN(cuMipmappedArrayDestroy);CUDA_FN(cuImportExternalSemaphore);CUDA_FN(cuWaitExternalSemaphoresAsync);CUDA_FN(cuSignalExternalSemaphoresAsync);CUDA_FN(cuDestroyExternalSemaphore);CUDA_FN(cuMemcpyDtoH);CUDA_FN(cuSurfObjectCreate);CUDA_FN(cuSurfObjectDestroy);CUDA_FN(cuStreamCreate);CUDA_FN(cuStreamSynchronize);CUDA_FN(cuStreamDestroy);CUDA_FN(cuModuleLoadData);CUDA_FN(cuModuleGetFunction);CUDA_FN(cuModuleUnload);CUDA_FN(cuLaunchKernel);
    NvApi api{p_cuvidGetDecoderCaps,p_cuvidCreateDecoder,p_cuvidDestroyDecoder,p_cuvidDecodePicture,p_cuvidMapVideoFrame,p_cuvidUnmapVideoFrame,p_cuvidCreateVideoParser,p_cuvidParseVideoData,p_cuvidDestroyVideoParser,p_cuImportExternalMemory,p_cuExternalMemoryGetMappedMipmappedArray,p_cuMipmappedArrayGetLevel,p_cuDestroyExternalMemory,p_cuMipmappedArrayDestroy,p_cuImportExternalSemaphore,p_cuWaitExternalSemaphoresAsync,p_cuSignalExternalSemaphoresAsync,p_cuDestroyExternalSemaphore,p_cuSurfObjectCreate,p_cuSurfObjectDestroy,p_cuStreamCreate,p_cuStreamSynchronize,p_cuStreamDestroy,p_cuModuleLoadData,p_cuModuleGetFunction,p_cuModuleUnload,p_cuLaunchKernel,p_cuMemcpyDtoH,p_cuMemAlloc,p_cuMemFree,p_cuMemsetD32Async};api.setCurrent=p_cuCtxSetCurrent;
    if(!p_cuInit||!p_cuDeviceGetCount||!p_cuDeviceGet||!p_cuDeviceGetLuid||!p_cuDevicePrimaryCtxRetain||!p_cuDevicePrimaryCtxRelease||!p_cuCtxSetCurrent||!api.getCaps||!api.createDecoder||!api.destroyDecoder||!api.decodePicture||!api.mapFrame||!api.unmapFrame||!api.createParser||!api.parseData||!api.destroyParser||!api.importMemory||!api.mapMipArray||!api.getArrayLevel||!api.destroyMemory||!api.destroyMipArray||!api.importSemaphore||!api.waitSemaphores||!api.signalSemaphores||!api.destroySemaphore||!api.copyDtoH||!api.createSurface||!api.destroySurface||!api.createStream||!api.syncStream||!api.destroyStream||!api.loadModuleData||!api.getFunction||!api.unloadModule||!api.launchKernel||!api.memAlloc||!api.memFree||!api.memsetD32){std::fprintf(stderr,"A required CUDA/NVDEC driver export is missing\n");return 5;}
    if(!cuok(p_cuInit(0),"cuInit"))return 6;int count=0;if(!cuok(p_cuDeviceGetCount(&count),"cuDeviceGetCount"))return 6;CUdevice device{};int selectedDeviceIndex=0;IDXGIAdapter1* selectedAdapter=nullptr;bool found=false;
    IDXGIFactory4* factory=nullptr;if(FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))){std::fprintf(stderr,"CreateDXGIFactory1 failed\n");return 6;}
    for(int i=0;i<count&&!found;++i){CUdevice candidate{};char luid[8]{};unsigned int nodeMask=0;if(!cuok(p_cuDeviceGet(&candidate,i),"cuDeviceGet")||!cuok(p_cuDeviceGetLuid(luid,&nodeMask,candidate),"cuDeviceGetLuid"))return 6;
        for(UINT j=0;;++j){IDXGIAdapter1* a=nullptr;if(factory->EnumAdapters1(j,&a)==DXGI_ERROR_NOT_FOUND)break;DXGI_ADAPTER_DESC1 d{};a->GetDesc1(&d);if(!std::memcmp(luid,&d.AdapterLuid,8)&&!(d.Flags&DXGI_ADAPTER_FLAG_SOFTWARE)){device=candidate;selectedDeviceIndex=i;selectedAdapter=a;found=true;break;}a->Release();}}
    factory->Release();if(!found){std::fprintf(stderr,"No CUDA device matched to a hardware DXGI adapter\n");return 7;}CUcontext context{};if(!cuok(p_cuDevicePrimaryCtxRetain(&context,device),"cuDevicePrimaryCtxRetain")||!cuok(p_cuCtxSetCurrent(context),"cuCtxSetCurrent"))return 8;
    std::printf("NVIDIA device/context ready; loading demuxer\n");av_log_set_level(AV_LOG_ERROR);AVFormatContext* input=nullptr;int err=avformat_open_input(&input,wideToUtf8(argv[1]).c_str(),nullptr,nullptr);if(err<0){std::fprintf(stderr,"avformat_open_input: %s\n",avError(err).c_str());return 9;}err=avformat_find_stream_info(input,nullptr);if(err<0){std::fprintf(stderr,"avformat_find_stream_info: %s\n",avError(err).c_str());return 9;}
    int streamIndex=av_find_best_stream(input,AVMEDIA_TYPE_VIDEO,-1,-1,nullptr,0);if(streamIndex<0){std::fprintf(stderr,"No video stream: %s\n",avError(streamIndex).c_str());return 10;}AVStream* stream=input->streams[streamIndex];const char* filterName=nullptr;const AVBitStreamFilter* filter=nullptr;cudaVideoCodec codec{};
    if(stream->codecpar->codec_id==AV_CODEC_ID_H264){filterName="h264_mp4toannexb";codec=cudaVideoCodec_H264;}else if(stream->codecpar->codec_id==AV_CODEC_ID_HEVC){filterName="hevc_mp4toannexb";codec=cudaVideoCodec_HEVC;}else if(stream->codecpar->codec_id==AV_CODEC_ID_VP9){codec=cudaVideoCodec_VP9;}else if(stream->codecpar->codec_id==AV_CODEC_ID_AV1){codec=kCodecAV1;}else{std::fprintf(stderr,"POC supports H.264, HEVC, VP9 and AV1 only (stream codec id %d)\n",stream->codecpar->codec_id);return 11;}
    const AVCodecParameters* cp=stream->codecpar;
    const bool pqSource=(cp->color_trc==AVCOL_TRC_SMPTE2084);
    const bool hlgSource=(cp->color_trc==AVCOL_TRC_ARIB_STD_B67);
    const bool hdrSource=(pqSource||hlgSource);
    if(hdrSource&&truehdr){std::printf("HDR source detected (PQ/HLG) - TrueHDR skipped to avoid double tone-mapping\n");truehdr=false;}
    if(hdrSource){liveHdr=displayHdr;}
    AVBSFContext* bsf=nullptr;if(filterName){filter=av_bsf_get_by_name(filterName);if(!filter||(err=av_bsf_alloc(filter,&bsf))<0||(err=avcodec_parameters_copy(bsf->par_in,stream->codecpar))<0){std::fprintf(stderr,"Could not initialize %s bitstream filter: %s\n",filterName,avError(err).c_str());return 12;}bsf->time_base_in=stream->time_base;if((err=av_bsf_init(bsf))<0){std::fprintf(stderr,"av_bsf_init: %s\n",avError(err).c_str());return 12;}}
    int audioIndex=av_find_best_stream(input,AVMEDIA_TYPE_AUDIO,-1,-1,nullptr,0);
    AudioOutput audio{};
    if(audioIndex<0){std::fprintf(stderr,"Audio disabled: no audio stream\n");}
    DecodeState state{};state.reserveTimingSamples();state.api=&api;
state.audio=&audio;state.input=input;state.audioIndex=audioIndex;state.adapter=selectedAdapter;state.context=context;state.cudaDeviceId=selectedDeviceIndex;state.matrix=matrixArg=="601"?0u:(matrixArg=="2020"?2u:1u);state.fullRange=rangeArg=="full";state.rifeMode=rifeMode;state.rifeMult=rifeMult;state.upscaleW=upscaleW;state.upscaleH=upscaleH;state.truehdr=truehdr;state.liveHdr=liveHdr;state.hdrSourceType=pqSource?1:(hlgSource?2:0);CUVIDPARSERPARAMS pp{};pp.CodecType=codec;pp.ulClockRate=10000000;pp.ulMaxDisplayDelay=0;pp.pUserData=&state;pp.pfnSequenceCallback=onSequence;pp.pfnDecodePicture=onDecode;pp.pfnDisplayPicture=onDisplay;
    pp.ulMaxNumDecodeSurfaces=kDecodeSurfaces;CUvideoparser parser{};CUresult cr=api.createParser(&parser,&pp);if(!cuok(cr,"cuvidCreateVideoParser"))return 13;AVPacket* inPacket=av_packet_alloc();AVPacket* outPacket=av_packet_alloc();if(!inPacket||!outPacket)return 14;
    auto start=std::chrono::steady_clock::now();unsigned long long packets=0;auto submit=[&](AVPacket* pkt)->bool{CUVIDSOURCEDATAPACKET p{};p.payload=pkt->data;p.payload_size=(unsigned long)pkt->size;if(pkt->pts!=AV_NOPTS_VALUE){p.flags|=CUVID_PKT_TIMESTAMP;p.timestamp=av_rescale_q(pkt->pts,bsf?bsf->time_base_out:stream->time_base,AVRational{1,10000000});}const auto parseStart=std::chrono::steady_clock::now();CUresult r=api.parseData(parser,&p);state.parseSubmit.add(std::chrono::steady_clock::now()-parseStart);++packets;if(r!=CUDA_SUCCESS){cuok(r,"cuvidParseVideoData");return false;}return !state.failed;};
    if(matrixArg=="auto"||rangeArg=="auto"){
        if(matrixArg=="auto"&&(cp->color_space==AVCOL_SPC_BT470BG||cp->color_space==AVCOL_SPC_SMPTE170M))state.matrix=0;
        else if(matrixArg=="auto"&&cp->color_space==AVCOL_SPC_BT2020_NCL)state.matrix=2;
        if(rangeArg=="auto")state.fullRange=(cp->color_range==AVCOL_RANGE_JPEG);
        std::printf("Color auto-detect: matrix=%s range=%s trc=%s\n",state.matrix==0?"BT.601":state.matrix==2?"BT.2020":"BT.709",state.fullRange?"full":"limited",hdrSource?"HDR":"SDR");
    }
    auto parseLoop=[&]()->std::pair<bool,int>{
        bool loopPipelineOk=true;int loopErr=0;
        while(!state.stopParsing.load()){
            loopErr=av_read_frame(input,inPacket);
            if(loopErr<0)break;
            if(inPacket->stream_index==streamIndex){if(bsf){int filtered=av_bsf_send_packet(bsf,inPacket);if(filtered<0){std::fprintf(stderr,"av_bsf_send_packet: %s\n",avError(filtered).c_str());loopPipelineOk=false;}while(loopPipelineOk){filtered=av_bsf_receive_packet(bsf,outPacket);if(filtered==AVERROR(EAGAIN)||filtered==AVERROR_EOF)break;if(filtered<0){std::fprintf(stderr,"av_bsf_receive_packet: %s\n",avError(filtered).c_str());loopPipelineOk=false;break;}if(!submit(outPacket))loopPipelineOk=false;av_packet_unref(outPacket);}}else if(!submit(inPacket))loopPipelineOk=false;}else if(inPacket->stream_index==audioIndex){const AVStream* as=input->streams[audioIndex];int64_t at=AV_NOPTS_VALUE;if(inPacket->pts!=AV_NOPTS_VALUE){at=av_rescale_q(inPacket->pts,as->time_base,AVRational{1,10000000});}AVPacket* pktCopy=av_packet_alloc();if(pktCopy&&av_packet_ref(pktCopy,inPacket)==0){for(;;){bool pushed=false;{std::unique_lock<std::mutex> lock(state.audioQueueMutex);if(state.audioQueue.size()<state.maxQueuedAudioPackets){state.audioQueue.push_back({at,pktCopy});state.audioQueueChanged.notify_all();pushed=true;}}if(pushed)break;{std::unique_lock<std::mutex> lock(state.audioQueueMutex);state.audioQueueChanged.wait_for(lock,std::chrono::milliseconds(100),[&]{return state.audioQueue.size()<state.maxQueuedAudioPackets||state.abortMapping.load()||state.failed.load()||state.stopMapping.load()||state.stopParsing.load();});}if(state.abortMapping.load()||state.failed.load()||state.stopMapping.load()||state.stopParsing.load()||state.audioQueue.size()>=state.maxQueuedAudioPackets){av_packet_free(&pktCopy);break;}}}else if(pktCopy){av_packet_free(&pktCopy);}}
            av_packet_unref(inPacket);
            if(!loopPipelineOk)break;
        }
        av_packet_unref(inPacket);
        if(state.stopParsing.load()){return std::make_pair(false,AVERROR_EOF);}
        if(loopErr!=AVERROR_EOF&&loopPipelineOk){std::fprintf(stderr,"av_read_frame: %s\n",avError(loopErr).c_str());loopPipelineOk=false;}
        if(loopErr==AVERROR_EOF&&loopPipelineOk){if(bsf){int filtered=av_bsf_send_packet(bsf,nullptr);if(filtered<0&&filtered!=AVERROR_EOF){std::fprintf(stderr,"flush av_bsf_send_packet: %s\n",avError(filtered).c_str());loopPipelineOk=false;}while(loopPipelineOk){filtered=av_bsf_receive_packet(bsf,outPacket);if(filtered==AVERROR_EOF)break;if(filtered==AVERROR(EAGAIN)){std::fprintf(stderr,"bitstream filter requested input after EOF\n");loopPipelineOk=false;break;}if(filtered<0){std::fprintf(stderr,"flush av_bsf_receive_packet: %s\n",avError(filtered).c_str());loopPipelineOk=false;break;}if(!submit(outPacket))loopPipelineOk=false;av_packet_unref(outPacket);}}if(loopPipelineOk){CUVIDSOURCEDATAPACKET eos{};eos.flags=CUVID_PKT_ENDOFSTREAM;CUresult eosResult=api.parseData(parser,&eos);if(eosResult!=CUDA_SUCCESS){cuok(eosResult,"flush NVDEC parser EOS");loopPipelineOk=false;}}}
        return std::make_pair(loopPipelineOk,loopErr);
    };
    std::pair<bool,int> parseResult{true,AVERROR_EOF};
    std::atomic<bool> parserDone{false};
    state.workerExited.store(true);
    state.parserThreadExited.store(false);
    std::thread parserThread([&]{parseResult=parseLoop();parserDone.store(true);state.parserThreadExited.store(true);});
    auto windowPump=[&]{if(windowClosed.load())return;MSG msg{};while(PeekMessageW(&msg,nullptr,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageW(&msg);}};
    auto handleHandoff=[&]{std::unique_lock<std::mutex> lock(state.handoffMutex);if(state.handoffReady&&!state.handoffComplete){const auto initStart=std::chrono::steady_clock::now();const bool presenterReady=state.presenter.init(state.api,state.adapter,state.width,state.height,state.matrix,state.fullRange,state.upscaleW,state.upscaleH,4,state.truehdr,state.liveHdr,state.bitDepthMinus8,state.hdrSourceType);state.presenterInit.add(std::chrono::steady_clock::now()-initStart);if(!presenterReady){setFailure(state,"D3D12/CUDA presenter initialization failed");state.handoffComplete=true;state.handoffChanged.notify_all();return;}if(state.rifeMode){const auto rifeStart=std::chrono::steady_clock::now();const bool rifeReady=initRife(state.rife,*state.api,state.width,state.height,state.bitDepthMinus8,state.cudaDeviceId,repo);state.presenterInit.add(std::chrono::steady_clock::now()-rifeStart);if(!rifeReady){std::fprintf(stderr,"RIFE init FAILED - falling back to no-RIFE mode\n");cleanupRife(state.rife,state.api);state.rifeMode=false;}}state.handoffComplete=true;state.handoffChanged.notify_all();}};
    auto doSeek=[&](int dir)->bool{
        auto& s=state;
        s.stopParsing.store(true);
        {std::lock_guard<std::mutex> lock(s.queueMutex);s.stopMapping.store(true);s.abortMapping.store(true);s.displayQueue.clear();s.outstandingPictures.clear();s.queueChanged.notify_all();}
        {std::lock_guard<std::mutex> lock(s.interpMutex);s.interpReady.notify_all();}
        {std::lock_guard<std::mutex> lock(s.audioQueueMutex);s.audioQueueChanged.notify_all();}
        // Worker/parser flags are managed by onSequence/worker/parserThread themselves — do not reset them here
        // (resetting them would race with threads that exited between the stop signal and this point).
        // Pump window messages while the worker/parser threads wind down so the
        // window stays responsive (avoids Not Responding) even if a thread is slow.
        while(!s.workerExited.load() || !s.parserThreadExited.load()){
            if(windowClosed.load())break;
            windowPump();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if(s.mappingThread.joinable())s.mappingThread.join();
        if(parserThread.joinable())parserThread.join();
        if(s.decoder){api.destroyDecoder(s.decoder);s.decoder={};}
        if(parser){api.destroyParser(parser);parser={};}
        if(windowClosed.load())return true;
        double cur=0.0;
        // After a seek, the current position is the seek target until the first
        // normal frame lands — the timestamp is unset in the stale phase.
        if(s.seekTargetPts >= 0) cur=(double)s.seekTargetPts/10000000.0;
        else if(s.haveTimestamp) cur=(double)s.lastTimestamp/10000000.0;
        cur=std::max(0.0,cur+dir*5.0);
        const double dur=input->duration>0?(double)input->duration/AV_TIME_BASE:cur;
        if(cur>dur)cur=dur;
        const int64_t targetStream=av_rescale_q((int64_t)std::llround(cur*10000000.0),AVRational{1,10000000},stream->time_base);
        const int seekErr=avformat_seek_file(input,streamIndex,INT64_MIN/2,targetStream,INT64_MAX/2,AVSEEK_FLAG_BACKWARD);
        if(seekErr<0){std::fprintf(stderr,"Seek failed: avformat_seek_file: %s\n",avError(seekErr).c_str());setFailure(s,"Seek failed");s.abortMapping.store(true);s.stopParsing.store(false);parseResult={false,seekErr};parserDone.store(true);return false;}
        av_bsf_free(&bsf);bsf=nullptr;
        int err2=0;if(filter)err2=av_bsf_alloc(filter,&bsf);
        if(err2>=0&&bsf){err2=avcodec_parameters_copy(bsf->par_in,stream->codecpar);if(err2>=0){bsf->time_base_in=stream->time_base;err2=av_bsf_init(bsf);}}
        if(err2<0){std::fprintf(stderr,"Seek re-init failed: bsf: %s\n",avError(err2).c_str());setFailure(s,"Seek re-init failed");s.abortMapping.store(true);s.stopParsing.store(false);parseResult={false,err2};parserDone.store(true);return false;}
        s.stopMapping.store(false);s.abortMapping.store(false);s.stopParsing.store(false);
        s.failed.store(false);s.failure.clear();
        s.displayed=0;s.presented=0;s.presentedInterp=0;s.interpSkipped=0;s.staleSkipped=0;
        s.haveTimestamp=false;s.firstTimestamp=0;s.lastTimestamp=0;
        s.pacingAnchored=false;s.pacingPtsAnchor=0;
        s.haveFirstPresentStart=false;s.haveLastPresentEnd=false;
        s.firstPresentStart={};s.lastPresentEnd={};
        s.pitch=0;s.maxDisplayQueueDepth=0;
        s.displayQueue.clear();s.outstandingPictures.clear();
        {QueuedAudio qa; while(s.popAudio(INT64_MAX, qa)){ av_packet_free(&qa.pkt); }}
        s.rife.hasPrevFrame=false;s.rife.prevFramePts=-1;s.rife.inferredFrames=0;
        s.audio=&audio;s.input=input;s.audioIndex=audioIndex;
        s.seekTargetPts = (int64_t)std::llround(cur*10000000.0); // stale-skip: present frames only from the target point
        CUVIDPARSERPARAMS pp2{};
        pp2.CodecType=codec;pp2.ulMaxNumDecodeSurfaces=kDecodeSurfaces;pp2.ulClockRate=10000000;pp2.ulMaxDisplayDelay=0;
        pp2.pUserData=&s;pp2.pfnSequenceCallback=onSequence;pp2.pfnDecodePicture=onDecode;pp2.pfnDisplayPicture=onDisplay;
        CUvideoparser newParser{};
        CUresult cr2=api.createParser(&newParser,&pp2);
        if(cr2!=CUDA_SUCCESS){std::fprintf(stderr,"Seek re-init failed: cuvidCreateVideoParser %d\n",(int)cr2);setFailure(s,"Seek re-init failed");s.abortMapping.store(true);s.stopParsing.store(false);parseResult={false,AVERROR_UNKNOWN};parserDone.store(true);return false;}
        parser=newParser;
        parserDone.store(false);
        s.workerExited.store(true);
        s.parserThreadExited.store(false);
        parserThread=std::thread([&]{parseResult=parseLoop();parserDone.store(true);state.parserThreadExited.store(true);});
        std::printf("Seek: %s to %.1fs\n",dir<0?"back":"forward",cur);
        return true;
    };
    while(!parserDone.load() && !windowClosed.load()){
        windowPump();
        handleHandoff();
        const int dir=seekRequest.exchange(0);
        if(dir!=0&&!windowClosed.load()){paused.store(false);if(!doSeek(dir))break;continue;}
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const bool closedByUser=windowClosed.load();
    if(closedByUser){state.abortMapping.store(true);state.failed.store(true);if(state.failure.empty())state.failure="window closed";{std::lock_guard<std::mutex> lock(state.queueMutex);state.queueChanged.notify_all();}{std::lock_guard<std::mutex> lock(state.handoffMutex);state.handoffChanged.notify_all();}{std::lock_guard<std::mutex> lock(state.audioQueueMutex);state.audioQueueChanged.notify_all();}}
    if(parserThread.joinable()){parserThread.join();}
    bool pipelineOk=parseResult.first;err=parseResult.second;
    auto drainStart=std::chrono::steady_clock::now();stopMapping(state,!pipelineOk||state.failed.load());state.drain.add(std::chrono::steady_clock::now()-drainStart);
auto end=std::chrono::steady_clock::now();double seconds=std::chrono::duration<double>(end-start).count();
    std::printf("Sequential playback result: packets=%llu displayCallbacks=%llu presented=%llu colorCheck=%s maxColorError=%uLSB channelsOver1LSB=%llu elapsed=%.3fs callbackRate=%.1f fps lastPitch=%u timestamps10MHz=%lld..%lld frameStorage=CUDA device memory (one diagnostic source/output readback only) interpFrames=%llu\n",packets,state.displayed,state.presented,state.colorPassed?"PASS":(state.colorValidated?"FAIL":"NOT_RUN"),state.maxColorError,state.colorErrorsOverOneLsb,seconds,seconds>0?state.presented/seconds:0.0,state.pitch,(long long)state.firstTimestamp,(long long)state.lastTimestamp,state.presentedInterp);
    if(state.haveFirstPresentStart&&state.haveLastPresentEnd){const double playbackInterval=std::chrono::duration<double>(state.lastPresentEnd-state.firstPresentStart).count();const double ptsSpan=(state.haveTimestamp)?(double)(state.lastTimestamp-state.firstTimestamp)/10000000.0:0.0;std::printf("Playback interval (first->last ORIGINAL present; interp presents not included): %.3fs vs PTS span: %.3fs\n",playbackInterval,ptsSpan);}
    reportTimings(state,seconds);
    if(state.failed&&!state.failure.empty()&&!closedByUser)std::fprintf(stderr,"Probe failure: %s\n",state.failure.c_str());
    if(parser)api.destroyParser(parser);if(state.decoder)api.destroyDecoder(state.decoder);if(state.rifeMode && state.rife.initialized) cleanupRife(state.rife,state.api);state.presenter.cleanup();if(selectedAdapter)selectedAdapter->Release();av_packet_free(&inPacket);av_packet_free(&outPacket);av_bsf_free(&bsf);avformat_close_input(&input);p_cuDevicePrimaryCtxRelease(device);FreeLibrary(nvcuvid);FreeLibrary(cuda);
    if(closedByUser){std::printf("Probe: window closed by user\n");return 18;}
    if(!state.failed&&pipelineOk&&!state.displayed){std::printf("Probe: no frames presented\n");return 0;}
    if(!state.failed&&pipelineOk&&state.seekTargetPts>=0&&!state.presented&&state.staleSkipped==state.displayed){std::printf("Probe: seek reached end of stream\n");return 0;}
    if(!state.displayed||!state.presented||state.presented + state.staleSkipped != state.displayed){std::fprintf(stderr,"NVDEC sequential presentation incomplete: callbacks=%llu presented=%llu staleSkipped=%llu\n",state.displayed,state.presented,state.staleSkipped);return 16;}
    if(!state.colorValidated){std::fprintf(stderr,"Diagnostic color validation did not complete for a decoded frame\n");return 17;}
    return state.failed||!pipelineOk?15:0;
}

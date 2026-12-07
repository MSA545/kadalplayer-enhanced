#pragma once

// --- Audio output (decode + WASAPI output; paced to the presented frame via the worker) ---
struct AudioOutput {
    AVCodecContext* dec = nullptr;
    SwrContext* swr = nullptr;
    AVFrame* audioFrame = nullptr;
    int streamIndex = -1;
    int inRate = 0;
    int outRate = 0;
    int outChannels = 0;
    AVChannelLayout outLayout{};
    AVSampleFormat inFmt = AV_SAMPLE_FMT_FLTP;
    unsigned bytesPerSample=2;
    bool enabled = false;
    bool comInited = false;
    bool started = false;
    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* deviceToUse = nullptr;
    IAudioClient* audioClient = nullptr;
    IAudioRenderClient* renderClient = nullptr;
    IAudioClock* audioClock = nullptr;
    UINT64 clockFreq = 0;
    bool hasClockAnchor = false;
    int64_t baseAudioPts = 0;
    UINT64 baseClockPos = 0;
    unsigned long long masterClockHits = 0;
    UINT32 bufferFrames = 0;
    unsigned long long framesWritten = 0;
    int64_t samplesWritten = 0;
};

static bool getAudioClockPts(AudioOutput& audio,int64_t* outPts10MHz){
    if(!audio.enabled||!audio.audioClock||!audio.clockFreq||!audio.hasClockAnchor)return false;
    UINT64 pos=0;
    if(FAILED(audio.audioClock->GetPosition(&pos,nullptr)))return false;
    const double elapsedSec=(pos>=audio.baseClockPos)?(double)(pos-audio.baseClockPos)/(double)audio.clockFreq:-(double)(audio.baseClockPos-pos)/(double)audio.clockFreq;
    *outPts10MHz=audio.baseAudioPts+static_cast<int64_t>(std::llround(elapsedSec*10000000.0));
    return true;
}

static void teardownAudio(AudioOutput& audio){
    if(audio.audioClock)audio.audioClock->Release();
    if(audio.renderClient)audio.renderClient->Release();
    if(audio.audioClient){if(audio.started)audio.audioClient->Stop();audio.audioClient->Release();}
    if(audio.deviceToUse)audio.deviceToUse->Release();
    if(audio.enumerator)audio.enumerator->Release();
    if(audio.comInited)CoUninitialize();
    if(audio.swr)swr_free(&audio.swr);
    if(audio.dec){avcodec_free_context(&audio.dec);audio.dec=nullptr;}
    if(audio.audioFrame){av_frame_free(&audio.audioFrame);audio.audioFrame=nullptr;}
    av_channel_layout_uninit(&audio.outLayout);
    audio.enabled=false;audio.comInited=false;audio.started=false;audio.bufferFrames=0;
    audio.audioClock=nullptr;audio.clockFreq=0;audio.hasClockAnchor=false;audio.baseAudioPts=0;audio.baseClockPos=0;
    audio.enumerator=nullptr;audio.deviceToUse=nullptr;audio.audioClient=nullptr;audio.renderClient=nullptr;
}

static int audioWriteBytes(AudioOutput& audio,const uint8_t* data,int samples){
    if(samples<=0)return 0;
    uint32_t remaining=static_cast<uint32_t>(samples);
    const uint8_t* pos=data;
    int written=0;
    for(int waits=0;remaining>0&&waits<20;++waits){
        UINT32 padding=0;
        if(FAILED(audio.audioClient->GetCurrentPadding(&padding)))break;
        const UINT32 free=(padding<=audio.bufferFrames)?(audio.bufferFrames-padding):0;
        if(free==0){std::this_thread::sleep_for(std::chrono::milliseconds(5));continue;}
        const UINT32 toWrite=(free<remaining)?free:remaining;
        BYTE* pData=nullptr;
        if(FAILED(audio.renderClient->GetBuffer(toWrite,&pData))||!pData)break;
        std::memcpy(pData,pos,static_cast<size_t>(toWrite)*audio.outChannels*audio.bytesPerSample);
        pos+=static_cast<size_t>(toWrite)*audio.outChannels*audio.bytesPerSample;
        remaining-=toWrite;
        if(FAILED(audio.renderClient->ReleaseBuffer(toWrite,0)))break;
        written+=static_cast<int>(toWrite);
    }
    if(remaining>0)std::fprintf(stderr,"Audio: dropped %u frames (device backpressured)\n",remaining);
    return written;
}

static bool audioSetup(AudioOutput& audio,const AVFormatContext* input,int audioIndex){
    const AVStream* as=input->streams[audioIndex];
    const AVCodec* codec=avcodec_find_decoder(as->codecpar->codec_id);
    if(!codec){std::fprintf(stderr,"Audio disabled: no decoder for codec id %d\n",(int)as->codecpar->codec_id);return false;}
    AVCodecContext* context=avcodec_alloc_context3(codec);
    auto fail=[&](const char* what)->bool{
        if(what)std::fprintf(stderr,"Audio disabled: %s\n",what);
        teardownAudio(audio);
        if(context)avcodec_free_context(&context);
        return false;
    };
    if(!context)return fail("avcodec_alloc_context3 failed");
    int err=avcodec_parameters_to_context(context,as->codecpar);
    if(err<0)return fail("parameter copy failed");
    if(context->sample_rate<=0)return fail("sample rate missing in stream");
    if(context->ch_layout.nb_channels<=0)return fail("channel layout missing in stream");
    if(context->sample_fmt==AV_SAMPLE_FMT_NONE)context->sample_fmt=AV_SAMPLE_FMT_FLTP;
    err=avcodec_open2(context,codec,nullptr);
    if(err<0)return fail("avcodec_open2 failed");
    HRESULT hr=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    if(hr!=S_OK&&hr!=S_FALSE)return fail("CoInitializeEx failed");
    audio.comInited=(hr==S_OK);
    hr=CoCreateInstance(CLSID_MMDeviceEnumerator,nullptr,CLSCTX_ALL,IID_IMMDeviceEnumerator,reinterpret_cast<void**>(&audio.enumerator));
    if(FAILED(hr))return fail("MMDeviceEnumerator creation failed");
    hr=audio.enumerator->GetDefaultAudioEndpoint(eRender,eConsole,&audio.deviceToUse);
    if(FAILED(hr))return fail("default audio endpoint lookup failed");
    hr=audio.deviceToUse->Activate(IID_IAudioClient,CLSCTX_ALL,nullptr,reinterpret_cast<void**>(&audio.audioClient));
    if(FAILED(hr))return fail("IAudioClient activation failed");
    WAVEFORMATEX* mixFmt=nullptr;
    hr=audio.audioClient->GetMixFormat(&mixFmt);
    if(FAILED(hr)||!mixFmt)return fail("GetMixFormat failed");
    bool floatMix=false;
    if(mixFmt->wFormatTag==WAVE_FORMAT_EXTENSIBLE&&mixFmt->cbSize>=static_cast<WORD>(sizeof(WAVEFORMATEXTENSIBLE)-sizeof(WAVEFORMATEX))){const WAVEFORMATEXTENSIBLE* ext=reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(mixFmt);floatMix=IsEqualGUID(ext->SubFormat,KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);}
    else if(mixFmt->wFormatTag==WAVE_FORMAT_IEEE_FLOAT){floatMix=true;}
    AVSampleFormat outFmt=AV_SAMPLE_FMT_S16;unsigned bytesPerSample=2;WAVEFORMATEX initFmtStorage={};const WAVEFORMATEX* initFmt;
    if(floatMix){outFmt=AV_SAMPLE_FMT_FLT;bytesPerSample=4;initFmt=mixFmt;}
    else{outFmt=AV_SAMPLE_FMT_S16;bytesPerSample=2;initFmtStorage.wFormatTag=WAVE_FORMAT_PCM;initFmtStorage.nChannels=mixFmt->nChannels;initFmtStorage.nSamplesPerSec=mixFmt->nSamplesPerSec;initFmtStorage.wBitsPerSample=16;initFmtStorage.nBlockAlign=static_cast<WORD>(mixFmt->nChannels*2);initFmtStorage.nAvgBytesPerSec=mixFmt->nSamplesPerSec*mixFmt->nChannels*2;initFmt=&initFmtStorage;}
    hr=audio.audioClient->Initialize(AUDCLNT_SHAREMODE_SHARED,0,10000000,0,initFmt,nullptr);
    const int deviceChannels=mixFmt->nChannels;const int deviceRate=mixFmt->nSamplesPerSec;
    CoTaskMemFree(mixFmt);
    if(FAILED(hr))return fail("IAudioClient::Initialize failed");
    hr=audio.audioClient->GetBufferSize(&audio.bufferFrames);
    if(FAILED(hr))return fail("IAudioClient::GetBufferSize failed");
    hr=audio.audioClient->GetService(IID_IAudioRenderClient,reinterpret_cast<void**>(&audio.renderClient));
    if(FAILED(hr))return fail("IAudioRenderClient service failed");
    if(SUCCEEDED(audio.audioClient->GetService(IID_IAudioClock,reinterpret_cast<void**>(&audio.audioClock)))&&audio.audioClock){
        if(FAILED(audio.audioClock->GetFrequency(&audio.clockFreq))||audio.clockFreq==0){audio.audioClock->Release();audio.audioClock=nullptr;audio.clockFreq=0;}
    }
    hr=audio.audioClient->Start();
    if(FAILED(hr))return fail("IAudioClient::Start failed");
    audio.started=true;
    audio.audioFrame=av_frame_alloc();
    if(!audio.audioFrame)return fail("frame alloc failed");
    av_channel_layout_default(&audio.outLayout,deviceChannels);
    audio.streamIndex=audioIndex;
    audio.inRate=context->sample_rate;
    audio.outRate=deviceRate;
    audio.outChannels=deviceChannels;
    audio.inFmt=context->sample_fmt;
    audio.bytesPerSample=bytesPerSample;
    int swrErr=swr_alloc_set_opts2(&audio.swr,&audio.outLayout,outFmt,audio.outRate,&context->ch_layout,audio.inFmt,audio.inRate,0,nullptr);
    if(swrErr<0)return fail("swresample config failed");
    swrErr=swr_init(audio.swr);
    if(swrErr<0)return fail("swresample init failed");
    audio.dec=context;audio.enabled=true;
    std::printf("Audio: stream %d codec=%s rate=%dHz ch=%d in_fmt=%s -> WASAPI %s (masterClock=%s freq=%llu)\n",audioIndex,codec->name,audio.outRate,audio.outChannels,av_get_sample_fmt_name(audio.inFmt),av_get_sample_fmt_name(outFmt),audio.audioClock?"yes":"no",(unsigned long long)audio.clockFreq);
    return true;
}

static bool audioWriteFrame(AudioOutput& audio,const AVFrame* frame){
    const int inSamples=frame->nb_samples;
    if(inSamples<=0)return true;
    const int64_t delay=swr_get_delay(audio.swr,audio.inRate);
    int outSamples=av_rescale_rnd(inSamples+delay,audio.outRate,audio.inRate,AV_ROUND_UP);
    outSamples=std::max(outSamples,inSamples);
    uint8_t* outBuf=(uint8_t*)av_malloc(static_cast<size_t>(outSamples)*audio.outChannels*audio.bytesPerSample);
    if(!outBuf)return false;
    uint8_t* output=outBuf;
    int wrote=swr_convert(audio.swr,&output,outSamples,frame->data,inSamples);
    if(wrote<0){av_free(outBuf);std::fprintf(stderr,"Audio: swr_convert: %d\n",wrote);return false;}
    if(wrote>0){
        const int written=audioWriteBytes(audio,outBuf,wrote);
        if(written>0){++audio.framesWritten;audio.samplesWritten+=written;}
    }
    av_free(outBuf);
    return true;
}

static void audioDecodePacket(AudioOutput& audio,AVPacket* packet,int64_t pktPts10MHz=AV_NOPTS_VALUE){
    if(!audio.enabled)return;
    if(!audio.hasClockAnchor&&pktPts10MHz!=AV_NOPTS_VALUE&&audio.audioClock&&audio.clockFreq>0&&audio.outRate>0){
        UINT64 pos=0;UINT32 pad=0;
        if(SUCCEEDED(audio.audioClock->GetPosition(&pos,nullptr))&&SUCCEEDED(audio.audioClient->GetCurrentPadding(&pad))){
            audio.baseClockPos=pos+static_cast<UINT64>(std::llround((double)pad*(double)audio.clockFreq/(double)audio.outRate));
            audio.baseAudioPts=pktPts10MHz;
            audio.hasClockAnchor=true;
        }
    }
    const int sendRet=avcodec_send_packet(audio.dec,packet);
    if(sendRet<0&&sendRet!=AVERROR(EAGAIN)){std::fprintf(stderr,"Audio: send packet: %s\n",avError(sendRet).c_str());audio.enabled=false;return;}
    for(;;){
        const int ret=avcodec_receive_frame(audio.dec,audio.audioFrame);
        if(ret==AVERROR(EAGAIN)||ret==AVERROR_EOF)break;
        if(ret<0){std::fprintf(stderr,"Audio: receive frame: %s\n",avError(ret).c_str());avcodec_flush_buffers(audio.dec);audio.enabled=false;return;}
        if(!audioWriteFrame(audio,audio.audioFrame)){audio.enabled=false;return;}
    }
}

static void audioFlush(AudioOutput& audio){
    if(!audio.enabled)return;
    const int sendRet=avcodec_send_packet(audio.dec,nullptr);
    if(sendRet<0&&sendRet!=AVERROR(EAGAIN)){std::fprintf(stderr,"Audio flush: send null packet: %s\n",avError(sendRet).c_str());audio.enabled=false;return;}
    for(;;){
        const int ret=avcodec_receive_frame(audio.dec,audio.audioFrame);
        if(ret==AVERROR_EOF)break;
        if(ret<0){if(ret!=AVERROR(EAGAIN))std::fprintf(stderr,"Audio flush: receive frame: %s\n",avError(ret).c_str());break;}
        if(!audioWriteFrame(audio,audio.audioFrame)){audio.enabled=false;return;}
    }
    const int64_t delay=swr_get_delay(audio.swr,audio.inRate);
    int outSamples=av_rescale_rnd(delay+1024,audio.outRate,audio.inRate,AV_ROUND_UP);
    uint8_t* outBuf=(uint8_t*)av_malloc(static_cast<size_t>(outSamples)*audio.outChannels*audio.bytesPerSample);
    if(outBuf){
        uint8_t* output=outBuf;
        const int wrote=swr_convert(audio.swr,&output,outSamples,nullptr,0);
        if(wrote>0)audioWriteBytes(audio,outBuf,wrote);
        av_free(outBuf);
    }
}

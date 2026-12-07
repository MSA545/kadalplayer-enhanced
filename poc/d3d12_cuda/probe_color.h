#pragma once

#include <algorithm>
#include <cmath>
#include <cstdlib>

struct ColorCheckResult { unsigned int maxChannelError=0;unsigned long long channelsOverOneLsb=0; };

static unsigned char clampRound8(double value){
    return static_cast<unsigned char>(std::clamp(static_cast<int>(std::floor(value+0.5)),0,255));
}

static ColorCheckResult compareNv12ToRgba8(const unsigned char* nv12,const unsigned char* actual,unsigned int pitch,unsigned int surfaceHeight,unsigned int width,unsigned int height,unsigned int matrix,bool fullRange){
    const unsigned char* yPlane=nv12;const unsigned char* uvPlane=nv12+static_cast<size_t>(pitch)*surfaceHeight;ColorCheckResult result{};
    for(unsigned int y=0;y<height;++y)for(unsigned int x=0;x<width;++x){
        const double yy=yPlane[static_cast<size_t>(y)*pitch+x];const size_t uvOffset=static_cast<size_t>(y>>1)*pitch+(x&~1u);
        const double u=static_cast<int>(uvPlane[uvOffset])-128;const double v=static_cast<int>(uvPlane[uvOffset+1])-128;double r=0,g=0,b=0;
        if(fullRange){if(matrix==0){r=yy+1.402000*v;g=yy-0.344136*u-0.714136*v;b=yy+1.772000*u;}else if(matrix==2){r=yy+1.4746*v;g=yy-0.1645*u-0.5714*v;b=yy+1.8814*u;}else{r=yy+1.5748*v;g=yy-0.187324*u-0.468124*v;b=yy+1.8556*u;}}
        else{const double c=yy-16.0;if(matrix==0){r=1.164383*c+1.596027*v;g=1.164383*c-0.391762*u-0.812968*v;b=1.164383*c+2.017232*u;}else if(matrix==2){r=1.164383*c+1.678685*v;g=1.164383*c-0.187267*u-0.650482*v;b=1.164383*c+2.141786*u;}else{r=1.164383*c+1.792741*v;g=1.164383*c-0.213249*u-0.532909*v;b=1.164383*c+2.112402*u;}}
        const size_t offset=(static_cast<size_t>(y)*width+x)*4;const unsigned char expected[4]={clampRound8(r),clampRound8(g),clampRound8(b),255};
        for(unsigned int channel=0;channel<4;++channel){
            const unsigned int error=static_cast<unsigned int>(std::abs(static_cast<int>(expected[channel])-static_cast<int>(actual[offset+channel])));
            result.maxChannelError=std::max(result.maxChannelError,error);
            if(error>1)++result.channelsOverOneLsb;
        }
    }
    return result;
}

// Host-side mirror of p016_to_rgba10 kernel: P016 surface -> packed 10-bit RGBA host buffer (4 bytes/pixel).
static inline float hostPqToLinearNits(float e){
    if(e<=0.0f)return 0.0f;
    const float p=std::pow(e,1.0f/78.84375f);
    const float num=std::max(p-0.8359375f,0.0f);
    const float den=std::max(18.8515625f-18.6875f*p,1e-6f);
    return std::pow(num/den,1.0f/0.1593017578125f)*10000.0f;
}
static inline float hostLinearNitsToPq(float nits){
    const float y=std::clamp(nits/10000.0f,0.0f,1.0f);
    if(y<=0.0f)return 0.0f;
    const float ym=std::pow(y,0.1593017578125f);
    return std::pow((0.8359375f+18.8515625f*ym)/(1.0f+18.6875f*ym),78.84375f);
}
static inline float hostHlgInvOetf(float e){
    if(e<=0.0f)return 0.0f;
    return (e<=0.5f)?((e*e)/3.0f):((std::exp((e-0.55991073f)/0.17883277f)+0.28466892f)/12.0f);
}
static inline float hostBt709Oetf(float c){
    if(c<=0.0f)return 0.0f;if(c>=1.0f)return 1.0f;
    return (c<0.018f)?(4.5f*c):(1.099f*std::pow(c,0.45f)-0.099f);
}
static inline void hostConvertHdrMode(float& rn,float& gn,float& bn,int hdrMode){
    float rl,gl,bl;
    if(hdrMode==1){rl=hostPqToLinearNits(rn);gl=hostPqToLinearNits(gn);bl=hostPqToLinearNits(bn);}
    else{
        const float rs=hostHlgInvOetf(rn),gs=hostHlgInvOetf(gn),bs=hostHlgInvOetf(bn);
        const float ys=0.2627f*rs+0.6780f*gs+0.0593f*bs;
        const float gain=(ys>1e-6f)?(std::pow(ys,0.2f)*1000.0f):0.0f;
        rl=rs*gain;gl=gs*gain;bl=bs*gain;
        if(hdrMode==3){rn=hostLinearNitsToPq(rl);gn=hostLinearNitsToPq(gl);bn=hostLinearNitsToPq(bl);return;}
    }
    float r7=std::max( 1.6604910f*rl-0.5876411f*gl-0.0728499f*bl,0.0f)/203.0f;
    float g7=std::max(-0.1245505f*rl+1.1328999f*gl-0.0083494f*bl,0.0f)/203.0f;
    float b7=std::max(-0.0181508f*rl-0.1005789f*gl+1.1187297f*bl,0.0f)/203.0f;
    const float lum=0.2126f*r7+0.7152f*g7+0.0722f*b7;
    if(lum>1e-6f){
        const float invLmax2=1.0f/((1000.0f/203.0f)*(1000.0f/203.0f));
        const float scale=((lum*(1.0f+lum*invLmax2))/(1.0f+lum))/lum;
        r7*=scale;g7*=scale;b7*=scale;
    }
    rn=hostBt709Oetf(r7);gn=hostBt709Oetf(g7);bn=hostBt709Oetf(b7);
}
static void hostConvertP016ToRgba10(const unsigned char* frame,unsigned int pitch,unsigned int surfaceHeight,unsigned int bitDepthMinus8,bool fullRange,unsigned int matrix,unsigned int width,unsigned int height,unsigned char* outPacked,int hdrMode=0){
    const unsigned int shift=8u-bitDepthMinus8;
    const unsigned int maxSample=(1u<<(8u+bitDepthMinus8))-1u;
    const unsigned int minSample=16u<<bitDepthMinus8;
    const double scale=1.0/(double)(1u<<bitDepthMinus8);
    auto clamp8=[](double v){if(v<0.0)return 0.0;if(v>255.0)return 255.0;return v;};
    auto clamp10=[](double v){if(v<0.0)return 0u;if(v>1023.0)return 1023u;return (unsigned int)(v+0.5);};
    const size_t uvStart=(size_t)surfaceHeight*pitch;
    for(unsigned int y=0;y<height;++y)for(unsigned int x=0;x<width;++x){
        const size_t byteOff=(size_t)y*pitch+(size_t)x*2u;
        const unsigned int v=((unsigned int)frame[byteOff]|((unsigned int)frame[byteOff+1]<<8))>>shift;
        const double val=fullRange?v*255.0/(double)maxSample:(v-(double)minSample)*scale+16.0;
        const float yy=clamp8(val);
        const size_t uvByte=uvStart+(size_t)(y>>1)*pitch+(size_t)(x>>1)*4u;
        const unsigned int uSample=((unsigned int)frame[uvByte]|((unsigned int)frame[uvByte+1]<<8))>>shift;
        const unsigned int vSample=((unsigned int)frame[uvByte+2]|((unsigned int)frame[uvByte+3]<<8))>>shift;
        const double uVal=fullRange?uSample*255.0/(double)maxSample:(uSample-(double)minSample)*scale+16.0;
        const double vVal=fullRange?vSample*255.0/(double)maxSample:(vSample-(double)minSample)*scale+16.0;
        const float uu=clamp8(uVal)-128.0f, vv=clamp8(vVal)-128.0f;
        float r=0,g=0,b=0;
        if(fullRange){if(matrix==0){r=yy+1.402000f*vv;g=yy-0.344136f*uu-0.714136f*vv;b=yy+1.772000f*uu;}else if(matrix==2){r=yy+1.474600f*vv;g=yy-0.164500f*uu-0.571400f*vv;b=yy+1.881400f*uu;}else{r=yy+1.574800f*vv;g=yy-0.187324f*uu-0.468124f*vv;b=yy+1.855600f*uu;}}
        else{const float c=yy-16.0f;if(matrix==0){r=1.164383f*c+1.596027f*vv;g=1.164383f*c-0.391762f*uu-0.812968f*vv;b=1.164383f*c+2.017232f*uu;}else if(matrix==2){r=1.164383f*c+1.678685f*vv;g=1.164383f*c-0.187267f*uu-0.650482f*vv;b=1.164383f*c+2.141786f*uu;}else{r=1.164383f*c+1.792741f*vv;g=1.164383f*c-0.213249f*uu-0.532909f*vv;b=1.164383f*c+2.112402f*uu;}}
        float rn=std::clamp(r/255.0f,0.0f,1.0f),gn=std::clamp(g/255.0f,0.0f,1.0f),bn=std::clamp(b/255.0f,0.0f,1.0f);
        if(hdrMode)hostConvertHdrMode(rn,gn,bn,hdrMode);
        const unsigned int r10=clamp10(std::clamp(rn,0.0f,1.0f)*1023.0);
        const unsigned int g10=clamp10(std::clamp(gn,0.0f,1.0f)*1023.0);
        const unsigned int b10=clamp10(std::clamp(bn,0.0f,1.0f)*1023.0);
        const unsigned int packed=r10|(g10<<10)|(b10<<20)|(0x3u<<30);
        const size_t out=((size_t)y*width+x)*4;
        outPacked[out+0]=(unsigned char)(packed&0xFF);
        outPacked[out+1]=(unsigned char)((packed>>8)&0xFF);
        outPacked[out+2]=(unsigned char)((packed>>16)&0xFF);
        outPacked[out+3]=(unsigned char)((packed>>24)&0xFF);
    }
}
static ColorCheckResult comparePacked10ToHost(const unsigned char* hostPacked,const unsigned char* actual,unsigned int width,unsigned int height){
    ColorCheckResult result{};
    for(unsigned int y=0;y<height;++y)for(unsigned int x=0;x<width;++x){
        const size_t offset=((size_t)y*width+x)*4;
        const unsigned int hp=(unsigned int)hostPacked[offset]|((unsigned int)hostPacked[offset+1]<<8)|((unsigned int)hostPacked[offset+2]<<16)|((unsigned int)hostPacked[offset+3]<<24);
        const unsigned int ap=(unsigned int)actual[offset]|((unsigned int)actual[offset+1]<<8)|((unsigned int)actual[offset+2]<<16)|((unsigned int)actual[offset+3]<<24);
        const unsigned int hR=hp&0x3FF,hG=(hp>>10)&0x3FF,hB=(hp>>20)&0x3FF,hA=(hp>>30)&0x3;
        const unsigned int aR=ap&0x3FF,aG=(ap>>10)&0x3FF,aB=(ap>>20)&0x3FF,aA=(ap>>30)&0x3;
        const unsigned int eR=static_cast<unsigned int>(std::abs(static_cast<int>(aR)-static_cast<int>(hR)));
        const unsigned int eG=static_cast<unsigned int>(std::abs(static_cast<int>(aG)-static_cast<int>(hG)));
        const unsigned int eB=static_cast<unsigned int>(std::abs(static_cast<int>(aB)-static_cast<int>(hB)));
        const unsigned int eA=static_cast<unsigned int>(std::abs(static_cast<int>(aA)-static_cast<int>(hA)));
        result.maxChannelError=std::max(result.maxChannelError,std::max(std::max(eR,eG),std::max(eB,eA)));
        if(eR>1)++result.channelsOverOneLsb;if(eG>1)++result.channelsOverOneLsb;if(eB>1)++result.channelsOverOneLsb;if(eA>1)++result.channelsOverOneLsb;
    }
    return result;
}

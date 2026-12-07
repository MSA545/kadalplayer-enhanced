#include <cuda_runtime.h>

// P016 -> 10-bit RGBA presentation kernel (native 10-bit display).
// P016 (16-bit semi-planar YUV) layout: [Y plane: surfaceHeight rows x width samples][UV plane: (surfaceHeight+1)/2 rows x width/2 pairs interleaved]
// 10-bit sample: stored in a 16-bit sample with 6 LSB bits zero (stored >> 6)
// Same color-space math as nv12_rgba8, but the output is 10-bit R/G/B packed
// into R10G10B10A2_UNORM (32-bit pixel: bits[9:0]=R, [19:10]=G, [29:20]=B, [31:30]=A).

__device__ static inline float pqToLinearNits(float e) {
    if (e <= 0.0f) return 0.0f;
    const float p = powf(e, 1.0f / 78.84375f);
    const float num = fmaxf(p - 0.8359375f, 0.0f);
    const float den = fmaxf(18.8515625f - 18.6875f * p, 1e-6f);
    return powf(num / den, 1.0f / 0.1593017578125f) * 10000.0f;
}
__device__ static inline float linearNitsToPq(float nits) {
    const float y = fminf(fmaxf(nits / 10000.0f, 0.0f), 1.0f);
    if (y <= 0.0f) return 0.0f;
    const float ym = powf(y, 0.1593017578125f);
    return powf((0.8359375f + 18.8515625f * ym) / (1.0f + 18.6875f * ym), 78.84375f);
}
__device__ static inline float hlgInvOetf(float e) {
    if (e <= 0.0f) return 0.0f;
    return (e <= 0.5f) ? ((e * e) / 3.0f) : ((expf((e - 0.55991073f) / 0.17883277f) + 0.28466892f) / 12.0f);
}
__device__ static inline float bt709Oetf(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return (c < 0.018f) ? (4.5f * c) : (1.099f * powf(c, 0.45f) - 0.099f);
}
__device__ static inline void convertHdrMode(float& rn, float& gn, float& bn, int hdrMode) {
    float rl, gl, bl;
    if (hdrMode == 1) {
        rl = pqToLinearNits(rn); gl = pqToLinearNits(gn); bl = pqToLinearNits(bn);
    } else {
        const float rs = hlgInvOetf(rn), gs = hlgInvOetf(gn), bs = hlgInvOetf(bn);
        const float ys = 0.2627f * rs + 0.6780f * gs + 0.0593f * bs;
        const float gain = (ys > 1e-6f) ? (powf(ys, 0.2f) * 1000.0f) : 0.0f;
        rl = rs * gain; gl = gs * gain; bl = bs * gain;
        if (hdrMode == 3) {
            rn = linearNitsToPq(rl); gn = linearNitsToPq(gl); bn = linearNitsToPq(bl);
            return;
        }
    }
    float r7 = fmaxf( 1.6604910f * rl - 0.5876411f * gl - 0.0728499f * bl, 0.0f) / 203.0f;
    float g7 = fmaxf(-0.1245505f * rl + 1.1328999f * gl - 0.0083494f * bl, 0.0f) / 203.0f;
    float b7 = fmaxf(-0.0181508f * rl - 0.1005789f * gl + 1.1187297f * bl, 0.0f) / 203.0f;
    const float lum = 0.2126f * r7 + 0.7152f * g7 + 0.0722f * b7;
    if (lum > 1e-6f) {
        const float invLmax2 = 1.0f / ((1000.0f / 203.0f) * (1000.0f / 203.0f));
        const float scale = ((lum * (1.0f + lum * invLmax2)) / (1.0f + lum)) / lum;
        r7 *= scale; g7 *= scale; b7 *= scale;
    }
    rn = bt709Oetf(r7);
    gn = bt709Oetf(g7);
    bn = bt709Oetf(b7);
}

extern "C" __global__ void p016_to_rgba10(
    const unsigned char* frame,
    unsigned int pitch,          // bytes per Y row in the P016 surface
    unsigned int surfaceHeight,
    unsigned int width,
    unsigned int height,
    unsigned int bitDepthMinus8, // 2 = 10-bit
    unsigned int matrix,         // 0=BT.601, 1=BT.709, 2=BT.2020
    int fullRange,               // 0=limited, 1=full
    unsigned long long outputSurface,
    int hdrMode)                 // 0=passthrough/SDR, 1=PQ->SDR, 2=HLG->SDR, 3=HLG->PQ
{
    const unsigned int x = blockIdx.x * blockDim.x + threadIdx.x;
    const unsigned int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    const unsigned int shift = 8u - bitDepthMinus8;      // 6 for 10-bit
    const unsigned int maxSample = (1u << (8u + bitDepthMinus8)) - 1u;
    const unsigned int minSample = 16u << bitDepthMinus8;

    const size_t yByte = (size_t)y * pitch + (size_t)x * 2u;
    const unsigned int ySample = (unsigned int)(frame[yByte] | ((unsigned int)frame[yByte + 1] << 8u)) >> shift;
    float y8;
    if (fullRange) {
        y8 = (float)ySample * 255.0f / (float)maxSample;
    } else {
        y8 = ((float)ySample - (float)minSample) / (float)(1u << bitDepthMinus8) + 16.0f;
    }
    y8 = fminf(fmaxf(y8, 0.0f), 255.0f);

    const size_t uvStart = (size_t)surfaceHeight * pitch;
    const size_t uvByte = uvStart + (size_t)(y >> 1) * pitch + (size_t)(x >> 1) * 4u;
    const unsigned int uSample = (unsigned int)(frame[uvByte] | ((unsigned int)frame[uvByte + 1] << 8u)) >> shift;
    const unsigned int vSample = (unsigned int)(frame[uvByte + 2] | ((unsigned int)frame[uvByte + 3] << 8u)) >> shift;
    float u8, v8;
    if (fullRange) {
        u8 = (float)uSample * 255.0f / (float)maxSample;
        v8 = (float)vSample * 255.0f / (float)maxSample;
    } else {
        u8 = ((float)uSample - (float)minSample) / (float)(1u << bitDepthMinus8) + 16.0f;
        v8 = ((float)vSample - (float)minSample) / (float)(1u << bitDepthMinus8) + 16.0f;
    }
    u8 = fminf(fmaxf(u8, 0.0f), 255.0f);
    v8 = fminf(fmaxf(v8, 0.0f), 255.0f);

    const float U = u8 - 128.0f;
    const float V = v8 - 128.0f;
    float r, g, b;
    if (fullRange) {
        if (matrix == 0) {
            r = y8 + 1.402000f * V;
            g = y8 - 0.344136f * U - 0.714136f * V;
            b = y8 + 1.772000f * U;
        } else if (matrix == 2) {
            r = y8 + 1.474600f * V;
            g = y8 - 0.164500f * U - 0.571400f * V;
            b = y8 + 1.881400f * U;
        } else {
            r = y8 + 1.574800f * V;
            g = y8 - 0.187324f * U - 0.468124f * V;
            b = y8 + 1.855600f * U;
        }
    } else {
        const float c = y8 - 16.0f;
        if (matrix == 0) {
            r = 1.164383f * c + 1.596027f * V;
            g = 1.164383f * c - 0.391762f * U - 0.812968f * V;
            b = 1.164383f * c + 2.017232f * U;
        } else if (matrix == 2) {
            r = 1.164383f * c + 1.678685f * V;
            g = 1.164383f * c - 0.187267f * U - 0.650482f * V;
            b = 1.164383f * c + 2.141786f * U;
        } else {
            r = 1.164383f * c + 1.792741f * V;
            g = 1.164383f * c - 0.213249f * U - 0.532909f * V;
            b = 1.164383f * c + 2.112402f * U;
        }
    }

    // 10-bit packing: [0,1023]
    float rn = __saturatef(r / 255.0f);
    float gn = __saturatef(g / 255.0f);
    float bn = __saturatef(b / 255.0f);
    if (hdrMode) convertHdrMode(rn, gn, bn, hdrMode);
    const unsigned int r10 = (unsigned int)(__saturatef(rn) * 1023.0f + 0.5f);
    const unsigned int g10 = (unsigned int)(__saturatef(gn) * 1023.0f + 0.5f);
    const unsigned int b10 = (unsigned int)(__saturatef(bn) * 1023.0f + 0.5f);
    const unsigned int packed = r10 | (g10 << 10) | (b10 << 20) | (0x3u << 30);
    surf2Dwrite(packed, (cudaSurfaceObject_t)outputSurface, x * sizeof(unsigned int), y);
}

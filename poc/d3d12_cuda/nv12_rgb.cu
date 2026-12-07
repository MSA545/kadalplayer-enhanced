// Native RIFE integration kernels:
// - nv12_to_rgb_float: NV12 (pitch-linear) -> 3-channel RGB fp32 [3,H,W]
// - pack_prev_current: [prev,current] RGB float -> 7ch [1,7,H,W] input for RIFE
// - copy_prev_from_current: batch copy 3ch fp32 (currentBuf -> prevBuf)
// - rgb_float_to_rgba8 / rgb_float_to_rgba10: 3-channel RGB fp32 -> D3D12 surface

#include <cuda_runtime.h>

extern "C" __global__ void nv12_to_rgb_float(
    const unsigned char* frame,
    unsigned int pitch,
    unsigned int surfaceHeight,
    unsigned int width,
    unsigned int height,
    unsigned int matrix,     // 0=BT.601, 1=BT.709, 2=BT.2020
    int fullRange,           // 0=limited, 1=full
    float* outputBuffer)
{
    const unsigned int x = blockIdx.x * blockDim.x + threadIdx.x;
    const unsigned int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const unsigned char* yPlane = frame;
    const unsigned char* uvPlane = frame + (size_t)pitch * surfaceHeight;
    const int Y = yPlane[(size_t)y * pitch + x];
    const size_t uvOffset = (size_t)(y >> 1) * pitch + (x & ~1u);
    const int U = uvPlane[uvOffset + 0] - 128;
    const int V = uvPlane[uvOffset + 1] - 128;
    float yy = (float)Y;
    float r, g, b;
    if (fullRange) {
        if (matrix == 0) {
            r = yy + 1.402000f * V;
            g = yy - 0.344136f * U - 0.714136f * V;
            b = yy + 1.772000f * U;
        } else if (matrix == 2) {
            r = yy + 1.474600f * V;
            g = yy - 0.164500f * U - 0.571400f * V;
            b = yy + 1.881400f * U;
        } else {
            r = yy + 1.574800f * V;
            g = yy - 0.187324f * U - 0.468124f * V;
            b = yy + 1.855600f * U;
        }
    } else {
        const float c = yy - 16.0f;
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
    // store normalized [0,1]
    const size_t plane = (size_t)height * width;
    const size_t idx = (size_t)y * width + x;
    outputBuffer[idx] = __saturatef(r / 255.0f);
    outputBuffer[plane + idx] = __saturatef(g / 255.0f);
    outputBuffer[(size_t)2 * plane + idx] = __saturatef(b / 255.0f);
}

extern "C" __global__ void pack_prev_current(
    const float* prevBuf,
    const float* currentBuf,
    float* packedBuf,
    unsigned int height,
    unsigned int width,
    float timestep)
{
    const unsigned int idx = blockIdx.x * blockDim.x + threadIdx.x;  // over 7*height*width
    const size_t plane = (size_t)height * width;
    const size_t total = (size_t)7 * plane;
    if (idx >= total) return;
    const unsigned int ch = idx / plane;
    if (ch < 3)      packedBuf[idx] = prevBuf[idx];
    else if (ch < 6) packedBuf[idx] = currentBuf[idx - (size_t)3 * plane];
    else             packedBuf[idx] = timestep;
}

extern "C" __global__ void copy_prev_from_current(
    const float* currentBuf,
    float* prevBuf,
    unsigned int paddedH,
    unsigned int width)
{
    const unsigned int idx = blockIdx.x * blockDim.x + threadIdx.x;
    const size_t total = (size_t)3 * paddedH * width;
    if (idx >= total) return;
    prevBuf[idx] = currentBuf[idx];
}

extern "C" __global__ void rgb_float_to_rgba8(
    const float* inputBuf,
    unsigned int width,
    unsigned int height,
    unsigned long long outputSurface)
{
    const unsigned int x = blockIdx.x * blockDim.x + threadIdx.x;
    const unsigned int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const size_t plane = (size_t)height * width;
    const size_t idx = (size_t)y * width + x;
    const float r = inputBuf[idx];
    const float g = inputBuf[plane + idx];
    const float b = inputBuf[(size_t)2 * plane + idx];
    const uchar4 rgba = make_uchar4(
        (unsigned char)(__saturatef(r) * 255.0f + 0.5f),
        (unsigned char)(__saturatef(g) * 255.0f + 0.5f),
        (unsigned char)(__saturatef(b) * 255.0f + 0.5f),
        255);
    surf2Dwrite(rgba, (cudaSurfaceObject_t)outputSurface, x * sizeof(uchar4), y);
}

extern "C" __global__ void rgb_float_to_rgba10(
    const float* inputBuf,
    unsigned int width,
    unsigned int height,
    unsigned long long outputSurface)
{
    const unsigned int x = blockIdx.x * blockDim.x + threadIdx.x;
    const unsigned int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;
    const size_t plane = (size_t)height * width;
    const size_t idx = (size_t)y * width + x;
    const float r = inputBuf[idx];
    const float g = inputBuf[plane + idx];
    const float b = inputBuf[(size_t)2 * plane + idx];
    const unsigned int r10 = (unsigned int)(__saturatef(r) * 1023.0f + 0.5f);
    const unsigned int g10 = (unsigned int)(__saturatef(g) * 1023.0f + 0.5f);
    const unsigned int b10 = (unsigned int)(__saturatef(b) * 1023.0f + 0.5f);
    const unsigned int packed = r10 | (g10 << 10) | (b10 << 20) | (0x3u << 30);
    surf2Dwrite(packed, (cudaSurfaceObject_t)outputSurface, x * sizeof(unsigned int), y);
}

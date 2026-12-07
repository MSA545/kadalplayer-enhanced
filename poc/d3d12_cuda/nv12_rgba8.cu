#include <cuda_runtime.h>

// First integration kernel only: progressive 8-bit NV12, nearest chroma
// sampling, explicit matrix/range selection, and a CUDA surface backed by an
// imported D3D12 RGBA8 texture. The NVDEC input is a pitch-linear device buffer.
extern "C" __global__ void nv12_to_rgba8(
    const unsigned char* frame,
    unsigned int pitch,
    unsigned int surfaceHeight,
    unsigned int width,
    unsigned int height,
    unsigned long long outputSurface,
    int matrix,       // 0=BT.601, 1=BT.709
    int fullRange)    // 0=limited, 1=full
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

    const uchar4 rgba = make_uchar4(
        (unsigned char)(__saturatef(r / 255.0f) * 255.0f + 0.5f),
        (unsigned char)(__saturatef(g / 255.0f) * 255.0f + 0.5f),
        (unsigned char)(__saturatef(b / 255.0f) * 255.0f + 0.5f),
        255);
    surf2Dwrite(rgba, (cudaSurfaceObject_t)outputSurface, x * sizeof(uchar4), y);
}

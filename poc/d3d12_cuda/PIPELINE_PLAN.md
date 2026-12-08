# Native D3D12 playback pipeline: implementation gates

## Current baseline

- The app starts mpv as a child process.
- Frame interpolation runs in a VapourSynth script using RIFE through TensorRT or ONNX Runtime CUDA.
- mpv renders through `gpu-next`, currently configured for D3D11 or Vulkan. Neither option is a D3D12 renderer.
- `texture_probe.cpp` proves shared D3D12 texture import into CUDA plus asynchronous fence ordering on the RTX 4090. It does not decode or present a video.

The existing VapourSynth script expects mpv-managed frames and does not expose the decoder's CUDA allocation to a D3D12 swapchain. Therefore the DX12 path must initially be an isolated native playback prototype; wiring a D3D12 selection into the current renderer would be misleading.

## Target data flow

```text
container demux -> compressed packets -> NVDEC -> CUDA-resident decoded surfaces
                                                    |
                           CUDA conversion / optional inference / scaling
                                                    |
                          shared D3D12 output texture + external fence
                                                    |
                          D3D12 copy or render -> DXGI swapchain -> display
```

Compressed packets and timestamps may be handled by the CPU for demux and control. Decoded frames, interpolation inputs/outputs, and render textures must remain in GPU memory. The player must fail clearly if the required NVIDIA CUDA/NVDEC device is unavailable; it must not silently route decoded frames through system memory.

## Gates

### 1. Shared resource interop — passed

`texture_probe.cpp` writes a small texture through CUDA and verifies the data through D3D12 readback. The readback is diagnostic only.

### 2. D3D12 presentation prototype — passed

`present_probe.cpp` presents 180 synthetic CUDA-written frames through a DXGI flip-discard swapchain on the RTX 4090. The first full RGBA8 texture was copied into a diagnostic readback buffer and verified byte-for-byte. The CUDA/D3D12 shared fence is reused with monotonically increasing values, and the source resource returns to COMMON after each copy. The probe remains standalone; it does not change the current player UI.

Resize, device removal, repeated open/close, long-duration pacing, and presentation latency remain unverified. This is a resource/presentation proof, not a playback test.

### 3. Demux and NVDEC prototype — passed for initial H.264/HEVC fixtures

`nvdec_probe.cpp` uses the project-local FFmpeg shared libraries to demux MP4 and convert length-prefixed H.264/HEVC packets to Annex B, then submits them to NVIDIA's NVDEC parser/decoder. It matches the CUDA device to the DXGI adapter by LUID, checks decoder capabilities and dimensions, maps each output to a CUDA device pointer, and unmaps it without a decoded-frame device-to-host copy. The probe rejects non-4:2:0 and greater-than-12-bit input; only H.264 High 8-bit and HEVC Main10 10-bit fixtures have been exercised so far.

Both generated 640x360, 72-frame fixtures decoded and displayed all frames on the RTX 4090. H.264 output was NV12; HEVC Main10 output was P016. PTS values and device pointers/pitches were reported. Tiny-fixture throughput was about 2,500 fps, a decode microbenchmark only; it says nothing about playback latency or full-resolution performance. This proves demux, parser, decode, timestamp delivery, and CUDA-resident output for those samples. It does not yet validate decoded pixel values, real user media, seeking, midstream format changes, audio, or D3D12 presentation.

The output from this prototype's traditional `cuvidMapVideoFrame` path is a pitch-linear CUDA device pointer plus pitch (not a CUDA array); NVDEC performs its output-surface mapping/post-processing on the GPU before returning it. “No host copy” therefore means decoded pixels stay out of system RAM; it does not claim that NVDEC avoids internal GPU surface movement. HEVC Main10's `P016` result is consistent with the NVDEC API's supported 10/12-bit P016 surface format. Do not infer P010 packing from the name alone; inspect actual plane values before writing the conversion kernel.

The current prototype uses a fixed 20-surface decode pool because its bundled NVDEC headers are older and lack current sequence surface-count metadata. Replace this with sequence-derived sizing before treating the decoder as production-ready.

### 4. Decode-to-present integration — bounded display queue and PTS pacing added; pending build and user run

`nvdec_present_probe.cpp` demuxes and decodes an H.264 fixture. The parser display callback copies `CUVIDPARSERDISPINFO` metadata into a bounded three-entry queue. A mapping/presentation worker makes the shared primary CUDA context current, maps the queued picture index, launches the CUDA NV12→RGBA8 kernel into an imported shared D3D12 texture, copies and presents each frame in order, then unmaps it. The shared texture is reused serially; CUDA waits on the prior D3D12 copy fence, signals conversion completion, and D3D12 waits before copying. Fence values increase monotonically. The decode callback waits before reusing a picture index while its display entry remains outstanding. The presentation worker paces against the parser's 10 MHz PTS timestamps, with a new clock anchor if timestamps move backwards. Decoded pixels remain in CUDA/D3D12 memory; no decoded-frame host copy is added. This is a first bounded producer/consumer and pacing gate; it is not yet a seek-capable player or a multi-texture GPU overlap pipeline.

The user's serial run on the RTX 4090 produced a visible first-frame preview from the generated 640x360 H.264 fixture (NVDEC output pitch 1024): all 72 display callbacks were presented; the numeric CPU BT.601 reference comparison passed with 0 LSB maximum error. The diagnostic copies only the first source NV12 and output RGBA frame to host memory. The fixture's color tags are unspecified, so matrix/range remain explicit arguments. The new queued/paced implementation has not yet been built or run. Passing the upcoming gate will validate queue draining, in-order presentation, PTS pacing, and conversion for this fixture only; seek/discontinuity handling, audio, latency under load, resize, and sustained playback remain unverified.

Build and run the updated H.264 gate first. Confirm all display callbacks are presented, the numeric color check passes, the elapsed time tracks the PTS span, in-order fences complete, and the preview window remains responsive. Compare wall-clock elapsed time and PTS duration rather than treating callback throughput as playback FPS. Then test additional matrix/range cases with fixtures whose color metadata is known. Seek, resize, audio, HDR, device removal, and sustained playback remain outside this gate.

### 5. CUDA processing and RIFE

Integrate conversion/upscale and interpolation only after decode-to-present is stable. The current VapourSynth RIFE script cannot simply be inserted into this new path; the inference boundary and model runtime must accept GPU-resident surfaces without host-frame staging. Compare 2x and 4x frame generation under actual display refresh and measure end-to-end latency before enabling it in the UI.

### 6. Player integration

Only after the previous gates pass, add the native backend to the GUI, with explicit capability errors, logs, pause/seek/audio synchronization, and a selectable fallback to the existing mpv pipeline. Do not describe the fallback as CUDA-only if it can use a CPU path.

## Risks to resolve in prototypes

- NVDEC parser/demux behavior and codec/bit-depth support vary by input and GPU capabilities.
- D3D12/CUDA resource format support must be checked for every chosen output format; RGBA8 in the current probe is not evidence that NV12 or HDR formats work through the same mapping.
- A texture shared between CUDA and D3D12 needs explicit ownership and fence sequencing. Resource-state transitions remain D3D12's responsibility.
- Seek, format changes, resize, and shutdown must drain queued GPU work before releasing imported handles or arrays.
- A successful decode and present path does not guarantee that RIFE can meet the frame budget or that seek latency will be acceptable.

## References

- NVIDIA CUDA API interop overview: https://docs.nvidia.com/cuda/cuda-programming-guide/04-special-topics/graphics-interop.html
- NVIDIA NVDEC API guide: https://docs.nvidia.com/video-technologies/video-codec-sdk/13.1/nvdec-video-decoder-api-prog-guide/index.html
- Microsoft D3D12 swap chains: https://learn.microsoft.com/en-us/windows/win32/direct3d12/swap-chains
- Microsoft D3D12 texture copy compatibility: https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12graphicscommandlist-copytextureregion

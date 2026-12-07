# GPU measurement suite

Standalone CUDA/C++ probes behind the numbers in the design doc's Speed and Measurements sections. Each prints
`RESULT` or `CAP` lines. Results from each machine are kept in `results/`.

| Probe | Measures |
|---|---|
| `caps_probe` | Encoder features per codec (temporal layers, reference invalidation, intra refresh, lossless, 4:4:4, alpha, resolution change) and how many encode sessions the GPU allows at once |
| `nvenc_bench` | Direct NVENC submit-to-bitstream latency: current settings (`cur`) vs NVIDIA's low-latency settings (`ll`), H.264/HEVC, NV12/RGBA input, paced at the display rate or flat out |
| `conv_bench` | RGBA to NV12 conversion on the GPU |
| `alpha_bench` | HEVC with an alpha layer against the same clip without it (latency and bytes) |
| `ff_nvenc_bench` | The same encode through FFmpeg's NVENC wrapper |
| `gl_interop_bench`, `vk_interop_bench` | Render-to-encoder handoff: CUDA–GL mapping per frame, Vulkan memory exported to CUDA, own YUV conversion (Linux with the NVIDIA GL/Vulkan driver) |
| `vk_probe`, `vk_ffenc_bench` | Vulkan device features and Vulkan Video encode through FFmpeg |

Build (Linux or WSL, CUDA toolkit and nv-codec-headers `n12.1.14.0`):

```
nvcc -O2 -std=c++17 -arch=native -I<nv-codec-headers>/include src/nvenc_bench.cu -o nvenc_bench -lcuda -ldl
```

WSL has CUDA and NVENC but no NVIDIA GL or Vulkan driver, so the interop probes need native Linux.

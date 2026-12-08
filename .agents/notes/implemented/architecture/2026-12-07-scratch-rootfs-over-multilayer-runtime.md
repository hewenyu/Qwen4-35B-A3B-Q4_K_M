# Agent Note: Pure ubuntu:24.04 with minimal on-demand CUDA 13.5 packages + FROM scratch single layer, not heavy nvidia/cuda images

Status: implemented

## Problem

Pre-baked `nvidia/cuda:13.5.0-devel` (~4.8 GiB) and `nvidia/cuda:13.5.0-runtime` (~2.5 GiB) images bundle gigabytes of unused compilers, debuggers, profilers (`nsight-compute`, `nsight-systems`, `cuda-gdb`), and unlinked math libraries (`libnpp`, `libcusolver`, `libcufft`, `libcusparse`, `libcurand`, `libnccl2`). Meanwhile, upstream's `Dockerfile` emits 12+ OCI layers, omits FFmpeg and `video` driver capability (leaving video disabled or CPU-bound), omits `qwen4exp-40x256.prof`, and compiles all 9 model families by default. Relying on `docker build --squash` requires experimental daemon flags that fail across standard BuildKit drivers.

## Decision

Start both `builder` and `rootfs` stages from pure `docker.io/library/ubuntu:24.04` (~29 MiB), register NVIDIA's official `ubuntu2404/x86_64` APT repository via `cuda-keyring_1.1-1_all.deb` (mirroring NVIDIA's official CUDA Dockerfile template), and install strictly the minimum required CUDA 13.5 packages:

- **Build stage (`builder`)**: `cuda-minimal-build-13-5` (`nvcc`, `cudart-dev`, `cccl`, `cuobjdump`, `crt`) and `libcublas-dev-13-5`, compiling `KurrynDev13/Basalt-Ada` with `-DCMAKE_CUDA_ARCHITECTURES=89 -DBASALT_MODELS=qwen4exp -DBUILD_TESTING=OFF` and stripping binary symbols.
- **Runtime assembly stage (`rootfs`)**: `cuda-cudart-13-5`, `libcublas-13-5`, and `cuda-compat-13-5` (for R580+ cloud L4 forward compatibility), plus NVDEC-capable FFmpeg runtime libraries (`libavformat60`, `libavcodec60`, `libavutil58`, `libswscale7`), Python 3, `/etc/ld.so.conf.d/nvidia.conf`, `/opt/basalt`, `qwen4_basalt`, and `profiles/qwen4exp-40x256.prof`. Purge `cuda-keyring`, APT caches, docs, manpages, and locales inside `rootfs`.
- **Final delivery stage (`runtime`)**: Emit one ultra-lightweight runnable layer via `FROM scratch AS runtime` + `COPY --from=rootfs / /` with NVIDIA's official container-runtime `ENV` contract and `NVIDIA_DRIVER_CAPABILITIES=compute,utility,video`. Enforce `len(.RootFS.Layers) == 1` mechanically via `scripts/verify-single-layer.sh`.

## Alternatives considered

- **Pulling `nvidia/cuda:13.5.0-devel` and `nvidia/cuda:13.5.0-runtime` / `*-base`**: Downloads 3.5–4.8 GiB of unused CUDA toolkits (`nsight`, `cuda-gdb`, `libcusolver`, `libnpp`, `libnccl2`) and couples builds to heavy pre-packaged Docker Hub layers.
- **Multi-layer `FROM ubuntu:24.04` final stage without `FROM scratch`**: Retains intermediate `RUN`/`COPY` layers and deleted package-manager metadata in layer history instead of delivering a single flattened runnable layer.
- **`docker build --squash` flag**: Depends on legacy experimental Docker daemon configuration and fails on standard BuildKit container drivers.
- **Omitting `cuda-compat-13-5` or `NVIDIA_DRIVER_CAPABILITIES=video`**: Breaks CUDA 13.5 execution on R580 cloud L4 hosts (`580.82.07`) or prevents `nvidia-container-toolkit` from mounting host `libnvcuvid.so.1` for NVDEC hardware video decoding.

## Consequences

Image builds avoid pulling multi-gigabyte `nvidia/cuda` base images, download ~75% less build-time data, and deterministically output a 1-layer (`RootFS.Layers == 1`) runnable image containing only `ubuntu:24.04` minimal userland, `cudart` + `cublas` + `cuda-compat`, FFmpeg NVDEC libraries, `sm_89`-only `qwen4exp` binaries, `qwen4exp-40x256.prof`, and `qwen4-ctl`.

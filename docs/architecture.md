# Architecture

`Qwen4-35B-A3B-Q4_K_M` packages the `KurrynDev13/Basalt-Ada` inference engine (`sm_89`, `qwen4exp` architecture only), CUDA 13.5 runtime + R580+ compatibility layer, NVDEC-enabled FFmpeg shared libraries, calibrated hot-expert placement profile (`qwen4exp-40x256.prof`), and the `qwen4_basalt` control plane into a single-layer OCI container image (`len(.RootFS.Layers) == 1`).

## Component map

```mermaid
flowchart LR
    Client["OpenAI / Anthropic / Web UI Client"] -->|"HTTP :18080"| Server["Basalt Python Server (serve/)"]
    Entry["qwen4-ctl entrypoint"] -->|"generates /data/basalt_config.json"| Server
    Entry -->|"seeds /data/profiles/qwen4exp-40x256.prof"| Engine
    Server -->|"stdio IPC"| Engine["basalt (CUDA 13.5 sm_89, qwen4exp)"]
    Engine -->|"VRAM tier"| VRAM["Ada GPU VRAM (Attention, KV k8v4, DFlash2, Hot Experts, Dynamic Vision)"]
    Engine -->|"Pinned RAM tier"| RAM["Host RAM (AVX2 / AVX-512 Cold Experts, PLE Table, Session Cache)"]
    Engine -->|"NVMe tier"| SSD["Host NVMe (/models/.basalt + /data Conversation Disk Cache)"]
    Engine -->|"dlopen + NVDEC"| FFmpeg["libavformat60 / libavcodec60 + libnvcuvid"]
```

## Memory hierarchy (`qwen4exp` 3-tier execution)

`Qwen4-35B-A3B` contains 40 MoE layers with 256 routed experts per layer (`10,240` experts total, ~3B active parameters per token) plus a 160M-row `Q5_1` Engram (`per_layer_token_embd`) table:

1. **GPU VRAM (`sm_89`)**: Holds dense attention/GDN projections, elastic `k8v4` KV cache (`INT8` keys + Hadamard `Q4_0` values, `816 B/cell`), the `515 MiB` `Q8_0` `DFlash2` block-diffusion drafter (`--spec 8`, mathematically lossless verification), dynamic GPU Vision/NVDEC buffers borrowed on demand, and the hottest routed experts (`~6,530 / 10,240` slots on 16 GB cards; `~9,400+ / 10,240` slots on 24 GB L4 / RTX 4090 cards).
2. **Page-locked System RAM**: Holds remaining experts computed or streamed over PCIe 4.0 x16, conversation checkpoints, and a `2 GiB` active conversation parking tier (`--conversation-cache-mib 2048`). When host RAM exceeds `~48 GiB`, `--ple-io auto` locks the `Q5_1` Engram table in RAM; on `32 GiB` hosts it switches automatically to 4 KiB Direct I/O reads.
3. **Host NVMe SSD (`/models` and `/data`)**: Stores the single `37.36 GiB` `Qwen4-35B-A3B-Q4_K_M.basalt` v2 file (`BASALTMF` header + 2 MiB-aligned sections) and the `16 GiB` persistent conversation cache (`--conversation-cache-disk-mib 16384`) that survives container restarts.

## Container build and single-layer layout

`Dockerfile` starts directly from pure `docker.io/library/ubuntu:24.04` (~29 MiB) rather than multi-gigabyte pre-baked `nvidia/cuda` images, mirroring NVIDIA's official `cuda-keyring` repository setup, `/etc/ld.so.conf.d/nvidia.conf`, and OCI runtime environment contract across four stages:

1. `builder` (`ubuntu:24.04` + minimal CUDA 13.5 compiler): Registers `cuda-keyring_1.1-1_all.deb`, installs only `cuda-minimal-build-13-5` (`nvcc`, `cudart-dev`, `cccl`, `cuobjdump`) and `libcublas-dev-13-5`, compiles `Basalt-Ada` with `-DCMAKE_CUDA_ARCHITECTURES=89 -DBASALT_MODELS=qwen4exp -DBUILD_TESTING=OFF`, strips debug symbols from `/opt/basalt/bin/*`, and builds `/opt/basalt/.venv` with `serve/` dependencies, `huggingface_hub`, `hf-xet`, `numpy`, and `qwen4_basalt`.
2. `rootfs` (`ubuntu:24.04` + minimal CUDA 13.5 runtime): Installs only `cuda-cudart-13-5`, `libcublas-13-5`, `cuda-compat-13-5` (`/usr/local/cuda/compat` for R580 cloud L4 forward compatibility), `libavformat60`, `libavcodec60`, `libavutil58`, `libswscale7`, `libgomp1`, `curl`, and `python3`; configures `/etc/ld.so.conf.d/nvidia.conf` and `/usr/local/cuda`; copies `/opt/basalt`, `profiles/qwen4exp-40x256.prof`, `config/`, and `/usr/local/bin/docker-entrypoint.sh`; purges `cuda-keyring`, APT lists/caches, docs, manpages, and locales; and runs `ldconfig`.
3. `all-in-one` (`FROM scratch`): Optional offline single-layer target copying `rootfs` plus `models/*.basalt`.
4. `runtime` (`FROM scratch`, default target, `1.52 GiB` uncompressed / `796.6 MiB` gzip): Copies `rootfs` in a single `COPY --from=rootfs / /` instruction and declares `NVIDIA_DRIVER_CAPABILITIES=compute,utility` plus `NVIDIA_REQUIRE_CUDA=cuda>=13.0` for out-of-the-box startup across bare-metal and Docker-in-Docker GeForce/Tesla R580+ hosts (`-e NVIDIA_DRIVER_CAPABILITIES=compute,utility,video` enables optional host NVDEC passthrough on bare metal).

## Control-plane modules (`src/qwen4_basalt/`)

- `presets.py`: Owns `HardwareInfo`, `HardwarePreset`, `PRESET_REGISTRY`, `detect_hardware()`, and `select_preset()`. Extend hardware support by calling `register_preset()`.
- `config_builder.py`: Owns `RenderOptions` and `build_basalt_config()`, mapping presets and `BASALT_*` environment variables into validated Basalt v2 JSON.
- `pack_manager.py`: Owns `inspect_basalt_pack()` (`BASALTMF` v2 binary header and `meta` SHA-256 verification), `resolve_download_hub()` (concurrent GeoIP + reachability region detection between ModelScope and Hugging Face), and `build_pack()` (`convert.py` + `--dflash2` attachment).
- `entrypoint.py`: Seeds `/data/profiles/qwen4exp-40x256.prof`, verifies or provisions `/models/Qwen4-35B-A3B-Q4_K_M.basalt`, writes `/data/basalt_config.json`, isolates `BASALT_API_KEY` into a `0600` keyfile, and `exec`s `/opt/basalt/bin/basalt serve`.
- `cli.py`: Exposes `qwen4-ctl` subcommands (`render-config`, `inspect-pack`, `build-pack`, `smoke-test`, `unload`, `entrypoint`).

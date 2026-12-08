# Deploy on RTX 4090, RTX 4080, and NVIDIA L4

This guide deploys the single-layer `qwen4-basalt:sm89` container on any NVIDIA Ada Lovelace (`sm_89`) GPU without touching other GPUs on the host.

## Prerequisites

- Linux x86-64 host (or WSL2 on Windows / cloud DinD pod) with an NVIDIA Ada Lovelace GPU (`RTX 4090`, `RTX 4080`, `RTX 4070 SUPER`, `RTX 4060 Ti 16 GB`, `NVIDIA L4`, or `L40S`).
- NVIDIA driver `580.82+` (`R580`, `R595`, `R610`, or `R615.71.09+`).
- Docker Engine `24+` with `nvidia-container-toolkit`.
- At least `32 GiB` system RAM (`48–64 GiB` keeps 100% of cold experts and the `Q5_1` Engram table in RAM with zero SSD reads) and `55 GiB` free NVMe space for `/models` and `/data`.

## Step 1: Isolate the target GPU

Check running GPU workloads first so co-tenant jobs stay undisturbed:

```sh
nvidia-smi
```

Copy `.env.example` to `.env` and set `HOST_GPU_ID` to an idle Ada GPU index (for example `HOST_GPU_ID=0` or `HOST_GPU_ID=1`):

```sh
cp .env.example .env
```

## Step 2: Build or pull the single-layer image

Build locally and verify the single-layer invariant:

```sh
make build
make verify-image
```

`make verify-image` confirms `RootFS.Layers == 1`, `NVIDIA_DRIVER_CAPABILITIES=compute,utility`, `NVIDIA_REQUIRE_CUDA=cuda>=13.0`, FFmpeg dynamic loading, and `/opt/basalt/data/profiles/qwen4exp-40x256.prof`.

## Step 3: Provision `Qwen4-35B-A3B-Q4_K_M.basalt`

- **If you already have `Qwen4-35B-A3B-Q4_K_M.basalt` (`37.36 GiB`)**: place it in `./models/Qwen4-35B-A3B-Q4_K_M.basalt` (or set `MODELS_DIR=/path/to/models` in `.env`).
- **If starting fresh**: run the one-shot pack builder container (requires ~80 GiB temporary NVMe space during conversion, cleaned down to `37.36 GiB` on completion):
  ```sh
  make pack
  ```
  Details: [build-basalt-pack.md](build-basalt-pack.md).

## Step 4: Start the server

```sh
make up
make logs
```

At startup, confirm these lines in the container log:

- `[qwen4-ctl] verified pack Qwen4-35B-A3B-Q4_K_M.basalt (37.36 GiB, arch=qwen4exp, vision=True, dflash2=True)`
- `[qwen4-ctl] hardware=... -> preset=l4-24g` (or `rtx4090-24g` / `rtx4080-16g`)
- `video  on, FFmpeg ...`

## Step 5: Verify OpenAI, Anthropic, and Web UI endpoints

Run the built-in smoke test:

```sh
make smoke-test
```

Open `http://<host-ip>:18080/` in a browser for the real-time Decode/Prefill chart, 640-expert tier heatmap, and VRAM/PCIe monitor.

To release model VRAM manually on a shared workstation (`0 MiB` model VRAM):

```sh
make unload
```

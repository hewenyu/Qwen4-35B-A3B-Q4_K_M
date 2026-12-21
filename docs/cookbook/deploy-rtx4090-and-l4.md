# Deploy on RTX 4090, RTX 4080, and NVIDIA L4

This guide deploys the zero-Python single-layer `qwen4-basalt:sm89` container on any NVIDIA Ada Lovelace (`sm_89`) GPU without touching co-tenant GPUs on the host.

## Prerequisites

- Linux x86-64 host with an NVIDIA Ada Lovelace GPU (`RTX 4090`, `RTX 4080`, `RTX 4070 SUPER`, `RTX 4060 Ti 16 GB`, `NVIDIA L4`, or `L40S`).
- NVIDIA driver `580.82+` and Docker Engine `24+` with `nvidia-container-toolkit`.
- At least `32 GiB` system RAM (`48–64 GiB` keeps cold experts and the `Q5_1` Engram table in RAM) and `55 GiB` free NVMe space for `/models` and `/data`.

## Step 1: Isolate the target GPU

Check running GPU workloads first so co-tenant jobs stay undisturbed:

```sh
nvidia-smi
cp .env.example .env
```

Set `HOST_GPU_ID` in `.env` to an idle Ada GPU index (for example `HOST_GPU_ID=0` or `HOST_GPU_ID=1`).

## Step 2: Build and verify the zero-Python single-layer image

```sh
make build
make verify-image
```

`make verify-image` confirms `RootFS.Layers == 1`, `NVIDIA_DRIVER_CAPABILITIES=compute,utility`, `NVIDIA_REQUIRE_CUDA=cuda>=13.0`, FFmpeg shared libraries, `/opt/basalt/bin/basalt`, `/opt/basalt/bin/qwen4-gateway`, `/opt/basalt/data/profiles/qwen4exp-40x256.prof`, and zero Python binaries inside the image.

## Step 3: Place and verify `Qwen4-35B-A3B-Q4_K_M.basalt`

Place `Qwen4-35B-A3B-Q4_K_M.basalt` (`37.36 GiB`) into `./models/` (or set `MODELS_DIR` in `.env`). Validate its `BASALTMF` v2 header and SHA-256 digest:

```sh
docker compose run --rm qwen4 qwen4-gateway inspect-pack /models/Qwen4-35B-A3B-Q4_K_M.basalt
```

Details: [build-basalt-pack.md](build-basalt-pack.md).

## Step 4: Start the C++20 Anthropic gateway

```sh
make up
make logs
```

Confirm startup lines in logs:

- `[qwen4-gateway] hardware=... -> preset=l4-24g` (or `rtx4090-24g` / `rtx4080-16g`)
- `[qwen4-gateway] basalt engine READY (ctx=262144, parallel=1)`
- `[qwen4-gateway] Anthropic C++20 gateway listening on http://0.0.0.0:18080 (POST /v1/messages, zero Python)`

## Step 5: Smoke-test Anthropic `/v1/messages`

```sh
make smoke-test
```

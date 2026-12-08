# Agent Note: Dual single-layer targets (volume-backed runtime default plus optional all-in-one pack image)

Status: implemented

## Problem

The packed `Qwen4-35B-A3B-Q4_K_M.basalt` artifact (`dealignai` `Q4_K_M` GGUF + `mmproj-BF16` + `RadixArk` `DFlash2` `Q8_0` drafter + `hc8`) weighs `37.36 GiB`. Open-source users on GitHub / GHCR / Docker Hub need fast pulls, small engine upgrades, and direct host NVMe `mmap` / Direct I/O (`--ple-io`) for zero-overhead Engram and conversation-cache streaming; at the same time, operators deploying across multiple private RTX 4090 or L4 servers sometimes want a single offline self-contained image with weights pre-baked.

## Decision

Provide two single-layer (`FROM scratch`) targets in `Dockerfile`:

1. **`runtime` (default target)**: Ships the complete compiled `Basalt-Ada` engine, FFmpeg NVDEC runtime, `qwen4exp-40x256.prof`, hardware preset auto-tuner, and `qwen4-ctl` pack builder/downloader in one ~2 GiB layer, mounting `/models` and `/data` from host NVMe storage (with optional `BASALT_AUTO_DOWNLOAD=true` first-boot pack provisioning from Hugging Face or direct `.basalt` URL).
2. **`all-in-one` (optional `--target all-in-one`)**: Merges the `rootfs` tree and a pre-built `Qwen4-35B-A3B-Q4_K_M.basalt` into a staging tree and copies it once into `FROM scratch`, yielding a true 1-layer offline image (~39.5 GiB) for air-gapped or private-registry fleet deployment.

## Alternatives considered

- **Unconditionally embedding the 37.36 GiB model inside the default target**: Breaks public CI builders (which lack ~90 GiB scratch disk), forces a ~40 GiB pull for every config or engine update, and places `Qwen4-35B-A3B-Q4_K_M.basalt` on container `overlayfs` rather than direct host NVMe by default.
- **External host-only conversion scripts without in-container pack tooling**: Requires host Python, `numpy`, and `huggingface_hub` setup on every new machine, violating zero-dependency Docker deployment.

## Consequences

Open-source users can deploy with `docker compose up -d` using persistent NVMe `/models` and `/data` mounts (with automatic download + `DFlash2` packing inside the container when needed), while enterprise or multi-node operators can build `docker buildx build --target all-in-one` to distribute one self-contained single-layer image across RTX 4090 and L4 fleets.

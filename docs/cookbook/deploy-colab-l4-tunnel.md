# Deploy on Google Colab L4 with C++20 Anthropic Upstream & Cloudflare Tunnel

`scripts/colab-l4-service.sh` automates a **Google Colab NVIDIA L4 (24 GB)** upstream node running the **zero-Python C++20 `qwen4-gateway`** directly over `Basalt-Ada` (`sm_89`, `256K` context, `DFlash2` `--spec 8`) and exposing **Anthropic `/v1/messages`** over an HTTPS Cloudflare Tunnel protected by a single upstream API key.

## Prerequisites

- Local `jq` and [`google-colab-cli`](https://pypi.org/project/google-colab-cli/) (`colab`).
- `Qwen4-35B-A3B-Q4_K_M.basalt` cached in Google Drive at `/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M/models/` (or accessible via `BASALT_PACK_URL`).

## Step 1: Launch the Colab L4 upstream node

```sh
make colab-up
```

For multi-slot concurrency on a single L4 (`2..8` slots with `int8` KV):

```sh
bash scripts/colab-l4-service.sh up --parallel 4 --kv int8
```

To compile the vendored `engine/` C++/CUDA binary directly from source on the VM as well:

```sh
bash scripts/colab-l4-service.sh up --build-engine
```

On startup, the script:
1. Extracts the unified single-binary `/opt/basalt/bin/qwen4-gateway` (with embedded `Basalt-Ada` `sm_89` engine) + CUDA 13.5 compat libs from GHCR (or compiles `-DQWEN4_EMBED_ENGINE=ON` from source with `--build-engine`).
2. Restores and verifies `Qwen4-35B-A3B-Q4_K_M.basalt` from Google Drive (or `BASALT_PACK_URL` when `COLAB_MOUNT_DRIVE=false`) onto local VM NVMe and prewarms the PLE page cache.
3. Starts `qwen4-gateway serve` (self-spawning its embedded engine via `--basalt-worker`, single API key stored in `data/colab/node_api_key.txt`) + `cloudflared tunnel` and writes the endpoint card to `data/colab/endpoints/qwen4-l4-1.json`.

## Step 2: Connect your upper-layer gateway or client

Point your upstream router or Anthropic client at the printed `https://<subdomain>.trycloudflare.com` URL using the key in `data/colab/node_api_key.txt` (`x-api-key` or `Authorization: Bearer`) and model `Qwen4-35B-A3B`.

## Step 3: Persistent watchdog (keepalive & auto-recovery)

Because Google Colab recycles idle or long-lived VMs, run the persistent watchdog daemon (`12s` retry when grabbing L4, `60s` keepalive heartbeat once healthy):

```sh
make colab-watchdog
```

## Step 4: Inspect or stop billing

```sh
make colab-status
make colab-logs
make colab-down
```

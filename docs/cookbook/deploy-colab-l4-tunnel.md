# Deploy on Google Colab L4 with Cloudflare Tunnel and API Key

`scripts/colab-l4-service.sh` automates a persistent or on-demand **Google Colab NVIDIA L4 (24 GB)** deployment exposing `Qwen4-35B-A3B` (`256K` context, `100%` VRAM expert residency, `DFlash2` `--spec 8`, OpenAI + Anthropic endpoints) over an HTTPS **Cloudflare Tunnel** protected by Bearer / `x-api-key` authentication.

## Prerequisites

- [`google-colab-cli`](https://pypi.org/project/google-colab-cli/) (`colab`) installed and authenticated on your workstation (`colab sessions` succeeds), with Colab compute units sufficient for an `L4` runtime.
- Python 3.10+ locally.

All local session handles, API keys, and tunnel metadata live in `data/colab/` (`0700` directory, `0600` files, gitignored) so co-tenant Colab sessions in `~/.config/colab-cli/sessions.json` remain untouched.

## Step 1: Launch L4, API key auth, and Cloudflare Tunnel

```sh
make colab-up
```

Or pass a custom API key (and optional Cloudflare Zero Trust named-tunnel token):

```sh
bash scripts/colab-l4-service.sh up \
  --api-key "sk-your-custom-team-key"
```

On startup, `scripts/colab-l4-service.sh up`:

1. Allocates or reuses the isolated `qwen4-basalt-l4` Colab L4 session (`data/colab/sessions.json`).
2. Mounts Google Drive at `/content/drive` and uses a dedicated repository folder (`/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M`, with `models/` and `profiles/` subdirectories so artifacts never collide with other projects).
3. Reads the API key from `--api-key`, `BASALT_API_KEY`, or `data/colab/api_key.txt` (generating and saving a `sk-qwen4-...` key on first run).
4. Streams `/opt/basalt` and `/usr/local/cuda-13.5` directly from the prebuilt single-layer image `ghcr.io/hewenyu/qwen4-35b-a3b-q4_k_m:sm89` without compiling CUDA sources on the VM.
5. Restores `Qwen4-35B-A3B-Q4_K_M.basalt` (`37.36 GiB`) sequentially from `/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M/models/` onto local VM SSD if already cached (skipping Hugging Face download and 5-minute `.basalt` conversion while keeping runtime `O_DIRECT`/`mmap` off FUSE), or builds and atomically saves it to Google Drive on first run.
6. Preloads all `10,240` experts into L4's `24 GB` VRAM (`l4-24g` preset, `max-context=262144`) and starts `cloudflared` (`https://<subdomain>.trycloudflare.com` by default, or `CF_TUNNEL_TOKEN` custom domain).

## Step 2: Share and verify the HTTPS endpoint

`make colab-status` prints the live connection card saved in `data/colab/endpoint.json`:

```sh
make colab-status
```

Verify from any external client using the printed `OpenAI Base URL` and `API Key`:

```sh
curl -sS "https://<tunnel>.trycloudflare.com/v1/chat/completions" \
  -H "Content-Type: application/json" \
  -H "Authorization: Bearer <API_KEY>" \
  -d '{
    "model": "Qwen4-35B-A3B",
    "messages": [{"role": "user", "content": "Reply with READY."}],
    "max_tokens": 32
  }'
```

Unauthenticated requests without `Authorization: Bearer <API_KEY>` (or `x-api-key: <API_KEY>`) receive `HTTP 401`.

## Step 3: Edit or rotate the API key in place

Edit `data/colab/api_key.txt` (or pass a new key directly) and reload `basalt serve` without restarting the Colab VM or changing the active Cloudflare Tunnel URL:

```sh
bash scripts/colab-l4-service.sh rotate-key "sk-new-shared-key"
```

Pass `--random` to mint a fresh random key:

```sh
bash scripts/colab-l4-service.sh rotate-key --random
```

## Step 4: Inspect logs or stop billing

```sh
# View recent basalt serve telemetry and cloudflared logs
make colab-logs

# Stop the Colab L4 VM and end compute-unit billing
make colab-down
```

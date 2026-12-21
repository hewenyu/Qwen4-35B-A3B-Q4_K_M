# Deploy on Google Colab L4 Pool with C++20 Anthropic Gateway & Cloudflare Tunnel

`scripts/colab-l4-service.sh` automates single-node or multi-node **Google Colab NVIDIA L4 (24 GB)** deployments running the **zero-Python C++20 `qwen4-gateway`** directly over `Basalt-Ada` (`sm_89`, `256K` context, `DFlash2` `--spec 8`) and exposing **Anthropic `/v1/messages`** over HTTPS Cloudflare Tunnels.

## Prerequisites

- Local C++20 toolchain (`cmake`, `clang++`/`g++`, `libcurl`), `jq`, and [`google-colab-cli`](https://pypi.org/project/google-colab-cli/) (`colab`).
- `Qwen4-35B-A3B-Q4_K_M.basalt` cached in Google Drive at `/content/drive/MyDrive/Qwen4-35B-A3B-Q4_K_M/models/` (or accessible via `BASALT_PACK_URL`).

## Step 1: Launch one or more Colab L4 nodes

Single L4 node (`qwen4-l4-1`):

```sh
make colab-up
```

Multi-node Colab L4 pool (e.g., 2 or 3 concurrent L4 GPUs to multiply total token throughput):

```sh
bash scripts/colab-l4-service.sh pool-up --count 2
```

For higher per-GPU concurrency on each L4, enable batch slots with `int8` KV:

```sh
bash scripts/colab-l4-service.sh up --session qwen4-l4-1 --parallel 4 --kv int8
```

Each Colab VM automatically:
1. Extracts C++/CUDA `/opt/basalt/bin/basalt` + CUDA 13.5 compat libs from GHCR.
2. Uses `/opt/basalt/bin/qwen4-gateway` (or compiles `cpp/` on the VM in ~4 seconds with `g++ -O3 -std=c++20` if absent).
3. Verifies `Qwen4-35B-A3B-Q4_K_M.basalt` using the native C++ `BASALTMF` v2 inspector.
4. Starts `qwen4-gateway serve` + `cloudflared tunnel` and registers the HTTPS tunnel into `data/colab/pool.json`.

## Step 2: Issue your own Anthropic API keys

```sh
# Issue a key (optionally cap total tokens with --max-tokens)
bash scripts/colab-l4-service.sh key-create --label claude-code

# List keys and live token usage ledger
bash scripts/colab-l4-service.sh key-list

# Revoke a key immediately
bash scripts/colab-l4-service.sh key-revoke <KEY_ID>
```

## Step 3: Start the C++20 multi-Colab pool router locally

```sh
make colab-pool-start
```

Point Claude Code or any Anthropic SDK at `http://127.0.0.1:18080` (or directly at a single Colab `https://<tunnel>.trycloudflare.com`):

```sh
export ANTHROPIC_BASE_URL="http://127.0.0.1:18080"
export ANTHROPIC_API_KEY="sk-ant-qwen4-..."
export ANTHROPIC_MODEL="Qwen4-35B-A3B"
```

You can also hot-add or remove Colab tunnel nodes while the pool router is running via `/v1/admin/backends`:

```sh
curl -X POST http://127.0.0.1:18080/v1/admin/backends \
  -H "Content-Type: application/json" \
  -H "x-api-key: <ADMIN_KEY>" \
  -d '{"id":"qwen4-l4-3","base_url":"https://xxxx.trycloudflare.com","api_key":"<NODE_KEY>","max_inflight":4}'
```

## Step 4: Persistent watchdog (keepalive & auto-recovery)

Because Google Colab recycles idle or long-lived VMs, run the persistent watchdog daemon to send periodic heartbeats, monitor `/health`, and automatically re-provision + hot-update the local pool router if Colab evicts the VM:

```sh
make colab-watchdog
# Or customize interval / session:
bash scripts/colab-l4-service.sh watchdog --session qwen4-l4-1 --interval 90
```

## Step 5: Monitor or stop billing

```sh
make colab-status
make colab-logs
bash scripts/colab-l4-service.sh down --all
```

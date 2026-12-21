# Agent Note: Zero-Python C++20 Anthropic gateway, key issuer, and multi-Colab L4 pool router

Status: implemented

## Problem

Previously, `src/qwen4_basalt/` and upstream `Basalt-Ada/serve/` required a full Python 3.12 runtime, `.venv`, `aiohttp`, and `jinja2` to configure the engine and expose HTTP APIs over the C++/CUDA `bin/basalt` worker. Meanwhile, scaling usable token volume on Google Colab L4 (72W TDP, 300 GB/s) requires multi-instance Colab pooling, sticky prefix-cache routing, failover across ephemeral Cloudflare Tunnels, and per-key token accounting—none of which belonged in a heavy Python control plane.

## Decision

Remove all Python source code, tests, and runtime packages from the repository and `Dockerfile`, replacing them with a single zero-Python **C++20** binary (`qwen4-gateway`, linking only `libcurl` and `pthread`):

1. **Direct C++ stdio IPC to `Basalt-Ada`**: `BasaltEngine` spawns `bin/basalt --serve` directly and speaks `GENT`/`BGENT`, `PROMPT`/`PFREE`, `T`/`BT`, `DONE`/`BDONE`, and `STOP`/`BSTOP`, decoding tokens in C++ via `TokenDecoder` loaded straight from the `.basalt` v2 `tokenizer/vocab.json` section.
2. **Native Anthropic Messages API**: `Qwen4StreamParser` and `HttpServer` implement `POST /v1/messages` (streaming SSE and non-streaming, `thinking` blocks, `tool_use`/`tool_result`, `tool_choice`, `stop_sequences`) and `/v1/messages/count_tokens` directly in C++20 for out-of-the-box Claude Code compatibility.
3. **Built-in key issuer and token ledger**: `KeyStore` mints `sk-ant-qwen4-...` keys using `/dev/urandom`, stores SHA-256 hashes in a `0600` JSON ledger, enforces per-key token budgets and revocations, and records `input_tokens`, `cache_read_input_tokens`, and `output_tokens`.
4. **Multi-Colab L4 pool router and persistent watchdog**: `PoolRouter` aggregates multiple Colab L4 Cloudflare Tunnel endpoints with background `/health` checks, sticky prefix affinity (preserving KV cache hits), least-inflight load balancing, automatic failover, and zero-buffering SSE pass-through. `scripts/colab-l4-service.sh watchdog` runs continuous keepalive heartbeats and automatic VM re-provisioning with live pool hot-updates when Colab recycles a VM.
5. **Self-contained C++/CUDA source tree (`engine/`)**: Vendor the complete C++/CUDA `Basalt-Ada` engine source (`engine/CMakeLists.txt`, `engine/cmake/`, `engine/include/`, `engine/src/`, `engine/tools/vision/`) directly into this repository with zero Python files so both `Dockerfile` and Colab VMs build completely offline from this repository without external `git clone`.

## Alternatives considered

- **Keep Python `qwen4_basalt` + `Basalt-Ada/serve/`**: Rejected because the user explicitly required removing all Python code in favor of a pure C++ stack, and removing Python also shrinks the single-layer `FROM scratch` Docker image and eliminates virtualenv startup overhead on Colab VMs.
- **Write custom CUDA kernels and an inference engine from scratch**: Rejected because `Basalt-Ada`'s existing C++/CUDA `sm_89` `qwen4exp` + `DFlash2` kernels already saturate L4's 72W / 300 GB/s hardware envelope (`143–160 tok/s` decode, `2,870 tok/s` prefill). Total token volume scales far faster via `--parallel` batching and multi-Colab L4 pooling than re-implementing CUDA kernels.
- **Switch inference engine to `llama.cpp`**: Rejected for the primary Colab L4 `Qwen4-35B-A3B` target because `Basalt-Ada`'s `DFlash2` `--spec 8`, `k8v4` KV cache, and 3-tier Engram streaming deliver substantially higher throughput on 24 GB Ada cards.

## Consequences

- Zero Python files remain in the repository or inside the shipped Docker image (`scripts/verify-single-layer.sh` fails if `python3`, `.venv`, or `serve/` appears in the image).
- `qwen4-gateway` compiles cleanly on macOS (`clang++`) and Linux (`g++` / Docker / Colab VM) in under 5 seconds.
- First-time `.gguf` to `.basalt` conversion is no longer bundled in the runtime image; Colab VMs restore verified `.basalt` packs from Google Drive or `BASALT_PACK_URL`.

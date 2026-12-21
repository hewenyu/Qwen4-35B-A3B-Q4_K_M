# Agent Note: Zero-Python C++20 single-key Anthropic upstream node for Basalt-Ada and Colab L4

Status: implemented

## Problem

Previously, `src/qwen4_basalt/` and upstream `Basalt-Ada/serve/` required a full Python 3.12 runtime, `.venv`, `aiohttp`, and `jinja2` to configure the engine and expose HTTP APIs over the C++/CUDA `bin/basalt` worker. Meanwhile, multi-backend scheduling and user-level API key management already live in the caller's upper-layer gateway, so duplicating a multi-node pool router, `libcurl` reverse proxy, and multi-key billing ledger inside this upstream node adds unnecessary moving parts and dependencies.

## Decision

Remove all Python source code and ship a single zero-Python, zero-external-dependency **C++20** upstream binary (`qwen4-gateway`, linking only `pthread`) alongside the complete vendored C++/CUDA `Basalt-Ada` engine source (`engine/`):

1. **Direct C++ stdio IPC + embedded BPE encoder**: `BasaltEngine` spawns `bin/basalt --serve` directly, speaks `GEN`/`GENT`/`BGEN`/`BGENT`/`T`/`BT`/`DONE`/`BDONE`/`STOP`/`BSTOP`, embeds `engine/src/program/tokenizer/{bpe.cpp,pretok_qwen35.cpp,unicode_flags.cpp}` for exact BPE encoding on packs without engine-side `text_prompt=1`, and decodes streamed tokens via `TokenDecoder` loaded straight from `.basalt`.
2. **Native Anthropic Messages API**: `Qwen4StreamParser` and `HttpServer` implement `POST /v1/messages` (streaming SSE and non-streaming, `thinking` blocks, `tool_use`/`tool_result`, `tool_choice`, `stop_sequences`), `POST /v1/messages/count_tokens`, `GET /v1/models`, `GET /health`, and `GET /v1/status`.
3. **Single static upstream API key**: `HttpServer` authenticates `x-api-key` or `Authorization: Bearer` against one static SHA-256 hashed secret (`--api-key` / `--api-key-file` / `BASALT_API_KEY`), delegating multi-tenant key issuance and multi-backend routing to the upper-layer gateway.
4. **Self-contained source + Colab L4 watchdog**: Vendor the complete C++/CUDA `engine/` tree (zero Python) so `Dockerfile` and Colab VMs build from local sources, and provide a `scripts/colab-l4-service.sh watchdog` daemon (`12s` retry when grabbing L4, `60s` keepalive once healthy) to recover automatically when Colab recycles VMs.

## Alternatives considered

- **Keep Python `qwen4_basalt` + `Basalt-Ada/serve/`**: Rejected because removing Python eliminates virtualenv overhead and shrinks the single-layer `FROM scratch` Docker image.
- **Embed a multi-Colab `PoolRouter` + multi-key `KeyStore` (`libcurl`) inside this repo**: Rejected because the operator already runs an upper-layer multi-backend gateway; removing `PoolRouter` and `KeyStore` removes the `libcurl` build/runtime dependency entirely and keeps this repo focused on fast, reliable single-node upstream inference.
- **Write custom CUDA kernels from scratch**: Rejected because `Basalt-Ada`'s vendored `sm_89` `qwen4exp` + `DFlash2` kernels already saturate L4's 72W / 300 GB/s hardware envelope.

## Consequences

- Zero Python files and zero third-party C++ libraries (only standard C++20 + `pthread`) are needed to build and test `qwen4-gateway`.
- `scripts/verify-single-layer.sh` enforces both `len(.RootFS.Layers) == 1` and absence of `python3`, `.venv`, and `serve/`.
- Each Colab L4 instance exposes one HTTPS Cloudflare Tunnel endpoint + one static upstream API key for direct registration in any upper-layer gateway.

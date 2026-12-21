# Architecture

`Qwen4-35B-A3B-Q4_K_M` ships a **zero-Python, pure C++20** serving stack (`qwen4-gateway`) paired with `KurrynDev13/Basalt-Ada` (`sm_89`, `qwen4exp` architecture only), CUDA 13.5 runtime + R580+ compatibility layer, NVDEC-enabled FFmpeg shared libraries, and the calibrated hot-expert profile (`qwen4exp-40x256.prof`) inside a single-layer OCI image (`len(.RootFS.Layers) == 1`).

## Component map

```mermaid
flowchart LR
    Client["Claude Code / Anthropic SDK"] -->|"POST /v1/messages (x-api-key)"| Pool["qwen4-gateway pool (C++20 Router + KeyStore)"]
    Pool -->|"HTTPS CF Tunnel (Sticky KV Affinity + Failover)"| Node1["Colab L4 #1: qwen4-gateway serve (C++20)"]
    Pool -->|"HTTPS CF Tunnel (Least-Inflight)"| Node2["Colab L4 #N: qwen4-gateway serve (C++20)"]
    Node1 -->|"POSIX Pipe IPC (GENT/BGENT/T/BT/DONE)"| Engine1["bin/basalt --serve (CUDA 13.5 sm_89)"]
    Engine1 -->|"VRAM tier"| VRAM["L4 24GB VRAM (10,240 Experts, k8v4/int8 KV, DFlash2)"]
    Engine1 -->|"Pinned RAM + NVMe"| Storage["Host RAM + /models/.basalt + /data Cache"]
```

## Pure C++20 modules (`cpp/`)

- `json.hpp` / `json.cpp`: Self-contained UTF-8 JSON DOM parser and serializer.
- `sha256.hpp` / `sha256.cpp`: SHA-256 digest, `/dev/urandom` CSPRNG key generation, and constant-time secret comparison.
- `basalt_pack.hpp` / `basalt_pack.cpp`: Binary `BASALTMF` v2 parser, `meta` SHA-256 validator, and GPT-2 byte-level BPE streaming UTF-8 `TokenDecoder` reading `tokenizer/vocab.json` directly from `.basalt`.
- `presets.hpp` / `presets.cpp`: `preset_registry()` (`l4-24g`, `rtx4090-24g`, `rtx4080-16g`, `rtx4070-12g`, `l40s-48g`), `nvidia-smi` + `/proc/meminfo` hardware probe, and `bin/basalt --serve` argument builder.
- `qwen4_protocol.hpp` / `qwen4_protocol.cpp`: Anthropic Messages to Qwen4 `<|im_start|>` template renderer (`system`, `thinking` / `budget_tokens` / `effort`, `tools`, `tool_use`, `tool_result`, `tool_choice`) and byte-safe `Qwen4StreamParser` state machine emitting `ThinkingDelta`, `TextDelta`, and typed `ToolCall` events without leaking partial XML tags.
- `basalt_engine.hpp` / `basalt_engine.cpp`: Direct POSIX `pipe`/`fork`/`execvp` supervisor for `bin/basalt --serve`, driving solo (`GENT`) and concurrent multi-slot batch (`BGENT`/`BADM`/`BT`/`BDONE`) generation, `PROMPT`/`PFREE` token counting, and instant `STOP`/`BSTOP` cancellation.
- `key_store.hpp` / `key_store.cpp`: Multi-key issuer (`sk-ant-qwen4-...`), hashed secret storage (`0600` atomic JSON), revocation, per-key token budget enforcement, and real-time token usage accounting.
- `pool_router.hpp` / `pool_router.cpp`: `libcurl`-backed multi-Colab L4 HTTPS router with background `/health` probes, sticky prefix-cache affinity, least-inflight load balancing, automatic failover on `502`/`503`/`504` or transport errors, and zero-buffering SSE pass-through with usage extraction.
- `http_server.hpp` / `http_server.cpp`: POSIX HTTP/1.1 + chunked SSE server exposing `POST /v1/messages`, `POST /v1/messages/count_tokens`, `GET /v1/models`, `GET /health`, `GET /v1/status`, `/v1/admin/keys`, and `/v1/admin/backends`.

## Single-layer zero-Python container layout

`Dockerfile` starts from pure `ubuntu:24.04`:

1. `builder`: Installs `cuda-minimal-build-13-5`, `libcublas-dev-13-5`, and `libcurl4-openssl-dev`; compiles vendored `engine/` (`Basalt-Ada` CUDA `sm_89`, `qwen4exp`) and `cpp/` (`qwen4-gateway`) completely from local repository sources (no external `git clone`); strips all binaries.
2. `rootfs`: Installs only `cuda-cudart-13-5`, `libcublas-13-5`, `cuda-compat-13-5`, `libcurl4t64`, `libgomp1`, FFmpeg 6 runtime libs, and `curl` — **no `python3` or `.venv`**. Copies `/opt/basalt/bin/*`, `profiles/qwen4exp-40x256.prof`, and `/usr/local/bin/docker-entrypoint.sh`.
3. `runtime` / `all-in-one` (`FROM scratch`): Single OCI layer verified by `scripts/verify-single-layer.sh`.

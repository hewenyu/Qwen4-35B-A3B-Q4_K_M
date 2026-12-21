# Architecture

`Qwen4-35B-A3B-Q4_K_M` ships a **zero-Python, zero-external-dependency C++20** upstream Anthropic Messages server (`qwen4-gateway`, linking only `pthread`) alongside the complete vendored C++/CUDA `Basalt-Ada` engine source (`engine/`, `sm_89` `qwen4exp`), CUDA 13.5 runtime + R580+ compatibility layer, NVDEC-enabled FFmpeg shared libraries, and `profiles/qwen4exp-40x256.prof` inside a single-layer OCI image (`len(.RootFS.Layers) == 1`).

## Component map

```mermaid
flowchart LR
    Gateway["Upper-Layer Gateway / Client"] -->|"HTTPS CF Tunnel + single x-api-key"| Node["qwen4-gateway serve (C++20, zero deps)"]
    Node -->|"POSIX Pipe IPC (GEN/GENT/BGEN/T/BT/DONE)"| Engine["bin/basalt --serve (CUDA 13.5 sm_89)"]
    Engine -->|"VRAM tier"| VRAM["L4 24GB VRAM (10,240 Experts, k8v4/int8 KV, DFlash2)"]
    Engine -->|"Pinned RAM + NVMe"| Storage["Host RAM + /models/.basalt + /data Cache"]
```

## Pure C++20 modules (`cpp/` + `engine/src/program/tokenizer/`)

- `json.hpp` / `json.cpp`: Self-contained UTF-8 JSON DOM parser and serializer.
- `sha256.hpp` / `sha256.cpp`: SHA-256 digest, `/dev/urandom` ID generator, and constant-time API key comparison.
- `basalt_pack.hpp` / `basalt_pack.cpp`: Binary `BASALTMF` v2 parser, `meta` SHA-256 validator, and GPT-2 byte-level BPE streaming UTF-8 `TokenDecoder` reading `tokenizer/vocab.json` directly from `.basalt`.
- `presets.hpp` / `presets.cpp`: `preset_registry()` (`l4-24g`, `rtx4090-24g`, `rtx4080-16g`, `rtx4070-12g`, `l40s-48g`), `nvidia-smi` + `/proc/meminfo` hardware probe, and `bin/basalt --serve` argument builder.
- `qwen4_protocol.hpp` / `qwen4_protocol.cpp`: Anthropic Messages to Qwen4 `<|im_start|>` template renderer (`system`, `thinking` / `budget_tokens` / `effort`, `tools`, `tool_use`, `tool_result`, `tool_choice`) and byte-safe `Qwen4StreamParser` emitting `ThinkingDelta`, `TextDelta`, and typed `ToolCall` events without leaking partial XML tags.
- `basalt_engine.hpp` / `basalt_engine.cpp`: Direct POSIX `pipe`/`fork`/`execvp` supervisor for `bin/basalt --serve` with embedded native C++ Qwen4 BPE encoder (`bpe.cpp` + `pretok_qwen35.cpp`), supporting solo (`GEN`/`GENT`) and concurrent multi-slot batch (`BGEN`/`BGENT`/`BADM`/`BT`/`BDONE`) generation plus `STOP`/`BSTOP` cancellation.
- `http_server.hpp` / `http_server.cpp`: POSIX HTTP/1.1 + chunked SSE server enforcing a single static upstream API key and exposing `POST /v1/messages`, `POST /v1/messages/count_tokens`, `GET /v1/models`, `GET /health`, and `GET /v1/status`.

## Single-layer zero-Python container layout

`Dockerfile` starts from pure `ubuntu:24.04`:

1. `builder`: Installs `cuda-minimal-build-13-5` and `libcublas-dev-13-5`; compiles vendored `engine/` (`Basalt-Ada` CUDA `sm_89`, `qwen4exp`) and `cpp/` (`qwen4-gateway`) completely from local repository sources (no external `git clone`); strips all binaries.
2. `rootfs`: Installs only `cuda-cudart-13-5`, `libcublas-13-5`, `cuda-compat-13-5`, `libgomp1`, FFmpeg 6 runtime libs, and `curl` — **no `python3` or `.venv`**. Copies `/opt/basalt/bin/*`, `profiles/qwen4exp-40x256.prof`, and `/usr/local/bin/docker-entrypoint.sh`.
3. `runtime` / `all-in-one` (`FROM scratch`): Single OCI layer verified by `scripts/verify-single-layer.sh`.

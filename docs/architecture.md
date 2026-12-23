# Architecture

`Qwen4-35B-A3B-Q4_K_M` ships a zero-Python, zero-third-party-library C++20 Anthropic Messages server (`qwen4-gateway`, linking only OS libraries: `pthread` on Linux; `ws2_32`, `winhttp`, `bcrypt`, and `shell32` on Windows) alongside the vendored C++/CUDA `Basalt-Ada` engine source (`engine/`, `sm_89` `qwen4exp`), CUDA 13.5 runtime + R580+ compatibility layer, NVDEC-enabled FFmpeg shared libraries, and `profiles/qwen4exp-40x256.prof` inside a single-layer OCI image (`len(.RootFS.Layers) == 1`).

## Component map

```mermaid
flowchart LR
    Gateway["Upper-Layer Gateway / Client"] -->|"HTTPS CF Tunnel + single x-api-key"| Node["qwen4-gateway serve (C++20, zero deps)"]
    Node -->|"Pipe IPC (ENC/ENCV/GEN/GENT/GENI/BGEN/BGENI/T/BT/DONE)"| Engine["qwen4-gateway --basalt-worker --serve --vision (CUDA sm_89)"]
    Engine -->|"VRAM tier"| VRAM["L4 24GB VRAM (10,240 Experts, q4_0/int8 KV, DFlash2)"]
    Engine -->|"Pinned RAM + NVMe"| Storage["Host RAM + /models/.basalt + /data Cache"]
```

## Pure C++20 modules (`cpp/` + `engine/src/program/tokenizer/`)

- `json.hpp` / `json.cpp`: Self-contained UTF-8 JSON DOM parser and serializer.
- `sha256.hpp` / `sha256.cpp`: SHA-256 digest, OS CSPRNG ID generator (`BCryptGenRandom` on Windows, `/dev/urandom` on POSIX), and constant-time API key comparison.
- `basalt_pack.hpp` / `basalt_pack.cpp`: Binary `BASALTMF` v2 parser, `meta` SHA-256 validator, and GPT-2 byte-level BPE streaming UTF-8 `TokenDecoder` reading `tokenizer/vocab.json` directly from `.basalt`.
- `presets.hpp` / `presets.cpp`: `preset_registry()` (see [configuration.md](configuration.md)), cross-platform `nvidia-smi` + RAM hardware probe (`Win32` and Linux), and `basalt --serve` argument builder (selecting `--spec 0` when `parallel > 1`).
- `model_downloader.hpp` / `model_downloader.cpp`: Resumable HTTPS Range downloader (`WinHTTP` on Windows, system `curl` on POSIX) supporting `DownloadSource` (`modelscope`, `hf-mirror`, `huggingface`, `url`), SSRF host blocking, models-directory path jail, `.basalt` enforcement, and `BASALTMF` v2 verification.
- `webui.hpp`: Embedded Chinese (`zh-CN`) HTML/JS control panel (`GET /`, `GET /ui`) for `qwen4-gateway ui`, exposing model download progress, service start/stop, throughput metrics, and streaming chat testing.
- `qwen4_protocol.hpp` / `qwen4_protocol.cpp`: Anthropic Messages (`render_anthropic_to_qwen4`) and OpenAI Responses (`render_responses_to_qwen4`, supporting both `function` and freeform `custom` tools such as Codex `apply_patch`) to Qwen4 `<|im_start|>` renderers with native zero-dependency base64 / `data:` URL multimodal image & video extraction (`image`, `input_image`, `video`, `video_url`, `input_video`, `input_file` with optional `fps`/`max_frames`/`max_tokens`; remote HTTP(S) URLs rejected to prevent SSRF), typed `ThinkingMode` (`off|auto|on`), and byte-safe `Qwen4StreamParser`.
- `video_guard.hpp` / `video_guard.cpp`: Zero-dependency pure C++20 binary MP4/MOV (`ftyp`/`moov`/`stsd`/`stts`) and WebM/MKV (`EBML`/`Tracks`) container prober enforcing gateway pre-flight video limits (default `1920x1080` orientation-agnostic, `<= 60 fps`, `<= 600s`) with instant HTTP `400` rejection before disk write or GPU wake, backed by FFmpeg stream-header defense-in-depth inside `ENCV`.
- `basalt_engine.hpp` / `basalt_engine.cpp`: Cross-platform (`CreateProcessA` Win32 pipes and POSIX `pipe`/`fork`/`execvp`) supervisor for `--basalt-worker --serve --vision` with embedded native C++ Qwen4 BPE encoder (`bpe.cpp` + `pretok_qwen35.cpp`), supporting text (`GEN`/`GENT`/`BGEN`/`BGENT`) and native GPU image/video (`ENC`/`ENCV` + `<t seconds><|vision_start|><|image_pad|>/<|video_pad|>...<|vision_end|>` token splicing + SHA-256 embedding cache + `GENI`/`BGENI`) generation plus `STOP`/`BSTOP` cancellation.
- `http_server.hpp` / `http_server.cpp`: Cross-platform (`WinSock2` and POSIX) HTTP/1.1 + chunked SSE server exposing public `GET /health` and API-key-authenticated `/v1/*` routes (`POST /v1/messages`, `POST /v1/responses`, `POST /v1/messages/count_tokens`, `GET /v1/models`, `GET /v1/status`). Control routes (`GET /`, `GET /ui`, `/api/ui/*`, `/api/engine/*`, `/api/download/*`) stay disabled (`404`) in `serve` mode; in `ui` mode (or `--enable-webui`), they require the configured API key, reject cross-origin `Origin` headers and non-JSON `POST`s, and never emit wildcard CORS headers.

## Single-layer zero-Python container layout

`Dockerfile` starts from pure `ubuntu:24.04`:

1. `builder`: Installs `cuda-minimal-build-13-5` and `libcublas-dev-13-5`; compiles `CMakeLists.txt` with `-DQWEN4_EMBED_ENGINE=ON` (`engine/` `Basalt-Ada` CUDA `sm_89` `qwen4exp` statically embedded into `qwen4-gateway`) completely from local repository sources (no external `git clone`); strips `/opt/basalt/bin/qwen4-gateway`.
2. `rootfs`: Installs only `cuda-cudart-13-5`, `libcublas-13-5`, `cuda-compat-13-5`, `libgomp1`, FFmpeg 6 runtime libs, and `curl` — **no `python3` or `.venv`**. Copies strictly the single `/opt/basalt/bin/qwen4-gateway` binary, `profiles/qwen4exp-40x256.prof`, and `/usr/local/bin/docker-entrypoint.sh`.
3. `runtime` / `all-in-one` (`FROM scratch`): Single OCI layer with strictly one executable in `/opt/basalt/bin`, verified by `scripts/verify-single-layer.sh`.

# Agent Note: Ada sm_89 CUDA kernel optimizations, Windows portable release, ModelScope downloader, and embedded WebUI

Status: implemented

## Problem

1. On Colab NVIDIA L4 (`sm_89`, `300 GB/s` GDDR6, `72W` TDP), baseline `Qwen4-35B-A3B-Q4_K_M` decode ran at `31.21 ms/window` (`70–103 tok/s`). Several `Basalt-Ada` fast paths were hardcoded to `N=2560` (`q6k_vhead`), skipped `Q6_K` (`Dflash2Head::Listed`), left `hc_up_cp` uncoalesced, launched 4 blocks in the `NE=256` router, and gated `dense_tc_pair` at `sms >= 96`.
2. `build_basalt_serve_args` passed `--spec 8` when `parallel > 1`, breaking `--batch 4/8` startup on DFlash2 packs. SSE `thinking` blocks also omitted `signature_delta`.
3. Windows RTX 4060 Ti 16GB (`sm_89`) users in mainland China need a portable zero-Python, zero-third-party-library binary release with resumable ModelScope (`modelscope.cn`) downloads and a local WebUI without installing WSL or Python.

## Decision

1. **Five `sm_89` CUDA optimizations in `engine/`**:
   - Coalesce `hc_up_cp` warp copies in `hc_fused.cu`.
   - Template `q6k_vhead` (2-bit INT8 Tensor Core proxy + exact rescore) and add `q6k_head_mmvq_rows` for `BPR=8` (`N=2048`), cutting LM head time by `-61%` and enabling `Dflash2Head::Listed` (`-42%` draft time, configurable via `BASALT_DFLASH2_BASE_VOCAB`).
   - Replace the 4-block `NE=256` router with a 32-block shared-weight GEMV + 1-warp softmax/top-8 selector supporting opt-in `BASALT_ROUTE_TOPK` / `BASALT_ROUTE_MIN_W` tail pruning restricted to all-resident `ar_on()` VRAM paths (preventing CPU-tier stalls or aborts on partial-VRAM 16 GB GPUs).
   - Lower the `dense_tc_pair` threshold in `record_gdn.cpp` (`prefer_dense_tc_pair`) to `sms >= 58` so L4 and 4080/4090/L40S use `dense_tc_pair` by default, set `l4-24g` single-stream KV to `q4_0`, and select `--spec 0` when `parallel_slots > 1`.
2. **Cross-platform Windows C++20 gateway, ModelScope downloader, and hardened embedded WebUI**:
   - Port `HttpServer` (`WinSock2`), `BasaltEngine` (`CreateProcessA` + Win32 pipes), `sha256` (`BCryptGenRandom`), and `presets` (`rtx4060ti-16g` + Win32 RAM probe) to compile under MSVC with only OS system libraries.
   - Add `ModelDownloader` (`WinHTTP` on Windows, system `curl` on POSIX) with typed `DownloadSource`/`DownloadState` enums, HTTPS-only URL checks, SSRF private-host blocking, `.basalt`-only destination path jail, and `BASALTMF` v2 verification.
   - Embed a single-binary HTML/JS WebUI (`cpp/include/qwen4/webui.hpp`, `qwen4-gateway ui`) disabled by default (`404`) in `serve` mode, authenticated via API key when configured, and protected against localhost CSRF (same-origin + `application/json` + no wildcard CORS on `/api/*`).
   - Add typed `ThinkingMode` (`BASALT_THINKING_MODE=off|auto|on`, default `off`) so Claude Code / Codex / `pi` callers get fast, direct text + tool execution without multi-thousand-token `<think>` loops (`auto` caps unspecified `adaptive` effort to `low`).
   - Add native OpenAI Responses API (`POST /v1/responses`, streaming SSE + non-streaming JSON) alongside Anthropic `POST /v1/messages` in `qwen4_protocol.cpp` and `http_server.cpp`, handling both `function_call` and Codex freeform `custom_tool_call` (`apply_patch`) with zero third-party libraries.
   - Unify Windows, Linux Docker (`Dockerfile`), and Colab L4 (`scripts/colab-l4-service.sh`) onto a single executable (`qwen4-gateway` / `qwen4-gateway.exe`) built with `-DQWEN4_EMBED_ENGINE=ON` (linking `engine/`'s `basalt_runtime` directly and self-reexecing via `--basalt-worker` for crash/VRAM isolation), mechanically verified by `scripts/verify-single-layer.sh` and `.github/workflows/release-windows.yml`.
   - Fix two engine NVDEC bottlenecks for 4K/AV1 video decoding: (a) increase NVDEC VRAM borrow headroom in `engine/src/models/qwen4exp/serve/vision.cpp` from `+1 MiB` to `+64 MiB` so VMM segment rounding never leaves `free_b - floor_b` fractionally below `nvdec_need` on 4K streams, and (b) switch software-priority FFmpeg decoders (`libdav1d`/`libaom-av1`/`libvpx-vp9`/`libvpx`) to FFmpeg's CUDA-capable native `av1`/`vp9`/`vp8` decoders when GPU NVDEC is active (`engine/src/vision/video.cpp`), with automatic CPU fallback if `avcodec_open2` fails.
   - Add two-layer C++20 video admission policy (`cpp/src/video_guard.cpp` pure-binary MP4/MOV & WebM/MKV container prober + `engine/src/vision/video.cpp` `check_video_policy` defense-in-depth before VRAM shrink/decode) enforcing orientation-agnostic `1920x1080` resolution, `<= 60 fps` source frame rate (`+0.5` VFR slack, rejecting `90/120/240 fps`), and `<= 600s` (10 min) duration by default (`BASALT_VIDEO_MAX_WIDTH/HEIGHT/FPS/SECONDS`), returning HTTP `400 invalid_request_error` immediately and exposing `video_limits` on `/v1/status`.
   - Implement native zero-dependency C++20 multimodal image & video recognition across both `POST /v1/messages` (Anthropic `image`/`video`/`video_url` base64 & `data:` URLs in user turns and `tool_result` arrays) and `POST /v1/responses` (OpenAI `input_image`/`input_video`/`video_url`/`input_file` in user turns and `function_call_output` arrays), driving `basalt --serve --vision` via `ENC`/`ENCV` (NVDEC/FFmpeg), dynamic vocab `<t seconds><|vision_start|><|image_pad|>/<|video_pad|>...<|vision_end|>` token splicing, bounded `256 MiB` (`160 MiB` single-item) SHA-256 media embedding cache for up to 10-minute videos, and `GENI`/`BGENI` with space-free RAII temp files (rejecting remote HTTP(S) media URLs to avoid SSRF).

## Alternatives considered

- **Build a native Win32/Qt/ImGui desktop GUI**: Rejected because Qt or ImGui adds external dependencies and breaks the zero-third-party-library C++20 invariant; an embedded WebUI served by `qwen4-gateway ui` needs zero external libraries.
- **Bundle Python `modelscope` CLI for model downloads**: Rejected because it violates the zero-Python runtime invariant; direct HTTPS Range requests via `WinHTTP` / `curl` resolve ModelScope URLs natively.
- **Expose WebUI control routes in `serve` mode by default**: Rejected because `serve` is exposed over public Cloudflare Tunnels; disabling control routes in `serve` mode eliminates unauthenticated engine-control and disk-write attack surfaces.
- **Default to lossy `BASALT_ROUTE_TOPK=5` everywhere**: Rejected as default to keep 100% mathematical fidelity by default; exposed as opt-in `BASALT_ROUTE_TOPK` on all-resident `ar_on()` GPUs (`203.4 tok/s` at `--batch 8` or `19.4 ms/window` solo).

## Consequences

- Colab L4 single-stream lossless round latency drops `-32%` (`31.21 -> 21.34 ms/window`, `119–148.8 tok/s`); 8-way concurrent batching reaches `183.9 tok/s` lossless and `203.4 tok/s` with `BASALT_ROUTE_TOPK=5`.
- Tagging `v*` triggers `.github/workflows/release-windows.yml` to publish a self-contained Windows `sm_89` zip with single-executable `qwen4-gateway.exe` and verified CUDA 13.0 runtime DLLs.
- `scripts/colab-l4-service.sh` caches and restores the optimized single-binary `/opt/basalt/bin/qwen4-gateway` via GHCR / Google Drive so VM recoveries skip CUDA compilation.

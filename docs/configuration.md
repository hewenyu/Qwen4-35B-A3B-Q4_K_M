# Configuration Reference

`qwen4-gateway` reads `BASALT_*` environment variables (or CLI flags), selects a hardware preset from `preset_registry()` (`cpp/src/presets.cpp`), and drives the inference engine over Win32 pipes (`CreateProcessA`) on Windows or POSIX pipes on Linux. When built with `-DQWEN4_EMBED_ENGINE=ON` (the portable Windows release), `qwen4-gateway.exe` embeds `Basalt-Ada` directly and spawns itself via `--basalt-worker` so only a single executable is shipped while preserving full VRAM cleanup on stop/reconfigure; launching `qwen4-gateway.exe` with no arguments on Windows enters `ui` mode and opens the browser.

## Hardware presets (`BASALT_PRESET`)

`BASALT_PRESET=auto` (default) inspects the visible GPU via `nvidia-smi`:

| Preset | Target GPU (`sm_89`) | VRAM | `max-context` | `kv` | `vram-reserve-mib` | `prefill-cpu-share` | `spec` |
|---|---|---:|---:|---|---:|---:|---:|
| `l4-24g` | NVIDIA L4 (Colab / Cloud) | 24 GB | `262144` | `q4_0` | `600` | `0.0` | `8` |
| `rtx4090-24g` | GeForce RTX 4090 | 24 GB | `262144` | `k8v4` | `768` | `0.0` | `8` |
| `rtx4080-16g` | GeForce RTX 4080 | 16 GB | `262144` | `k8v4` | `600` | `0.0` | `8` |
| `rtx4060ti-16g` | GeForce RTX 4060 Ti 16 GB | 16 GB | `262144` | `q4_0` | `512` | `0.0` | `8` |
| `rtx4070-12g` | GeForce RTX 4070 / SUPER | 12 GB | `131072` | `k8v4` | `600` | `0.0` | `8` |
| `l40s-48g` | NVIDIA L40 / L40S | 48 GB | `262144` | `int8` | `1024` | `0.0` | `8` |

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `HOST_GPU_ID` | `0` | Host GPU reserved by `docker-compose.yml` to isolate co-tenant GPUs |
| `BASALT_PRESET` | `auto` | Hardware preset (`auto`, `l4-24g`, `rtx4090-24g`, `rtx4080-16g`, `rtx4060ti-16g`, `rtx4070-12g`, `l40s-48g`) |
| `BASALT_BIN` | `/opt/basalt/bin/basalt` | Path to the C++/CUDA Basalt-Ada engine binary |
| `BASALT_PORT` | `18080` | HTTP listen port for Anthropic `/v1/messages` |
| `BASALT_HOST` | `0.0.0.0` (`serve`) / `127.0.0.1` (`ui`) | HTTP bind address |
| `BASALT_MODEL_PATH` | `/models/Qwen4-35B-A3B-Q4_K_M.basalt` | Path to the verified `BASALTMF` v2 pack |
| `BASALT_MODEL_ALIAS` | `Qwen4-35B-A3B` | Model identifier returned by `/v1/models` |
| `BASALT_GPU` | `0` | Container-visible GPU index (`"0"`, `"0,1"`, or `"all"`) |
| `BASALT_MAX_CONTEXT` | `262144` | Elastic KV context length in tokens (native ceiling `1048576`) |
| `BASALT_KV` | preset | KV cache precision (`k8v4`, `int8`, `q4_0`, `fp16`). `BASALT_PARALLEL > 1` requires `int8` |
| `BASALT_PARALLEL` | `1` | Concurrent decoding batch slots (`1..8`; requires `BASALT_KV=int8` when `> 1`) |
| `BASALT_SPEC` | `8` (`parallel=1`) / `0` (`parallel>1`) | `DFlash2` verification window (`0` disables drafting; defaults to `0` when `BASALT_PARALLEL > 1`) |
| `BASALT_PREFILL_CPU_SHARE` | `0.0` | CPU share for streamed prefill experts |
| `BASALT_VRAM_RESERVE_MIB` | preset | Free VRAM floor reserved for CUDA graphs and buffers |
| `BASALT_CONVERSATION_CACHE_MIB` | `2048` | Host RAM budget for parked conversations |
| `BASALT_CONVERSATION_CACHE_DISK_MIB` | `16384` | Disk cache budget for persistent conversations |
| `BASALT_EXPERT_PROFILE` | `/data/profiles/qwen4exp-40x256.prof` | Hot-expert placement profile (`off` disables) |
| `BASALT_THINKING_MODE` | `off` | Upstream `<think>` policy: `off` forces direct execution (ignores client `thinking`), `auto` honors client `thinking` (defaulting `adaptive` without effort to `low`), `on` forces `<think>` |
| `BASALT_REASONING_EFFORT` | unset | Default reasoning effort (`none`, `low`, `medium`, `high`, `xhigh`) when thinking is active |
| `BASALT_API_KEY` | unset | Single static upstream API key accepted via `x-api-key` or `Authorization: Bearer` |
| `BASALT_API_KEY_FILE` | unset | Path to `0600` file containing the upstream API key |
| `BASALT_ROUTE_TOPK` | `8` | Optional MoE top-k expert cap (`2..8`, all-resident `ar_on()` VRAM path only; `8` = lossless, `5` = Turbo) |
| `BASALT_ROUTE_MIN_W` | `0.0` | Optional normalized router tail weight floor (`(0.0, 0.5)`, all-resident `ar_on()` VRAM path only; `0.0` = disabled) |
| `BASALT_DFLASH2_BASE_VOCAB` | `40960` | Base BPE rows scored by `Dflash2Head::Listed` (`4096..n_vocab-2048`; `246272` max for Qwen4's `248,320` vocab) |
| `BASALT_GDN_PAIR` | auto (`sms>=58`) | Force `dense_tc_pair` (`1`) or side-stream `z_fork` (`0`) in GDN layers |
| `BASALT_VIDEO_MAX_WIDTH` | `1920` | Orientation-agnostic video long-side resolution cap (rejects >1080p uploads with HTTP `400`) |
| `BASALT_VIDEO_MAX_HEIGHT` | `1080` | Orientation-agnostic video short-side resolution cap (`1920x1080` landscape & `1080x1920` portrait accepted) |
| `BASALT_VIDEO_MAX_FPS` | `60` | Max source frame rate of uploaded videos (`<= 60.5` fps VFR tolerance; rejects `90`/`120`/`240` fps with HTTP `400`) |
| `BASALT_VIDEO_MAX_SECONDS` | `600` | Max uploaded video duration in seconds (default 10 minutes) |

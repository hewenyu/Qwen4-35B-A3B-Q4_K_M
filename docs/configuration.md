# Configuration Reference

`qwen4-gateway` reads `BASALT_*` and `QWEN4_*` environment variables (or CLI flags), selects a hardware preset from `preset_registry()` (`cpp/src/presets.cpp`), and spawns `/opt/basalt/bin/basalt --serve` directly over POSIX pipes.

## Hardware presets (`BASALT_PRESET`)

`BASALT_PRESET=auto` (default) inspects the visible GPU via `nvidia-smi`:

| Preset | Target GPU (`sm_89`) | VRAM | `max-context` | `kv` | `vram-reserve-mib` | `prefill-cpu-share` | `spec` |
|---|---|---:|---:|---|---:|---:|---:|
| `l4-24g` | NVIDIA L4 (Colab / Cloud) | 24 GB | `262144` | `k8v4` | `600` | `0.0` | `8` |
| `rtx4090-24g` | GeForce RTX 4090 | 24 GB | `262144` | `k8v4` | `768` | `0.0` | `8` |
| `rtx4080-16g` | GeForce RTX 4080 / 4060 Ti 16 GB | 16 GB | `262144` | `k8v4` | `600` | `0.0` | `8` |
| `rtx4070-12g` | GeForce RTX 4070 / SUPER | 12 GB | `131072` | `k8v4` | `600` | `0.0` | `8` |
| `l40s-48g` | NVIDIA L40 / L40S | 48 GB | `262144` | `int8` | `1024` | `0.0` | `8` |

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `HOST_GPU_ID` | `0` | Host GPU reserved by `docker-compose.yml` to isolate co-tenant GPUs |
| `BASALT_PRESET` | `auto` | Hardware preset (`auto`, `l4-24g`, `rtx4090-24g`, `rtx4080-16g`, `rtx4070-12g`, `l40s-48g`) |
| `BASALT_BIN` | `/opt/basalt/bin/basalt` | Path to the C++/CUDA Basalt-Ada engine binary |
| `BASALT_PORT` | `18080` | HTTP listen port for Anthropic `/v1/messages` and admin APIs |
| `BASALT_HOST` | `0.0.0.0` | Bind address for `qwen4-gateway serve` |
| `BASALT_MODEL_PATH` | `/models/Qwen4-35B-A3B-Q4_K_M.basalt` | Path to the verified `BASALTMF` v2 pack |
| `BASALT_MODEL_ALIAS` | `Qwen4-35B-A3B` | Model identifier returned by `/v1/models` |
| `BASALT_GPU` | `0` | Container-visible GPU index (`"0"`, `"0,1"`, or `"all"`) |
| `BASALT_MAX_CONTEXT` | `262144` | Elastic KV context length in tokens |
| `BASALT_KV` | preset | KV cache precision (`k8v4`, `int8`, `q4_0`, `fp16`). `BASALT_PARALLEL > 1` requires `int8` |
| `BASALT_PARALLEL` | `1` | Concurrent decoding batch slots (`1..8`; requires `BASALT_KV=int8` when `> 1`) |
| `BASALT_SPEC` | `8` | `DFlash2` speculative verification window (`0` disables drafting) |
| `BASALT_PREFILL_CPU_SHARE` | `0.0` | CPU share for streamed prefill experts |
| `BASALT_VRAM_RESERVE_MIB` | preset | Free VRAM floor reserved for CUDA graphs and buffers |
| `BASALT_CONVERSATION_CACHE_MIB` | `2048` | Host RAM budget for parked conversations |
| `BASALT_CONVERSATION_CACHE_DISK_MIB` | `16384` | Disk cache budget for persistent conversations |
| `BASALT_EXPERT_PROFILE` | `/data/profiles/qwen4exp-40x256.prof` | Hot-expert placement profile (`off` disables) |
| `BASALT_REASONING_EFFORT` | unset | Default reasoning effort (`none`, `low`, `medium`, `high`, `xhigh`) |
| `BASALT_API_KEY` | unset | Bootstrap API key accepted alongside keys in `QWEN4_KEYS_FILE` |
| `BASALT_API_KEY_FILE` | unset | Path to `0600` file containing bootstrap API key |
| `QWEN4_KEYS_FILE` | `/data/keys.json` | Persisted multi-key issuer & token ledger JSON (`0600`) |
| `QWEN4_ADMIN_KEY` | `BASALT_API_KEY` | Admin key protecting `/v1/admin/keys` and `/v1/admin/backends` |
| `QWEN4_POOL_FILE` | `data/colab/pool.json` | Persisted Colab L4 backend pool configuration |
| `QWEN4_POOL_HOST` / `QWEN4_POOL_PORT` | `127.0.0.1` / `18080` | Bind address for `qwen4-gateway pool` |

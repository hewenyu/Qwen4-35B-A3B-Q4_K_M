# Configuration Reference

`qwen4-ctl entrypoint` reads `BASALT_*` environment variables, selects a hardware preset from `PRESET_REGISTRY`, writes `/data/basalt_config.json` (Basalt config schema v2), and launches `basalt serve`.

## Hardware presets (`BASALT_PRESET`)

`BASALT_PRESET=auto` (default) inspects the container's visible GPU via `nvidia-smi`:

| Preset | Target GPU (`sm_89`) | VRAM | `max-context` | `kv` | `vram-reserve-mib` | `prefill-cpu-share` | `spec` | `lazy` | `idle-unload` |
|---|---|---:|---:|---|---:|---:|---:|---|---|
| `l4-24g` | NVIDIA L4 | 24 GB | `262144` | `k8v4` | `600` | `0.0` | `8` | `false` | off |
| `rtx4090-24g` | GeForce RTX 4090 | 24 GB | `262144` | `k8v4` | `700` | `0.0` | `8` | `false` | off |
| `rtx4080-16g` | GeForce RTX 4080 / 4070 Ti SUPER / 4060 Ti 16 GB | 16 GB | `262144` | `k8v4` | `700` | `0.0` | `8` | `true` | `1800s` |
| `rtx4070-12g` | GeForce RTX 4070 / 4070 SUPER | 12 GB | `262144` | `k8v4` | `500` | `0.0` | `8` | `true` | `1800s` |
| `l40s-48g` | NVIDIA L40 / L40S / RTX 6000 Ada | 48 GB | `262144` | `k8v4` | `700` | `0.0` | `8` | `false` | off |

Reference static files for the primary targets live in [`config/basalt_config.l4-24g.json`](../config/basalt_config.l4-24g.json), [`config/basalt_config.rtx4090-24g.json`](../config/basalt_config.rtx4090-24g.json), and [`config/basalt_config.rtx4080-16g.json`](../config/basalt_config.rtx4080-16g.json).

## Environment variables

| Variable | Default | Description |
|---|---|---|
| `HOST_GPU_ID` | `0` | Host GPU index reserved by `docker-compose.yml` (`deploy.resources.reservations.devices`), preventing interference with co-tenant GPUs |
| `BASALT_PRESET` | `auto` | Preset name (`auto`, `l4-24g`, `rtx4090-24g`, `rtx4080-16g`, `rtx4070-12g`, `l40s-48g`) |
| `BASALT_PORT` | `18080` | HTTP listen port for OpenAI, Anthropic, Prometheus `/metrics`, and live Web UI `/` |
| `BASALT_MODEL_PATH` | `/models/Qwen4-35B-A3B-Q4_K_M.basalt` | Path to the `.basalt` v2 model file |
| `BASALT_MODEL_ALIAS` | `Qwen4-35B-A3B` | Model identifier reported by `/v1/models` |
| `BASALT_GPU` | `0` | Container-visible GPU index (`"0"`, `"0,1"`, or `"all"`) |
| `BASALT_GPU_MODE` | unset | Multi-GPU execution mode (`peer` or `split`); required when `BASALT_GPU` names multiple cards |
| `BASALT_MAX_CONTEXT` | `262144` | Default `256K` (`262,144`) elastic KV context capacity in tokens (native ceiling `1048576`) |
| `BASALT_KV` | `k8v4` | KV cache format (`k8v4`, `int8`, `q4_0`, `fp16`). `BASALT_PARALLEL > 1` requires `int8` |
| `BASALT_SPEC` | `8` | Speculative verification window for embedded `DFlash2` drafter (`0` disables drafting) |
| `BASALT_PREFILL_CPU_SHARE` | `0.0` | Fraction of streamed prompt experts computed on CPU (`0.0` streams 100% on GPU over PCIe) |
| `BASALT_VRAM_RESERVE_MIB` | preset | Free VRAM floor reserved for CUDA graphs, LM head, and display compositor |
| `BASALT_RAM_RESERVE_MIB` | `2048` (engine) | Free physical RAM floor maintained by the serving RAM guard |
| `BASALT_CONVERSATION_CACHE_MIB` | `2048` | Host RAM budget in MiB for parked multi-turn conversations |
| `BASALT_CONVERSATION_CACHE_DISK_MIB` | `16384` | Disk budget in MiB under `/data/.cache/basalt` for persistent parked conversations |
| `BASALT_EXPERT_PROFILE` | `/data/profiles/qwen4exp-40x256.prof` | Hot-expert placement file (`off` disables custom profile) |
| `BASALT_EXPERT_PROFILE_SAVE` | `true` | Periodically save learned adaptive expert placement back to `BASALT_EXPERT_PROFILE` |
| `BASALT_VISION` | `dynamic` | Vision/video encoder mode (`dynamic`, `off`, `cpu`, or GPU index) |
| `BASALT_VIDEO_MAX_TOKENS` | `8192` | Token budget across sampled video frames (`64..65536`) |
| `BASALT_PARALLEL` | `1` | Concurrent decoding batch slots (`1..8`; `>1` requires `BASALT_KV=int8`) |
| `BASALT_LAZY` | preset | Start unloaded (`0 MiB` model VRAM) and load on first API request (`true`/`false`) |
| `BASALT_IDLE_UNLOAD` | preset | Unload engine process after N idle seconds (`0` disables) |
| `BASALT_IDLE_SLEEP` | `0` | Linux sleep mode: release VRAM after N idle seconds while keeping RAM experts warm |
| `BASALT_REASONING_EFFORT` | template default | Default reasoning effort (`none`, `low`, `medium`, `high`, `xhigh`, `max`) |
| `BASALT_API_KEY` | unset | Bearer / `x-api-key` secret written to a `0600` file and passed via `--api-key-file` |
| `BASALT_AUTO_DOWNLOAD` | `false` | Build `/models/Qwen4-35B-A3B-Q4_K_M.basalt` automatically on first boot if absent |
| `BASALT_DOWNLOAD_SOURCE` | `auto` | Weight hub selector (`auto`, `huggingface`/`hf`, `modelscope`/`ms`). `auto` probes GeoIP (`CN` vs non-`CN`) and endpoint reachability to select ModelScope in Mainland China or Hugging Face globally |
| `HF_TOKEN` | unset | Optional Hugging Face token for higher rate limits when pulling from Hugging Face |
| `MODELSCOPE_API_TOKEN` | unset | Optional ModelScope bearer token when pulling from ModelScope |
| `BASALT_PACK_URL` | unset | Direct HTTP(S) URL to download a prebuilt `.basalt` pack if absent |
| `BASALT_USE_EXISTING_CONFIG` | `false` | Preserve an existing hand-edited `/data/basalt_config.json` instead of regenerating |

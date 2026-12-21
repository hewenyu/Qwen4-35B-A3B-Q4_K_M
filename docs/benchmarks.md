# Measured Benchmarks (`Qwen4-35B-A3B-Q4_K_M.basalt`)

All figures below are measured on NVIDIA Ada Lovelace (`sm_89`) hardware running the vendored `engine/` (`-DCMAKE_CUDA_ARCHITECTURES=89 -DBASALT_MODELS=qwen4exp`) with the `37.36 GiB` (`40,114,040,782` bytes) `BASALTMF` v2 pack (the cross-card baseline matrix uses upstream `Basalt-Ada` `45fdef3656` with `k8v4`; the L4 kernel-tuning table uses the current vendored `engine/` with `q4_0` and `int8`):

- **Main model + `Q5_1` Engram**: `dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF` (`Qwen4-35B-A3B-Q4_K_M.gguf`, `34.88 GiB`)
- **Vision + Video projector**: `mmproj-Qwen4-35B-A3B-BF16.gguf` (`861.00 MiB` `vision/mmproj` + `10.44 MiB` `vision/text_vocab`)
- **Speculative drafter**: `RadixArk/Qwen4-35B-A3B-Dflash2` (`514.88 MiB` `Q8_0` `dflash2/data`, `--spec 8`, 100% mathematically lossless)
- **Context & KV**: `262,144` (256K) elastic `k8v4` (`INT8` keys + Hadamard `Q4_0` values, `816 B/cell`), `--prefill-cpu-share 0.0`

## Hardware comparison matrix

| Dimension | NVIDIA L4 24 GB (Cloud Server, 72W TDP) | GeForce RTX 4080 16 GB (Desktop, 320W TDP) | GeForce RTX 4060 Ti 16 GB (Cloud Pod, 165W TDP) |
|---|---|---|---|
| Host Environment | Google Colab L4 (`Ubuntu 24.04.4`, Driver `580.82.07`, 12-vCPU Xeon, `52 GiB` RAM, PCIe Gen3 x16) | Windows 11 (`Ryzen 5 5600X` 6C, `32 GiB` DDR4-3200, PCIe Gen4 x16 NVMe) | Lium `gentle-matrix-75` (`Ubuntu 24.04` DinD, Driver `580.178.04`, 11-vCPU AVX2, `31 GiB` RAM, PCIe Gen4 x8) |
| GPU Memory Bandwidth / Power | `300 GB/s` GDDR6 · `67.6 W / 72.0 W` (power-capped) | `716.8 GB/s` GDDR6X · `320 W` | `288.0 GB/s` GDDR6 (128-bit) · `87 W / 165 W` |
| VRAM Expert Residency | **`10,240 / 10,240` (`100.0%`, `18,600 MiB`)** resident in VRAM | **`6,530 / 10,240` (`63.8%`)** in VRAM + `17.36 GiB` pinned RAM | **`6,803 / 10,240` (`66.4%`, `12.07 GiB`)** in VRAM + `16.36 GiB` pinned RAM (`elastic KV` `32K..256K`) |
| Loaded VRAM Footprint | `21,504 MiB / 23,034 MiB` (`1,530 MiB` free) | `15,428 MiB / 16,376 MiB` (`621–701 MiB` free) | `15,247 MiB / 16,380 MiB` (`1,133 MiB` free; `1 MiB` after `/v1/unload`) |
| GPU Expert Hit Rate | **`99.8%`** (`pcie=0.0%`, zero SSD expert spill) | **`96.1%–97.7%`** (zero SSD expert spill) | **`95.0%–97.7%`** (`90.9%` on `29.2K` cold prefill, `pcie=0.0%`) |
| Cold Prefill Throughput | `14.1K`: **`2,846.5 tok/s`** · `53.0K`: **`2,872.8 tok/s`** (72W TDP cap) | `9.3K`: **`5,740–6,667 tok/s`** · `38.4K`: **`7,571–7,719 tok/s`** | `29.2K` (`29,241` tok): **`1,652 tok/s`** avg (**`2,259 tok/s`** peak) |
| Decode Throughput (Short / `~14K`) | **`143.8–160.6 tok/s`** (`acc=77%–100%`, `dl=5.1–5.6`) | **`143.0–205.7 tok/s`** | **`67.4–90.5 tok/s`** (`acc=58%–93%`, `dl=2.8–4.1`) |
| Decode Throughput (`~29K–53K` ctx) | `53.0K` ctx: **`65.2 tok/s`** (`acc=48%`) | `37K–38K` ctx: **`154.0` (cold) – `204.2` (warm) `tok/s`** | `29.2K` ctx: **`63.2 tok/s`** (`acc=65%`, `dl=3.7`) |
| Multi-Turn Prefix Cache Hit | `14,167 / 14,192` (**`99.8%`**, **`0.14s`** prompt read, `0.2s` TTFT) | `9.6K`: **`99.7%`** (`0.1s` TTFT) · `4.1K`: **`99.5%`** (`0.15s` total) | `29,237 / 29,299` (**`99.8%`**, **`0.6s`** prompt read, `0.7s` TTFT, `12.6×` speedup) |
| Multimodal Image + FFmpeg Video | Image (`2,083` tok): **`1,446.4 tok/s`** pp / **`97.3 tok/s`** tg · Video (`8,235` tok, FFmpeg `libavformat.so.60`): **`2,697.4 tok/s`** pp / **`88.8 tok/s`** tg | Image + FFmpeg 8 (`avformat-62.dll`) dynamic GPU Vision active | Image (`93` tok): **`51.8 tok/s`** tg · Video (`214` tok, FFmpeg 6): **`61.7 tok/s`** tg |

> **RTX 4090 (24 GB, 450W, `1,008 GB/s` GDDR6X) scaling note:** RTX 4090 combines the L4's **`10,240 / 10,240` (`100%` VRAM expert residency)** with `3.36×` L4's memory bandwidth and PCIe 4.0 x16, eliminating both PCIe expert transfers at rest and L4's 72W power-cap throttle.

## Detailed NVIDIA L4 24 GB workload breakdown

### Vendored `sm_89` CUDA kernel modes (Colab NVIDIA L4 24 GB)

The vendored `engine/` runs coalesced `hc_up_cp`, `q6k_vhead` 2-bit INT8 Tensor Core proxy for `N=2048`, `Dflash2Head::Listed` for `Q6_K`, a 32-block parallel BF16 router with opt-in `BASALT_ROUTE_TOPK` / `BASALT_ROUTE_MIN_W` on all-resident `ar_on()` paths, and `dense_tc_pair` for `sms >= 58`:

| Mode | KV | Spec / Batch | Round Latency | Measured Speed | Notes |
|---|---|---|---:|---:|---|
| Upstream `45fdef3656` reference | `k8v4` | `--spec 8` (`parallel=1`) | `31.21 ms` | `70–103.8 tok/s` | Full `248K` Q6_K DFlash2 head (`5.11 ms`), uncoalesced `hc_up_cp`, 4-block router |
| Lossless single-stream | `q4_0` | `--spec 8` (`parallel=1`) | `21.34 ms` (-32%) | `119.0–148.8 tok/s` (`139–196 tok/s` warm multi-turn) | `q6k_vhead` (-61%), `Dflash2Head::Listed` (-42%), `qsaf_wide` (-23%), `dense_tc_pair`; `142.6 tok/s` cold HTTP & `139.0 tok/s` at `122.8K` ctx under `BASALT_THINKING_MODE=off` |
| Turbo single-stream (`BASALT_ROUTE_TOPK=5`) | `q4_0` | `--spec 8` (`parallel=1`) | `19.41 ms` (-38%) | `131.1–140.3 tok/s` | Top-5 of 8 routed experts (`ar_on()` all-resident VRAM path) |
| Lossless 4-way batch | `int8` | `--batch 4 --spec 0` | — | `138.9 tok/s` (`34.7/slot`) | 4 concurrent prompts (`1,024` tok in `7.37s`) |
| Lossless 8-way batch | `int8` | `--batch 8 --spec 0` | — | `183.9 tok/s` (`23.0/slot`) | 8 concurrent prompts (`2,048` tok in `11.13s`); 256K 8-way HTTP stress test passed 8/8 (`160.4 tok/s` HTTP+SSE) |
| Turbo 8-way batch (`BASALT_ROUTE_TOPK=5`) | `int8` | `--batch 8 --spec 0` | — | `203.4 tok/s` (`25.4/slot`) | 8 concurrent prompts (`1,788` tok in `8.79s`) |

For live **Claude Code vs `pi` vs `omp`** coding harness benchmarks and 5-dimension capability probes, see [docs/agent-evaluation.md](agent-evaluation.md).

### Single-stream feature & long-context breakdown

| Workload | Endpoint | Prompt Tokens | Generated Tokens | Prefill Speed | Decode Speed | DFlash2 Acceptance (`acc` / `dl`) | TTFT |
|---|---|---:|---:|---:|---:|---|---:|
| Python 3.12 LRU+TTL Code + Tests | `POST /v1/chat/completions` | `65` | `512` | `248.6 tok/s` | **`143.8 tok/s`** | `77%` (`412/538`) · `dl=5.1` | `0.3s` |
| Math Reasoning (`effort="low"`) | `POST /v1/responses` | `48` | `384` | `240.0 tok/s` | **`147.3 tok/s`** | `79%` · `dl=5.2` | `0.2s` |
| Chinese Systems Analysis | `POST /v1/messages` | `66` | `384` | `220.0 tok/s` | **`94.6 tok/s`** | `53%` · `dl=2.7` | `0.3s` |
| Structured JSON Schema (`json_object`) | `POST /v1/chat/completions` | `62` | `53` | `155.0 tok/s` | **`124.3 tok/s`** | `74%` · `dl=3.8` | `0.4s` |
| `14.1K` Cold Needle Recall (`PASS`) | `POST /v1/chat/completions` | `14,140` | `28` | **`2,846.5 tok/s`** | **`160.6 tok/s`** | `100%` (`24/24`) · `dl=5.6` | `5.0s` |
| `14.2K` Cached Multi-Turn (`14,167c`) | `POST /v1/chat/completions` | `14,192` | `2` | `0.14s` cached | `35.8 tok/s` | `40%` · `dl=1.0` | **`0.2s`** |
| `53.0K` Cold Long-Context Summary | `POST /v1/chat/completions` | `52,958` | `116` | **`2,872.8 tok/s`** | **`65.2 tok/s`** | `48%` (`60/125`) · `dl=2.0` | `18.5s` |
| Dynamic GPU Vision (PNG `4-quant` chart) | `POST /v1/chat/completions` | `2,083` | `129` | **`1,446.4 tok/s`** | **`97.3 tok/s`** | `64%` (`86/135`) · `dl=2.9` | `1.5s` |
| Dynamic GPU Video (MP4 `8` frames, FFmpeg) | `POST /v1/chat/completions` | `8,235` | `100` | **`2,697.4 tok/s`** | **`88.8 tok/s`** | `56%` (`64/114`) · `dl=2.6` | `3.2s` |
| 16 GB VRAM Tier Calibration (`6,530` slots) | `POST /v1/chat/completions` | `43–51` | `256` | `158–203 tok/s` | **`119.7–141.7 tok/s`** | `78%–80%` · `dl=4.0–5.3` (`hit: 68.0% -> 94.4%`) | `0.3s` |
| On-Demand VRAM Release | `POST /v1/unload` | — | — | — | **`0 MiB` GPU VRAM** | Instant engine unload, auto-reloads on next request | — |

## `.basalt` v2 section inventory (`37.36 GiB` / `40,114,040,782` bytes)

| Section | Offset (Bytes) | Size (MiB) | Purpose |
|---|---:|---:|---|
| `tokenizer/*` (5 sections) | `2,097,152` | `9.39 MiB` | Chat template, merges, token types, vocabulary |
| `dense` + `dense.index` | `18,874,368` | `772.22 MiB` | Dense attention, GDN, router, and norm weights |
| `experts` + `experts.layout` | `832,569,344` | `18,600.00 MiB` | `10,240` (`40 × 256`) `Q4_K_M` MoE routed experts |
| `gguf` | `20,338,180,096` | `17,104.30 MiB` | `Q5_1` 160M-row Engram (`per_layer_token_embd`), embeddings, `Q6_K` LM head |
| `hc8` | `38,275,121,152` | `346.94 MiB` | 8-bit hyper-connection matrices |
| `vision/mmproj` + `vision/text_vocab` | `38,640,025,600` | `871.44 MiB` | Lossless `BF16` dynamic image & video projector |
| `dflash2/data` | `39,564,869,632` | `514.88 MiB` | `85` `Q8_0`/`BF16`/`F32` `RadixArk/DFlash2` block-diffusion draft tensors |
| `meta` | `40,105,934,848` | `7.73 MiB` | `BASALTMF` v2 JSON metadata, conversions, sampling defaults, SHA-256 index |

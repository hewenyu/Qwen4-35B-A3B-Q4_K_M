# Qwen4-35B-A3B-Q4_K_M (`Basalt-Ada` `sm_89` Single-Layer Docker)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![CUDA 13.5](https://img.shields.io/badge/CUDA-13.5%20%2B%20R580%2B%20Compat-76B900.svg)](Dockerfile)
[![Ada Lovelace sm_89](https://img.shields.io/badge/GPU-Ada%20sm__89%20(RTX%204090%20%7C%204080%20%7C%20L4)-success.svg)](docs/benchmarks.md)
[![OCI Layers: 1](https://img.shields.io/badge/Docker%20RootFS-1%20Single%20Layer-informational.svg)](scripts/verify-single-layer.sh)

面向 **NVIDIA Ada Lovelace (`sm_89`：RTX 4090 / RTX 4080 / RTX 4070 SUPER / RTX 4060 Ti 16GB / NVIDIA L4 / L40S)** 的 `Qwen4-35B-A3B` 生产级 **Docker 单层镜像（`FROM scratch` 1-Layer RootFS，压缩拉取仅 `796.6 MiB` / 解压 `1.52 GiB`）** 开源部署方案。

本项目将 [`KurrynDev13/Basalt-Ada`](https://github.com/KurrynDev13/Basalt-Ada)（仅编译 `CUDA 13.5` + `sm_89` + `qwen4exp` 专属算子）、**R580+ 驱动前向兼容层（`cuda-compat-13-5`）**、**FFmpeg + NVDEC GPU 视频硬解动态库**、实机标定的 **`qwen4exp-40x256.prof` 热专家画像** 以及硬件自适应控制面 `qwen4-ctl` 统一封装进**单一 OCI 文件系统层**，在同一镜像内实现 **RTX 4090 / 4080 工作站** 与 **云端 NVIDIA L4 服务器** 的零改动极速部署。

---

## 核心特性

- **零重型预装镜像 · 真单层交付（`ubuntu:24.04` &rarr; `FROM scratch` `RootFS.Layers == 1`）**：彻底告别动辄 `4.8 GiB` 的 `nvidia/cuda:*-devel` / `*-runtime` 预装镜像；直接从纯净 `ubuntu:24.04`（`~29 MiB`）出发，复刻 NVIDIA 官方 `cuda-keyring` 源配置、`ld.so.conf.d` 与容器运行时 `ENV` 规范，编译期仅按需安装 `cuda-minimal-build-13-5` + `libcublas-dev-13-5`，运行层仅保留 `cuda-cudart-13-5` + `libcublas-13-5` + `cuda-compat-13-5` 与 FFmpeg 动态库，剥离全部构建工具链、APT 源与文档缓存后以 `FROM scratch` 收敛为**唯一一层超轻量可运行镜像**（由 [`scripts/verify-single-layer.sh`](scripts/verify-single-layer.sh) 机械校验）。
- **完整三合一 `.basalt` v2 模型包 + 国内外地区自动双源下载（`BASALT_AUTO_DOWNLOAD=true`）**：
  - **自动地区分流（`BASALT_DOWNLOAD_SOURCE=auto`）**：启动时并发探测 GeoIP 国家代码与网络连通性，**中国大陆环境自动走魔搭社区（ModelScope）满速拉取**，**海外及全球环境自动走 Hugging Face Xet 高速拉取**（亦可通过 `BASALT_DOWNLOAD_SOURCE=modelscope` 或 `huggingface` 手动指定，零额外 SDK 体积膨胀）
  - **主模型 + Engram 表**：海外 [`dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF`](https://huggingface.co/dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF) / 国内魔搭 [`zonqio/Qwen4-35B-A3B-Uncen-GGUF`](https://modelscope.cn/models/zonqio/Qwen4-35B-A3B-Uncen-GGUF)（`Qwen4-35B-A3B-Q4_K_M.gguf`）
  - **动态 GPU 视觉 + 视频投影器**：`mmproj-Qwen4-35B-A3B-BF16.gguf` / `mmproj-Qwen4-35B-A3B-f16.gguf`（配合镜像内置 FFmpeg 6，裸机与云端 DinD 容器均开箱支持图像与 MP4 视频理解）
  - **100% 数学无损块扩散草稿头**：[`RadixArk/Qwen4-35B-A3B-Dflash2`](https://huggingface.co/RadixArk/Qwen4-35B-A3B-Dflash2)（魔搭同名同步 `RadixArk/Qwen4-35B-A3B-Dflash2`，`514.9 MiB` `Q8_0` `dflash2/data`，`--spec 8` 8 步并行验证）
- **硬件自动识别与调优预设（`BASALT_PRESET=auto`）**：启动时通过 `nvidia-smi` 与 `/proc/meminfo` 自动匹配 `l4-24g`、`rtx4090-24g`、`rtx4080-16g`、`rtx4070-12g`、`l40s-48g` 参数预设：
  - `--kv k8v4`（`INT8` Key + Hadamard `Q4_0` Value，`816 B/cell`，支持 `256K` 弹性上下文）
  - `--prefill-cpu-share 0.0`（绕开宿主机 CPU/内存带宽瓶颈，流式 Prefill 专家全走 GPU PCIe 流水线）
  - `--conversation-cache-mib 2048 --conversation-cache-disk-mib 16384`（`2 GiB` 内存 + `16 GiB` NVMe 跨进程重启会话秒恢复）
  - 内置实机标定 [`profiles/qwen4exp-40x256.prof`](profiles/qwen4exp-40x256.prof) 热专家画像并支持周期持久化更新
- **严格的同机多卡隔离**：[`docker-compose.yml`](docker-compose.yml) 默认通过 `HOST_GPU_ID=0` 与 `BASALT_GPU=0` 仅绑定指定目标显卡，绝不抢占同机其他项目正在使用的 GPU。
- **双协议 + 实时监控面板**：原生同时提供 OpenAI（`/v1/chat/completions`、`/v1/responses`）、Anthropic（`/v1/messages`，可直接对接 Claude Code）、Prometheus `/metrics` 与实时 Web 监控面板（`http://<host>:18080/`）。

---

## 实测性能（NVIDIA L4 24GB vs RTX 4080 16GB vs RTX 4060 Ti 16GB）

完整分项数据与 `.basalt` 15 段二进制布局见 [docs/benchmarks.md](docs/benchmarks.md)。

| 指标维度 | Google Colab **NVIDIA L4 24 GB** (`72W` TDP, R580 `580.82.07`) | **RTX 4080 16 GB** (`320W` TDP, Ryzen 5 5600X + 32G DDR4) | Lium **RTX 4060 Ti 16 GB** (`165W` TDP, R580 `580.178.04` + 31G RAM) |
|---|---|---|---|
| 显存专家常驻数 | **`10,240 / 10,240` (`100.0%`, `18,600 MiB`) 全部常驻显存** | **`6,530 / 10,240` (`63.8%`)** 常驻显存 + `17.36 GiB` 锁页内存 | **`6,803 / 10,240` (`66.4%`, `12.07 GiB`)** 常驻显存 + `16.36 GiB` 锁页内存 |
| 加载后显存占用 | `21,504 MiB / 23,034 MiB`（余量 `1,530 MiB`） | `15,428 MiB / 16,376 MiB`（余量 `621–701 MiB`） | `15,247 MiB / 16,380 MiB`（余量 `1,133 MiB`，卸载后 `1 MiB`） |
| 冷 Prefill 吞吐 | `14.1K`: **`2,846.5 tok/s`** · `53.0K`: **`2,872.8 tok/s`** | `9.3K`: **`5,740–6,667 tok/s`** · `38.4K`: **`7,571–7,719 tok/s`** | `29.2K`: **`1,652 tok/s`** 均值（峰值 **`2,259 tok/s`**） |
| Decode 生成速度 | 代码/推理/14K: **`143.8–160.6 tok/s`**（`acc=77%–100%`, `dl=5.1–5.6`） | 短/9K: **`143.0–205.7 tok/s`** · 37K–38K: **`154.0–204.2 tok/s`** | 代码/推理: **`67.4–90.5 tok/s`** · `29.2K`: **`63.2 tok/s`** |
| 长上下文 GPU 专家命中率 | `53.0K` 上下文：**`99.8%`**（`pcie=0.0%`） | `37K–38K` 上下文：**`96.1%–97.7%`** | 常态 **`95.0%–97.7%`** · `29.2K` 冷预填 **`90.9%`**（`pcie=0.0%`） |
| 多轮缓存命中（Prefix / SSD） | `14.2K` 追问命中 **`99.8%`**（**`0.14s`** 读完，`0.2s` 首字） | `9.6K` 命中 **`99.7%`**（`0.1s` 首字） | `29.3K` 追问命中 **`99.8%`**（**`0.6s`** 读完，`0.7s` 首字，提速 `12.6×`） |
| 多模态（图片 + FFmpeg 视频） | PNG **`97.3 tok/s`** tg；MP4 **`88.8 tok/s`** tg | 图片 + FFmpeg 视频动态 GPU 视觉全通 | PNG **`51.8 tok/s`** tg；MP4 **`61.7 tok/s`** tg |

> **RTX 4090 (24 GB, 450W, `1,008 GB/s`) 部署收益**：同时拥有 L4 `24 GB` 的 **`10,240 / 10,240` (`100%`) 全专家显存常驻** 与 `3.36×` 于 L4 的显存带宽 + PCIe 4.0 x16 吞吐。

---

## 快速开始

### 1. 构建并校验单层 Docker 镜像

```sh
git clone https://github.com/hewenyu/Qwen4-35B-A3B-Q4_K_M.git
cd Qwen4-35B-A3B-Q4_K_M

# 编译 CUDA 13.5 sm_89 (qwen4exp) 并收敛为 1 层镜像
make build

# 校验 RootFS 层数 == 1、FFmpeg 动态库、cuda-compat-13-5 及热专家画像
make verify-image
```

### 2. 准备或自动构建 `Qwen4-35B-A3B-Q4_K_M.basalt`（`37.36 GiB`）

- **方式 A（已有 `.basalt` 文件）**：将 `Qwen4-35B-A3B-Q4_K_M.basalt` 放入 `./models/`（或在 `.env` 中指定 `MODELS_DIR`）。
- **方式 B（容器内一键下载并封装 `Q4_K_M` + `mmproj-BF16` + `DFlash2`）**：
  ```sh
  make pack
  ```
  *(注：首次转换需约 `80 GiB` 临时磁盘空间，封装校验完成后会自动清理中间 `.gguf` 分片，最终仅占 `37.36 GiB`。详情见 [docs/cookbook/build-basalt-pack.md](docs/cookbook/build-basalt-pack.md)。)*
- **方式 C（可选离线全内置单层镜像 `all-in-one`）**：若希望把 `37.36 GiB` 模型包也一并打进同一个单层镜像以便内网多机分发：
  ```sh
  make build-all-in-one
  ```

### 3. 启动服务（严格绑定单卡，不干扰其他项目 GPU）

```sh
cp .env.example .env
# 如宿主机有多张 GPU，先用 nvidia-smi 确认空闲卡号并在 .env 中设置 HOST_GPU_ID=0（或目标卡号）
make up
make logs
```

也可直接使用单条 `docker run` 命令在任意 **RTX 4090 / 4080 / 4060 Ti 16GB / NVIDIA L4** 机器启动（加上 `-e BASALT_AUTO_DOWNLOAD=true` 即可按所在地区自动从魔搭或 Hugging Face 下载并打包）：

```sh
docker run -d --name qwen4-basalt \
  --gpus '"device=0"' \
  --ipc=host \
  --ulimit memlock=-1:-1 \
  -p 18080:18080 \
  -v "$PWD/models:/models" \
  -v "$PWD/data:/data" \
  -e BASALT_PRESET=auto \
  -e BASALT_AUTO_DOWNLOAD=true \
  ghcr.io/hewenyu/qwen4-35b-a3b-q4_k_m:sm89
```

### 4. 接口自检与显存按需释放

```sh
# 自动验证 /health、/v1/models、OpenAI /v1/chat/completions 与 Anthropic /v1/messages
make smoke-test

# 桌面/共享机器按需一键卸载模型显存（释放回 0 模型显存，下次请求自动加载）
make unload
```

---

## API 调用示例

### OpenAI Chat / 多模态图片与视频（`/v1/chat/completions` & `/v1/responses`）

```sh
curl http://127.0.0.1:18080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "Qwen4-35B-A3B",
    "messages": [{"role": "user", "content": "用 Python 写一个高性能异步令牌桶限流器"}],
    "reasoning_effort": "medium",
    "max_tokens": 1024
  }'
```

### Anthropic Messages / Claude Code 接入（`/v1/messages`）

```sh
export ANTHROPIC_BASE_URL="http://127.0.0.1:18080"
export ANTHROPIC_API_KEY="local"
export ANTHROPIC_MODEL="Qwen4-35B-A3B"
```

---

## 文档导航与工程治理

- **系统架构与三层存储流**：[docs/architecture.md](docs/architecture.md)
- **环境变量与硬件预设字典**：[docs/configuration.md](docs/configuration.md)
- **Colab L4 & RTX 4080 实测基准报告**：[docs/benchmarks.md](docs/benchmarks.md)
- **RTX 4090 / 4080 / L4 部署手册**：[docs/cookbook/deploy-rtx4090-and-l4.md](docs/cookbook/deploy-rtx4090-and-l4.md)
- **Google Colab L4 + Cloudflare Tunnel + API Key 一键常驻脚本**：[docs/cookbook/deploy-colab-l4-tunnel.md](docs/cookbook/deploy-colab-l4-tunnel.md)（[`scripts/colab-l4-service.sh`](scripts/colab-l4-service.sh)）
- **`.basalt` 模型包封装与离线镜像指南**：[docs/cookbook/build-basalt-pack.md](docs/cookbook/build-basalt-pack.md)
- **架构决策记录（Agent Notes）**：[.agents/notes/README.md](.agents/notes/README.md)
- **贡献指南**：[CONTRIBUTING.md](CONTRIBUTING.md)

本地开发与治理门禁检查：

```sh
make check
```

## 致谢与许可

- 代码仓库采用 [MIT License](LICENSE)。
- 推理引擎基于 [KurrynDev13/Basalt-Ada](https://github.com/KurrynDev13/Basalt-Ada) 与上游 [jesdga95/basalt](https://github.com/jesdga95/basalt)（MIT）。
- 量化权重与草稿模型归属各自许可：[dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF](https://huggingface.co/dealignai/Qwen4-35B-A3B-UNCENSORED-GGUF)、[RadixArk/Qwen4-35B-A3B-Dflash2](https://huggingface.co/RadixArk/Qwen4-35B-A3B-Dflash2)（Apache-2.0）与 [Qwen/Qwen4-35B-A3B](https://huggingface.co/Qwen/Qwen4-35B-A3B)。

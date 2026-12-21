# Qwen4-35B-A3B-Q4_K_M (Zero-Python C++20 Anthropic Upstream for Colab L4)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20 Zero Python](https://img.shields.io/badge/Runtime-Pure%20C%2B%2B20%20Zero--Python-00599C.svg)](CMakeLists.txt)
[![CUDA 13.5](https://img.shields.io/badge/CUDA-13.5%20%2B%20R580%2B%20Compat-76B900.svg)](Dockerfile)
[![Ada Lovelace sm_89](https://img.shields.io/badge/GPU-Ada%20sm__89%20(L4%20%7C%20RTX%204090%20%7C%204080)-success.svg)](docs/benchmarks.md)
[![OCI Layers: 1](https://img.shields.io/badge/Docker%20RootFS-1%20Single%20Layer-informational.svg)](scripts/verify-single-layer.sh)

面向 **Google Colab NVIDIA L4 (`sm_89`, 24 GB)** 与 Ada GPU 的 **纯 C++20 / CUDA 全源码自包含、零 Python 运行时** `Qwen4-35B-A3B` 上游推理节点，可直接作为你上层调度网关的 Anthropic 上游后端：

- **全栈纯 C++20 / CUDA（零 Python、零外部三方库）**：本仓库完整包含底层 C++/CUDA 引擎源码（`engine/`，`Basalt-Ada` `sm_89` + `qwen4exp` + `DFlash2`）与上层 C++20 服务端源码（`cpp/`，`qwen4-gateway`，仅依赖标准库与 `pthread`），通过 POSIX 管道直连 `bin/basalt --serve`，内置 `BASALTMF` v2 校验器与原生 Qwen4 BPE 编解码器。
- **完整 Anthropic Messages API**：原生实现 `POST /v1/messages`（流式 SSE 与非流式、`thinking` 思考块、`tool_use`/`tool_result`/`tool_choice`、`stop_sequences`）、`POST /v1/messages/count_tokens`、`GET /v1/models`、`/health` 与 `/v1/status`。
- **单 API Key 鉴权 + Cloudflare Tunnel 常驻保活**：单实例只需配置一把上游 API Key（`x-api-key` / `Authorization: Bearer`，SHA-256 常量时间校验），配合 [scripts/colab-l4-service.sh](scripts/colab-l4-service.sh) 提供 Cloudflare Tunnel 公网透传与 12 秒快抢 / 60 秒保活 Watchdog。

---

## 实测性能（Colab NVIDIA L4 24 GB）

完整基准见 [docs/benchmarks.md](docs/benchmarks.md)。

| 指标维度 | Google Colab **NVIDIA L4 24 GB** (`72W` TDP, `sm_89`) |
|---|---|
| 显存专家常驻 | **`10,240 / 10,240` (`100.0%`, `18.2 GiB`) 全部常驻显存** |
| 默认上下文窗口 | **`262,144` tokens (256K)**（最高支持 `1M`） |
| 冷 Prefill 吞吐 | `9.8K`: **`2,377 tok/s`** · `53.0K`: **`2,872 tok/s`** |
| Decode 生成速度 | **`70–160 tok/s`**（`DFlash2` `--spec 8` 数学无损） |
| 单卡并发能力 | 默认 `1` 路（`k8v4`），最高支持 `8` 路并发（`--parallel 2..8 --kv int8`） |

---

## 快速开始

### 1. 编译纯 C++20 `qwen4-gateway` 并跑全套测试

```sh
make check
```

### 2. 一键在 Google Colab L4 拉起上游节点 + Cloudflare Tunnel + Watchdog

```sh
# 一次性拉起 Colab L4 + 编译 qwen4-gateway + Drive 恢复权重 + 开启 CF Tunnel
make colab-up

# 开启常驻守护（在线时每 60s 心跳保活，被 Colab 回收时每 12s 自动重抢并重建）
make colab-watchdog

# 如需开启单卡多并发（例如 4 路并发）
bash scripts/colab-l4-service.sh up --parallel 4 --kv int8
```

将输出的 `https://<subdomain>.trycloudflare.com` 与 `data/colab/node_api_key.txt` 中的 API Key 填入你的上层网关或客户端即可调用：

```sh
curl -sS "https://<tunnel>.trycloudflare.com/v1/messages" \
  -H "Content-Type: application/json" \
  -H "anthropic-version: 2023-06-01" \
  -H "x-api-key: <NODE_API_KEY>" \
  -d '{
    "model": "Qwen4-35B-A3B",
    "max_tokens": 1024,
    "thinking": {"type": "enabled", "budget_tokens": 2048},
    "stream": true,
    "messages": [{"role": "user", "content": "用 C++20 写一个无锁环形队列"}]
  }'
```

---

## 单层零 Python Docker 镜像

```sh
make build
make verify-image
make up
```

`scripts/verify-single-layer.sh` 机械校验：`RootFS.Layers == 1`、存在 `/opt/basalt/bin/basalt` 与 `/opt/basalt/bin/qwen4-gateway`、且镜像内无任何 Python 运行时。

---

## 文档导航

- **系统架构（纯 C++20 零依赖上游节点）**：[docs/architecture.md](docs/architecture.md)
- **环境变量与硬件预设字典**：[docs/configuration.md](docs/configuration.md)
- **Colab L4 实测性能基准**：[docs/benchmarks.md](docs/benchmarks.md)
- **Colab L4 + CF Tunnel + Watchdog 手册**：[docs/cookbook/deploy-colab-l4-tunnel.md](docs/cookbook/deploy-colab-l4-tunnel.md)
- **RTX 4090 / 4080 / L4 部署手册**：[docs/cookbook/deploy-rtx4090-and-l4.md](docs/cookbook/deploy-rtx4090-and-l4.md)
- **`.basalt` 模型包说明**：[docs/cookbook/build-basalt-pack.md](docs/cookbook/build-basalt-pack.md)
- **架构决策记录（Agent Notes）**：[.agents/notes/README.md](.agents/notes/README.md)

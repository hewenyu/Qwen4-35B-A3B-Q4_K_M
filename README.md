# Qwen4-35B-A3B-Q4_K_M (Zero-Python C++20 Anthropic Gateway + Multi-Colab L4 Pool)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20 Zero Python](https://img.shields.io/badge/Runtime-Pure%20C%2B%2B20%20Zero--Python-00599C.svg)](CMakeLists.txt)
[![CUDA 13.5](https://img.shields.io/badge/CUDA-13.5%20%2B%20R580%2B%20Compat-76B900.svg)](Dockerfile)
[![Ada Lovelace sm_89](https://img.shields.io/badge/GPU-Ada%20sm__89%20(L4%20%7C%20RTX%204090%20%7C%204080)-success.svg)](docs/benchmarks.md)
[![OCI Layers: 1](https://img.shields.io/badge/Docker%20RootFS-1%20Single%20Layer-informational.svg)](scripts/verify-single-layer.sh)

面向 **Google Colab NVIDIA L4 (`sm_89`, 24 GB)** 与 Ada 工作站的 **纯 C++20 零 Python 运行时** `Qwen4-35B-A3B` 推理服务：

- **全栈纯 C++20 / CUDA 全源码自包含（零 Python）**：本仓库完整包含底层推理引擎 C++/CUDA 源码（`engine/`，`Basalt-Ada` `sm_89` + `qwen4exp` + `DFlash2`）与上层 C++20 网关源码（`cpp/`，`qwen4-gateway`），编译 Docker 镜像或 Colab 节点无需任何外部 `git clone` 或 Python 运行时；单二进制 `qwen4-gateway` 通过 POSIX 管道直连 `bin/basalt --serve`，内置 `BASALTMF` v2 校验器与 GPT-2 字节级 BPE 增量 UTF-8 解码器。
- **原生完整 Anthropic Messages API（直连 Claude Code）**：支持 `POST /v1/messages`（流式 SSE 与非流式）、`thinking` 思考块（`budget_tokens` / `effort`）、`tool_use` / `tool_result` 与 `tool_choice` 强制工具调用、`stop_sequences`、`POST /v1/messages/count_tokens` 与 `GET /v1/models`。
- **多 Key 签发与 Token 账本**：内置 CSPRNG Key 签发器（`sk-ant-qwen4-...`）、SHA-256 常量时间鉴权（`x-api-key` / `Authorization: Bearer`）、单 Key Token 预算上限、实时统计 `input_tokens` / `cache_read_input_tokens` / `output_tokens` 与随时吊销。
- **多台 Colab L4 池化聚吞吐 + Cloudflare Tunnel**：支持同时拉起多台 Google Colab L4，通过 `qwen4-gateway pool` 聚合为单一 Anthropic 入口；支持 **Prefix KV 缓存亲和路由** + **最小并发负载均衡** + **故障自动切换**，把单机 `143–160 tok/s` 线性扩展到多卡总吞吐。

---

## 实测单卡性能（Colab NVIDIA L4 24 GB）

完整基准见 [docs/benchmarks.md](docs/benchmarks.md)。

| 指标维度 | Google Colab **NVIDIA L4 24 GB** (`72W` TDP, `sm_89`) |
|---|---|
| 显存专家常驻 | **`10,240 / 10,240` (`100.0%`, `18,600 MiB`) 全部常驻显存** |
| 冷 Prefill 吞吐 | `14.1K`: **`2,846.5 tok/s`** · `53.0K`: **`2,872.8 tok/s`** |
| Decode 生成速度 | **`143.8–160.6 tok/s`**（`DFlash2` `--spec 8` 数学无损） |
| 多轮缓存命中 | `14.2K` 追问命中 **`99.8%`**（`0.2s` 首字） |
| 并发扩容方式 | 单机 `--parallel 2..8`（配 `--kv int8`）+ 多台 Colab L4 池化路由 |

---

## 快速开始

### 1. 编译纯 C++20 `qwen4-gateway` 并跑全套测试

```sh
make test
```

产物位于 `build/qwen4-gateway`（零第三方 Python/Node 依赖，仅链接 `libcurl` 与 `pthread`）。

### 2. 一键在 Google Colab L4 拉起纯 C++ 服务 + Cloudflare Tunnel

```sh
# 单台 Colab L4（默认 L4 24GB + 256K 上下文 + CF Tunnel + Anthropic API）
make colab-up

# 或一次拉起多台 Colab L4 节点（默认 2 台：qwen4-l4-1、qwen4-l4-2）并自动写入池配置
make colab-pool-up
```

*(也可指定并发槽位，例如 `bash scripts/colab-l4-service.sh up --session qwen4-l4-1 --parallel 4 --kv int8`。详细流程见 [docs/cookbook/deploy-colab-l4-tunnel.md](docs/cookbook/deploy-colab-l4-tunnel.md)。)*

### 3. 签发自己的 Anthropic API Key 并启动多卡池化网关

```sh
# 签发新 Key（支持指定标签和可选 token 预算上限）
./build/qwen4-gateway key create --label claude-code --keys-file data/colab/keys.json

# 启动本地 C++20 多 Colab L4 聚合网关（自动健康探测 + KV 亲和路由 + 故障切换 + Token 记账）
make colab-pool-start
```

### 4. Claude Code / Anthropic SDK 直接调用

```sh
export ANTHROPIC_BASE_URL="http://127.0.0.1:18080"   # 或直接填单节点的 https://<tunnel>.trycloudflare.com
export ANTHROPIC_API_KEY="sk-ant-qwen4-..."
export ANTHROPIC_MODEL="Qwen4-35B-A3B"

curl -sS "${ANTHROPIC_BASE_URL}/v1/messages" \
  -H "Content-Type: application/json" \
  -H "anthropic-version: 2023-06-01" \
  -H "x-api-key: ${ANTHROPIC_API_KEY}" \
  -d '{
    "model": "Qwen4-35B-A3B",
    "max_tokens": 1024,
    "thinking": {"type": "enabled", "budget_tokens": 2048},
    "stream": true,
    "messages": [{"role": "user", "content": "用 C++20 写一个无锁环形队列"}]
  }'
```

查看 Key 用量账本与各 Colab 节点健康状态：

```sh
make colab-key-list
make colab-status
```

---

## 单层零 Python Docker 镜像

```sh
make build
make verify-image
make up
```

`scripts/verify-single-layer.sh` 强制校验：`RootFS.Layers == 1`、存在 `/opt/basalt/bin/basalt` 与 `/opt/basalt/bin/qwen4-gateway`、且镜像内**不存在任何 Python 运行时**。

---

## 文档导航

- **系统架构（纯 C++20 直连 IPC 与多卡池化）**：[docs/architecture.md](docs/architecture.md)
- **环境变量与硬件预设字典**：[docs/configuration.md](docs/configuration.md)
- **Colab L4 实测性能基准**：[docs/benchmarks.md](docs/benchmarks.md)
- **Colab L4 + CF Tunnel + 多节点池化手册**：[docs/cookbook/deploy-colab-l4-tunnel.md](docs/cookbook/deploy-colab-l4-tunnel.md)
- **RTX 4090 / 4080 / L4 部署手册**：[docs/cookbook/deploy-rtx4090-and-l4.md](docs/cookbook/deploy-rtx4090-and-l4.md)
- **`.basalt` 模型包说明**：[docs/cookbook/build-basalt-pack.md](docs/cookbook/build-basalt-pack.md)
- **架构决策记录（Agent Notes）**：[.agents/notes/README.md](.agents/notes/README.md)

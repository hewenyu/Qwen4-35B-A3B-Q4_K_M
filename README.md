# Qwen4-35B-A3B-Q4_K_M (Zero-Python C++20 Anthropic Upstream for Colab L4)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20 Zero Python](https://img.shields.io/badge/Runtime-Pure%20C%2B%2B20%20Zero--Python-00599C.svg)](CMakeLists.txt)
[![CUDA 13.x](https://img.shields.io/badge/CUDA-13.5%20Linux%20%7C%2013.0%20Windows-76B900.svg)](Dockerfile)
[![Ada Lovelace sm_89](https://img.shields.io/badge/GPU-Ada%20sm__89%20(L4%20%7C%20RTX%204090%20%7C%204080)-success.svg)](docs/benchmarks.md)
[![OCI Layers: 1](https://img.shields.io/badge/Docker%20RootFS-1%20Single%20Layer-informational.svg)](scripts/verify-single-layer.sh)

面向 **Google Colab NVIDIA L4 (`sm_89`, 24 GB)** 与 Ada GPU 的 **纯 C++20 / CUDA 全源码自包含、零 Python 运行时** `Qwen4-35B-A3B` 上游推理节点，可直接作为你上层调度网关的 Anthropic 上游后端：

- **全栈纯 C++20 / CUDA（零 Python、零外部三方库）**：仓库包含底层 C++/CUDA 引擎源码（`engine/`，`Basalt-Ada` `sm_89` + `qwen4exp` + `DFlash2`）与上层 C++20 服务端源码（`cpp/`，`qwen4-gateway`，Linux 仅链接系统库与 `pthread`，Windows 仅链接系统内置 `WinSock2`/`WinHTTP`/`BCrypt`/`Shell32`），通过系统管道直连 `basalt --serve`，内置 `BASALTMF` v2 校验器与原生 Qwen4 BPE 编解码器。
- **双协议原生支持（Anthropic Messages + OpenAI Responses）+ 满血图文视频理解 + 可控思考开关**：原生实现 `POST /v1/messages`（适配 Claude Code / `pi`）与 `POST /v1/responses`（适配 OpenAI Codex CLI，支持流式 SSE、`function_call` 与自由格式 `custom_tool_call`/`apply_patch`）、`POST /v1/messages/count_tokens`、`GET /v1/models`、`/health` 与 `/v1/status`。原生支持满血图像与 10 分钟级长视频理解（Anthropic `image`/`video`/`video_url` 与 Responses `input_image`/`input_video`/`video_url`/`input_file` Base64 & `data:` URL，含 `tool_result` 读图），直调引擎内置 GPU `ENC` / NVDEC `ENCV` + `GENI`/`BGENI` 并内置 `256 MiB` SHA-256 媒体向量缓存（单条上限 `160 MiB`）。默认 `BASALT_THINKING_MODE=off`（可配置 `off|auto|on`）。
- **单 API Key 鉴权 + Cloudflare Tunnel 常驻保活**：单实例只需配置一把上游 API Key（`x-api-key` / `Authorization: Bearer`，SHA-256 常量时间校验），配合 [scripts/colab-l4-service.sh](scripts/colab-l4-service.sh) 提供 Cloudflare Tunnel 公网透传与 12 秒快抢 / 60 秒保活 Watchdog。

---

## 实测性能（Colab NVIDIA L4 24 GB）

完整基准见 [docs/benchmarks.md](docs/benchmarks.md)。

| 指标维度 | Google Colab NVIDIA L4 24 GB (`72W` TDP, `sm_89`) |
|---|---|
| 显存专家常驻 | `10,240 / 10,240` (`100.0%`, `18.2 GiB`) 全部常驻显存 |
| 默认上下文窗口 | `262,144` tokens (256K，最高支持 `1M`) |
| 单流 100% 无损生成 | `119–148.8 tok/s` 冷启动 · **`139–196 tok/s`** 多轮缓存命中（`123K` 长上下文实测 `139.0 tok/s`，`q4_0` + `DFlash2` `--spec 8`，详见 [docs/benchmarks.md](docs/benchmarks.md)） |
| 单流 Turbo (`BASALT_ROUTE_TOPK=5`) | `131–140.3 tok/s` |
| 8 路并发聚合吞吐 | `183.9 tok/s`（100% 无损，HTTP+SSE `160.4 tok/s`） · `203.4 tok/s`（`BASALT_ROUTE_TOPK=5`，`--parallel 8 --kv int8`） |

---

## 推荐 Agent Harness 与能力评测

完整四方 Harness 对比与五维能力边界报告见 **[docs/agent-evaluation.md](docs/agent-evaluation.md)**，接入配置手册见 **[Claude Code & `pi` 指南](docs/cookbook/claude-code-and-pi-harness.md)** 与 **[OpenAI Codex CLI 指南](docs/cookbook/codex-harness.md)**：

| Harness | 推荐定位 | 协议 | 实测表现（Colab L4 `thinking=off` / `low`） |
|---|---|---|---|
| **[Claude Code](https://docs.anthropic.com/en/docs/claude-code/overview)** | **行业标杆主力（军师主控 + Qwen4 执行子代理）** | `/v1/messages` | 5 文件 C++20 KV/WAL 与 7,001 行 20 文件仓库均 `0` 工具错误 100% 通过；配合军师 Todo 拆解，异步 DAG 实测 `18/18` 全过 |
| **[OpenAI Codex CLI](https://github.com/openai/codex)** (`0.179.0`) | **行业标杆主力（军师主控 + `qwen4_executor` 子代理）** | `/v1/responses` | 同题异步 DAG 实测 **`83.16s` 全场最快**、前缀缓存命中 `93.1%`、`apply_patch` 补丁零错误、**`12/12`（含全部隐藏对抗测试）100% 通过** |
| **[`pi`](https://github.com/badlogic/pi-mono/tree/main/packages/coding-agent)** (`@mariozechner/pi-coding-agent`) | **推荐轻量极速执行器** | `/v1/messages` | 极低系统提示词开销，暖态 `192–196 tok/s`（前缀命中 `99.8%`）；配合军师方案 `102.55s`、`0` 工具错误、`19/19` 全过 |
| **[`omp`](https://omp.sh/)** (`19.8.6`) | 不推荐 | `/v1/messages` | `--thinking low` 易陷入过度思考超时，`--thinking off` 出现多次 `edit` 匹配失败与异步缺陷 |

> **统一推荐架构（Claude Code & Codex 通用）**：在前置聚合网关用**同一把 API Key** 暴露两个模型——**主会话固定 `GLM-5.3`**（负责规划、架构拆解、TodoList 与最终 Review），将专用执行子代理 **`qwen4-executor` / `qwen4_executor`** 路由到 `Qwen4-35B-A3B`（默认 `BASALT_THINKING_MODE=off`）。单条 Todo 控制在 `200–600` 行 / `2–5` 文件 + 明确测试命令，可稳定串联完成 **`2,000–3,000+` 行**工程任务；连续 2 轮同一测试未过时立刻交回主会话诊断。完整配置见 [docs/cookbook/claude-code-and-pi-harness.md](docs/cookbook/claude-code-and-pi-harness.md) 与 [docs/cookbook/codex-harness.md](docs/cookbook/codex-harness.md)。

---

## Windows 台式机（RTX 4060 Ti 16GB / Ada 40 系）单文件一键运行

GitHub Actions 工作流 [.github/workflows/release-windows.yml](.github/workflows/release-windows.yml) 以 `-DQWEN4_EMBED_ENGINE=ON` 将 C++20 网关/WebUI 与完整 C++/CUDA `Basalt-Ada` 引擎编译为**单一入口可执行文件 `qwen4-gateway.exe`**（无多余 `.exe` 或 `.bat`，包内仅含 `qwen4-gateway.exe`、CUDA 13.0 运行时 DLL 与热点专家配置 `qwen4exp-40x256.prof`）：

1. 下载并解压 Windows Release 压缩包，直接双击 **`qwen4-gateway.exe`**（自动打开 `http://127.0.0.1:18080` 控制面板；内部通过 `--basalt-worker` 隔离拉起自身内置引擎，确保卸载显存彻底归零）。
2. 在 WebUI 的魔搭 (ModelScope) / 国内镜像面板输入仓库或 HTTPS 地址即可断点续传下载模型并查看实时进度。
3. 选择预设 `auto`（自动匹配 `rtx4060ti-16g`），点击启动服务即可接入 Claude Code / Codex / `pi`；无头公网部署请使用 `qwen4-gateway.exe serve`（默认关闭 WebUI 控制接口）。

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

`scripts/verify-single-layer.sh` 机械校验：`RootFS.Layers == 1`、`/opt/basalt/bin` 内**有且仅有单一内嵌引擎二进制 `/opt/basalt/bin/qwen4-gateway`**、且镜像内无任何 Python 运行时。

---

## 文档导航

- **系统架构（纯 C++20 零依赖上游节点）**：[docs/architecture.md](docs/architecture.md)
- **环境变量与硬件预设字典**：[docs/configuration.md](docs/configuration.md)
- **Colab L4 实测性能基准**：[docs/benchmarks.md](docs/benchmarks.md)
- **Agent Harness 评测与能力边界报告（Claude Code / Codex / `pi` / `omp`）**：[docs/agent-evaluation.md](docs/agent-evaluation.md)
- **Claude Code（军师+执行层）与 `pi` 接入指南**：[docs/cookbook/claude-code-and-pi-harness.md](docs/cookbook/claude-code-and-pi-harness.md)
- **OpenAI Codex CLI（`/v1/responses` 军师+执行层）接入指南**：[docs/cookbook/codex-harness.md](docs/cookbook/codex-harness.md)
- **Colab L4 + CF Tunnel + Watchdog 手册**：[docs/cookbook/deploy-colab-l4-tunnel.md](docs/cookbook/deploy-colab-l4-tunnel.md)
- **RTX 4090 / 4080 / L4 部署手册**：[docs/cookbook/deploy-rtx4090-and-l4.md](docs/cookbook/deploy-rtx4090-and-l4.md)
- **`.basalt` 模型包说明**：[docs/cookbook/build-basalt-pack.md](docs/cookbook/build-basalt-pack.md)
- **架构决策记录（Agent Notes）**：[.agents/notes/README.md](.agents/notes/README.md)

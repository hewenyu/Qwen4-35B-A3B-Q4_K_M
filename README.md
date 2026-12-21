# Qwen4-35B-A3B-Q4_K_M (Zero-Python C++20 Anthropic Upstream for Colab L4)

[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20 Zero Python](https://img.shields.io/badge/Runtime-Pure%20C%2B%2B20%20Zero--Python-00599C.svg)](CMakeLists.txt)
[![CUDA 13.x](https://img.shields.io/badge/CUDA-13.5%20Linux%20%7C%2013.0%20Windows-76B900.svg)](Dockerfile)
[![Ada Lovelace sm_89](https://img.shields.io/badge/GPU-Ada%20sm__89%20(L4%20%7C%20RTX%204090%20%7C%204080)-success.svg)](docs/benchmarks.md)
[![OCI Layers: 1](https://img.shields.io/badge/Docker%20RootFS-1%20Single%20Layer-informational.svg)](scripts/verify-single-layer.sh)

面向 **Google Colab NVIDIA L4 (`sm_89`, 24 GB)** 与 Ada GPU 的 **纯 C++20 / CUDA 全源码自包含、零 Python 运行时** `Qwen4-35B-A3B` 上游推理节点，可直接作为你上层调度网关的 Anthropic 上游后端：

- **全栈纯 C++20 / CUDA（零 Python、零外部三方库）**：仓库包含底层 C++/CUDA 引擎源码（`engine/`，`Basalt-Ada` `sm_89` + `qwen4exp` + `DFlash2`）与上层 C++20 服务端源码（`cpp/`，`qwen4-gateway`，Linux 仅链接系统库与 `pthread`，Windows 仅链接系统内置 `WinSock2`/`WinHTTP`/`BCrypt`/`Shell32`），通过系统管道直连 `basalt --serve`，内置 `BASALTMF` v2 校验器与原生 Qwen4 BPE 编解码器。
- **完整 Anthropic Messages API**：原生实现 `POST /v1/messages`（流式 SSE 与非流式、`thinking` 思考块、`tool_use`/`tool_result`/`tool_choice`、`stop_sequences`）、`POST /v1/messages/count_tokens`、`GET /v1/models`、`/health` 与 `/v1/status`。
- **单 API Key 鉴权 + Cloudflare Tunnel 常驻保活**：单实例只需配置一把上游 API Key（`x-api-key` / `Authorization: Bearer`，SHA-256 常量时间校验），配合 [scripts/colab-l4-service.sh](scripts/colab-l4-service.sh) 提供 Cloudflare Tunnel 公网透传与 12 秒快抢 / 60 秒保活 Watchdog。

---

## 实测性能（Colab NVIDIA L4 24 GB）

完整基准见 [docs/benchmarks.md](docs/benchmarks.md)。

| 指标维度 | Google Colab NVIDIA L4 24 GB (`72W` TDP, `sm_89`) |
|---|---|
| 显存专家常驻 | `10,240 / 10,240` (`100.0%`, `18.2 GiB`) 全部常驻显存 |
| 默认上下文窗口 | `262,144` tokens (256K，最高支持 `1M`) |
| 单流 100% 无损生成 | `119–148.8 tok/s`（`q4_0` + `DFlash2` `--spec 8`，详见 [docs/benchmarks.md](docs/benchmarks.md)） |
| 单流 Turbo (`BASALT_ROUTE_TOPK=5`) | `131–140.3 tok/s` |
| 8 路并发聚合吞吐 | `183.9 tok/s`（100% 无损） · `203.4 tok/s`（`BASALT_ROUTE_TOPK=5`，`--parallel 8 --kv int8`） |

---

## Windows 台式机（RTX 4060 Ti 16GB / Ada 40 系）一键运行

GitHub Actions 工作流 [.github/workflows/release-windows.yml](.github/workflows/release-windows.yml) 自动构建 `qwen4-basalt-windows-sm89-x64.zip` 便携包（含 `qwen4-gateway.exe`、`basalt.exe`、CUDA 13.0 DLL、`qwen4exp-40x256.prof` 与 `start-webui.bat`）：

1. 下载并解压 Windows Release 压缩包，双击 `start-webui.bat`（自动以 `--port 8000` 打开 `http://127.0.0.1:8000`；直接运行 `qwen4-gateway.exe ui` 默认监听 `http://127.0.0.1:18080`）。
2. 在 WebUI 的魔搭 (ModelScope) / 国内镜像面板输入仓库或 HTTPS 地址即可断点续传下载模型并查看实时进度。
3. 选择预设 `auto`（自动匹配 `rtx4060ti-16g`），点击启动服务即可接入 Anthropic 客户端；无头公网部署请使用 `qwen4-gateway serve`（默认关闭 WebUI 控制接口）。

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

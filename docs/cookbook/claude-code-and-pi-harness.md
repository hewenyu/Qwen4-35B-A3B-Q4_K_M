# Harness Integration Guide: Claude Code & `pi`

This guide configures **Claude Code** (recommended primary harness) and **`pi`** (recommended lightweight executor) against `qwen4-gateway` running in default fast-executor mode (`BASALT_THINKING_MODE=off`, `--parallel 1 --kv q4_0 --spec 8`, `256K` context). See [docs/agent-evaluation.md](../agent-evaluation.md) for measured harness benchmarks and [docs/configuration.md](../configuration.md) for gateway flags.

## 1. Claude Code (Recommended Primary: Advisor + Executor Split)

Install [Claude Code](https://docs.anthropic.com/en/docs/claude-code/overview) (`npm i -g @anthropic-ai/claude-code`).

### Mode A — Direct single-model connection (testing / pure execution)

```sh
export ANTHROPIC_BASE_URL="https://<your-tunnel-or-gateway>"
export ANTHROPIC_API_KEY="<NODE_API_KEY>"
export CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC=1

claude --model Qwen4-35B-A3B
```

Because `qwen4-gateway` defaults to `BASALT_THINKING_MODE=off`, Claude Code requests carrying `"thinking": {"type": "adaptive"}` skip `<think>` loops and execute directly at `140–196 tok/s` on Colab L4. To allow bounded thinking on open-ended tasks, start the gateway with `--thinking-mode auto` (`adaptive` defaults to `low`).

### Mode B — Production Advisor + Executor split (Recommended)

Route model aliases through your upstream aggregator gateway so **one strong Advisor model (e.g. `GLM-5.3`)** owns planning, `TodoWrite` decomposition, and code review while **`Qwen4-35B-A3B` (`BASALT_THINKING_MODE=off`)** executes scoped implementation subagents and fast helper tasks:

```json
{
  "env": {
    "ANTHROPIC_BASE_URL": "https://<your-aggregator-gateway>",
    "ANTHROPIC_API_KEY": "<AGGREGATOR_KEY>",
    "ANTHROPIC_MODEL": "GLM-5.3",
    "CLAUDE_CODE_SUBAGENT_MODEL": "Qwen4-35B-A3B",
    "ANTHROPIC_DEFAULT_HAIKU_MODEL": "Qwen4-35B-A3B",
    "ANTHROPIC_SMALL_FAST_MODEL": "Qwen4-35B-A3B",
    "CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1"
  }
}
```

Optional dedicated subagent definition in `.claude/agents/qwen4-executor.md`:

```markdown
---
name: qwen4-executor
description: Fast implementation worker for scoped Todo items with explicit file targets and test commands.
model: haiku
---

Implement the exact specification provided by the parent planner. Edit only the target files, run the specified build/test command, and report concise pass/fail results. If the same test fails twice, stop and return the failure trace to the planner.
```

Operational rules that keep `Qwen4-35B-A3B` (`thinking=off`) at 100% pass rate:
1. Keep each Todo item to **`200–600` LOC / `2–5` files** with explicit types, edge cases, and a single verification command.
2. Keep architecture design, lock/asyncio state-machine design, and final diff review on the Advisor model.
3. Escalate back to the Advisor if a `thinking=off` subagent fails the same test twice in a row.

## 2. `pi` (`@mariozechner/pi-coding-agent`, Recommended Lightweight Executor)

[`pi`](https://github.com/badlogic/pi-mono/tree/main/packages/coding-agent) uses a minimal system prompt (~2K tokens) and achieves `192–196 tok/s` with `99.8%` prefix cache reuse on `qwen4-gateway`.

Install and configure `~/.pi/agent/models.json`:

```sh
npm install -g @mariozechner/pi-coding-agent
mkdir -p ~/.pi/agent
```

```json
{
  "providers": {
    "qwen4-local": {
      "baseUrl": "https://<your-tunnel-or-127.0.0.1:18080>",
      "api": "anthropic-messages",
      "apiKey": "<NODE_API_KEY>",
      "models": [
        {
          "id": "Qwen4-35B-A3B",
          "name": "Qwen4-35B-A3B-Q4_K_M",
          "reasoning": false,
          "input": ["text"],
          "cost": { "input": 0, "output": 0, "cacheRead": 0, "cacheWrite": 0 },
          "contextWindow": 262144,
          "maxTokens": 16384
        }
      ]
    }
  }
}
```

Run interactively or headlessly from a planner-written spec:

```sh
pi --model qwen4-local/Qwen4-35B-A3B
pi --model qwen4-local/Qwen4-35B-A3B --no-session -p "$(cat plan.md)"
```

## 3. Why `omp` Is Not Recommended

In controlled testing ([docs/agent-evaluation.md](../agent-evaluation.md)), [`omp`](https://omp.sh/) (`19.8.6`) hung in overthinking under `--thinking low` and suffered repeated `edit` match failures plus sync/async defects under `--thinking off`. Prefer **Claude Code** for full planner+executor workflows or **`pi`** for minimal fast execution.

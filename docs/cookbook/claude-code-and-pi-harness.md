# Harness Integration Guide: Claude Code & `pi`

This guide configures **Claude Code** (recommended primary harness) and **`pi`** (recommended lightweight executor) against `qwen4-gateway` running in default fast-executor mode (`BASALT_THINKING_MODE=off`, `--parallel 1 --kv q4_0 --spec 8`, `256K` context). See [docs/agent-evaluation.md](../agent-evaluation.md) for measured harness benchmarks and [docs/configuration.md](../configuration.md) for gateway flags.

## 1. Claude Code (Recommended Standard: `GLM-5.3` Main Orchestrator + `qwen4-executor` Subagent)

Install [Claude Code](https://docs.anthropic.com/en/docs/claude-code/overview) (`npm i -g @anthropic-ai/claude-code`).

When your upstream aggregator gateway exposes both **`GLM-5.3`** (Advisor/Orchestrator) and **`Qwen4-35B-A3B`** (Fast Executor) behind **one `ANTHROPIC_BASE_URL` and one `ANTHROPIC_API_KEY`**, lock the main conversation to `GLM-5.3` (`opus`) and route all subagents and fast helper calls to `Qwen4-35B-A3B`.

### Step 1 — Configure `~/.claude/settings.json`

```json
{
  "model": "opus",
  "env": {
    "ANTHROPIC_BASE_URL": "https://<your-aggregator-gateway>",
    "ANTHROPIC_API_KEY": "<SINGLE_AGGREGATOR_KEY>",
    "ANTHROPIC_DEFAULT_OPUS_MODEL": "GLM-5.3",
    "ANTHROPIC_DEFAULT_SONNET_MODEL": "Qwen4-35B-A3B",
    "ANTHROPIC_DEFAULT_HAIKU_MODEL": "Qwen4-35B-A3B",
    "CLAUDE_CODE_SUBAGENT_MODEL": "Qwen4-35B-A3B",
    "ANTHROPIC_SMALL_FAST_MODEL": "Qwen4-35B-A3B",
    "CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC": "1"
  }
}
```

### Step 2 — Add the Dedicated Executor Subagent (`.claude/agents/qwen4-executor.md`)

```markdown
---
name: qwen4-executor
description: Fast implementation worker for scoped Todo items (200-600 LOC, 2-5 files) with explicit file targets and test commands.
model: haiku
---

Implement the exact specification provided by the parent planner.
Edit only the listed target files, run the specified build/test command, and report concise pass/fail output.
If the same test fails twice in a row, stop immediately and return the failure trace to the planner.
```

### Step 3 — Add Delegation Rules to Project `CLAUDE.md`

```markdown
## Execution Routing
- Main session (`GLM-5.3`) owns Plan Mode, `TodoWrite` decomposition, architecture/concurrency design, and final diff review.
- Break work into Todo items of 200-600 LOC (2-5 files) with explicit interfaces, edge cases, and one verification command per step.
- Delegate concrete implementation and test-writing steps to the `qwen4-executor` subagent (`Qwen4-35B-A3B`, `BASALT_THINKING_MODE=off`).
- Never let `qwen4-executor` retry the same failing test more than twice; escalate failures back to the main session to revise the plan.
```

### Optional Alternative — `opusplan` Auto-Switch (Single-Thread Solo Coding)

If you prefer automatic Plan/Execution switching inside one thread without dispatching subagents, change `"model"` in `~/.claude/settings.json` from `"opus"` to `"opusplan"`. Plan Mode (`Shift+Tab`) runs on `GLM-5.3` (`opus`), and approving the plan switches execution automatically to `Qwen4-35B-A3B` (`sonnet`).

### Upstream Aggregator & Concurrency Notes

- **Single-key model routing**: Forward `"model": "Qwen4-35B-A3B"` to `qwen4-gateway` (`POST /v1/messages`) and `"model": "GLM-5.3"` to your advisor backend, preserving `anthropic-version` and SSE streaming.
- **No synthetic tool injection**: Keep `qwen4-gateway` tool-neutral; bridge web search or extra MCP tools in Claude Code or the aggregator gateway.
- **Concurrency sizing**: Sequential `qwen4-executor` delegation runs fastest on `--parallel 1 --kv q4_0 --spec 8` (`140–196 tok/s`). If your main session routinely dispatches 4+ parallel `qwen4-executor` subagents simultaneously, start `qwen4-gateway` with `--parallel 4 --kv int8` (or `--parallel 8 --kv int8`).
- **Direct standalone testing (no aggregator)**: Set `ANTHROPIC_BASE_URL` to your `qwen4-gateway` URL, `ANTHROPIC_API_KEY` to `<NODE_API_KEY>`, and run `claude --model Qwen4-35B-A3B`.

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

In controlled testing ([docs/agent-evaluation.md](../agent-evaluation.md)), [`omp`](https://omp.sh/) (`19.8.6`) hung in overthinking under `--thinking low` and suffered repeated `edit` match failures plus sync/async defects under `--thinking off`. Prefer **Claude Code** (`GLM-5.3` main + `qwen4-executor` subagent) for full project workflows or **`pi`** for minimal fast execution.

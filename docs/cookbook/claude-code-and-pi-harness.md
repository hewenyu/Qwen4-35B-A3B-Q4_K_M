# Harness Integration Guide: Claude Code & `pi`

This guide configures **Claude Code** (recommended primary harness) and **`pi`** (recommended lightweight executor) against `qwen4-gateway` running in default fast-executor mode (`BASALT_THINKING_MODE=off`, `--parallel 1 --kv q4_0 --spec 8`, `256K` context). See [docs/agent-evaluation.md](../agent-evaluation.md) for measured harness benchmarks and [docs/configuration.md](../configuration.md) for gateway flags.

## 1. Claude Code (Single-Key Aggregator: Advisor + Executor)

Install [Claude Code](https://docs.anthropic.com/en/docs/claude-code/overview) (`npm i -g @anthropic-ai/claude-code`).

When an upstream aggregator gateway (OneAPI, NewAPI, LiteLLM, or a custom Anthropic router) exposes both your **Advisor model** (e.g., `GLM-5.3`) and **`Qwen4-35B-A3B`** under **one `ANTHROPIC_BASE_URL` and one `ANTHROPIC_API_KEY`**, map Claude Code's native `opus` / `sonnet` / `haiku` slots in `~/.claude/settings.json`:

### Pattern A — `opusplan` Auto-Switch (Recommended for Solo Coding)

Claude Code's built-in `opusplan` mode automatically uses `opus` (`GLM-5.3`) in **Plan Mode** (`Shift+Tab`) and switches to `sonnet` (`Qwen4-35B-A3B`) for **Execution Mode**, while routing all subagents and helper calls to `Qwen4-35B-A3B`:

```json
{
  "model": "opusplan",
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

Workflow:
1. Press `Shift+Tab` into **Plan Mode** -> `GLM-5.3` reads context, designs data structures/interfaces, and produces a concrete Todo plan.
2. Approve the plan -> Claude Code switches automatically to `Qwen4-35B-A3B` (`BASALT_THINKING_MODE=off`, `140–196 tok/s`) to implement files and run tests.
3. If `Qwen4-35B-A3B` fails the same test **2 consecutive turns**, run `/model opus` (or re-enter Plan Mode) for 1 turn so `GLM-5.3` diagnoses the root cause and updates the plan, then return to `/model opusplan`.

### Pattern B — Advisor Orchestrator + Executor Subagent (Best for Large Multi-Module Tasks)

Keep `"model": "opus"` (`GLM-5.3`) as the main conversation orchestrator (`TodoWrite`, design, final review) while keeping `CLAUDE_CODE_SUBAGENT_MODEL` / `ANTHROPIC_DEFAULT_HAIKU_MODEL` mapped to `Qwen4-35B-A3B`. Add a dedicated executor agent in `.claude/agents/qwen4-executor.md`:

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

Add this routing rule to your project `CLAUDE.md` so the main `GLM-5.3` session delegates cleanly:

```markdown
## Execution Routing
- Use Plan Mode / `TodoWrite` to break work into steps of 200-600 LOC (2-5 files) with explicit interfaces, edge cases, and one test command per step.
- Delegate concrete implementation and test-writing steps to the `qwen4-executor` subagent.
- Keep architecture design, concurrency/lock debugging, and final diff review in the main session; never let `qwen4-executor` retry the same failing test more than twice.
```

### Pattern C — Direct Single-Model Connection (No Aggregator)

```sh
export ANTHROPIC_BASE_URL="https://<your-tunnel-or-127.0.0.1:18080>"
export ANTHROPIC_API_KEY="<NODE_API_KEY>"
export CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC=1

claude --model Qwen4-35B-A3B
```

Because `qwen4-gateway` defaults to `BASALT_THINKING_MODE=off`, Claude Code requests carrying `"thinking": {"type": "adaptive"}` skip `<think>` loops automatically. Start the gateway with `--thinking-mode auto` if you want bounded `<think>` (`adaptive` defaults to `low`) for standalone open-ended tasks.

### Upstream Aggregator Routing Notes

- **Model ID pass-through**: Route `"model": "Qwen4-35B-A3B"` to your `qwen4-gateway` endpoint (`POST /v1/messages`) and `"model": "GLM-5.3"` to your advisor upstream; keep `anthropic-version` and `stream: true` SSE untouched.
- **No synthetic tool injection**: Do not inject extra built-in tools inside `qwen4-gateway`; bridge any extra MCP/web-search tools in Claude Code or the aggregator layer.
- **Concurrency sizing**: Single-user `opusplan` or sequential subagents run fastest on `--parallel 1 --kv q4_0 --spec 8` (`140–196 tok/s`). If you routinely dispatch 4+ parallel `qwen4-executor` subagents simultaneously, start `qwen4-gateway` with `--parallel 4 --kv int8` (or `--parallel 8 --kv int8`).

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

In controlled testing ([docs/agent-evaluation.md](../agent-evaluation.md)), [`omp`](https://omp.sh/) (`19.8.6`) hung in overthinking under `--thinking low` and suffered repeated `edit` match failures plus sync/async defects under `--thinking off`. Prefer **Claude Code** for full advisor+executor workflows or **`pi`** for minimal fast execution.

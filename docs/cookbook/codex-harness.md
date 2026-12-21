# Harness Integration Guide: OpenAI Codex CLI (`/v1/responses`)

This guide configures **OpenAI Codex CLI** (`codex-cli 0.179.0+`) against `qwen4-gateway`'s native `POST /v1/responses` endpoint (`BASALT_THINKING_MODE=off`, `--parallel 1 --kv q4_0 --spec 8`, `256K` context), using the same **single-API-key Advisor + Executor** split as [docs/cookbook/claude-code-and-pi-harness.md](claude-code-and-pi-harness.md). See [docs/agent-evaluation.md](../agent-evaluation.md) for measured Codex benchmarks (`83.16s`, `93.1%` cache reuse, `100%` hidden grader pass).

## 1. Install Codex CLI

```sh
npm install -g @openai/codex
codex --version
```

## 2. Recommended Standard: `GLM-5.3` Main Orchestrator + `qwen4_executor` Subagent (Single API Key)

When your upstream aggregator gateway exposes both **`GLM-5.3`** (Advisor/Orchestrator) and **`Qwen4-35B-A3B`** (Fast Executor) under **one `base_url` and one `AGGREGATOR_API_KEY`** via OpenAI Responses API (`wire_api = "responses"`), pin the main session to `GLM-5.3` and route subagent execution to `Qwen4-35B-A3B`.

### Step 1 — Configure `~/.codex/config.toml`

```toml
model = "GLM-5.3"
model_provider = "aggregator"
model_context_window = 262144

[model_providers.aggregator]
name = "Unified Aggregator Gateway"
base_url = "https://<your-aggregator-gateway>/v1"
env_key = "AGGREGATOR_API_KEY"
wire_api = "responses"

[agents]
enabled = true
default_subagent_model = "Qwen4-35B-A3B"
default_subagent_reasoning_effort = "none"

[agents.qwen4_executor]
description = "Fast implementation worker for scoped Todo items (200-600 LOC, 2-5 files) with explicit file targets and test commands."
config_file = "./agents/qwen4_executor.toml"

[profiles.qwen4]
model = "Qwen4-35B-A3B"
model_provider = "aggregator"
model_reasoning_effort = "none"
```

Export your single aggregator key before launching Codex:

```sh
export AGGREGATOR_API_KEY="<SINGLE_AGGREGATOR_KEY>"
codex
```

### Step 2 — Add the Dedicated Executor Role (`~/.codex/agents/qwen4_executor.toml`)

```toml
name = "qwen4_executor"
description = "Fast implementation worker for scoped Todo items (200-600 LOC, 2-5 files) with explicit file targets and test commands."
model = "Qwen4-35B-A3B"
model_reasoning_effort = "none"
developer_instructions = """
Implement the exact specification provided by the parent planner.
Edit only the listed target files using apply_patch, run the specified build/test command, and report concise pass/fail output.
If the same test fails twice in a row, stop immediately and return the failure trace to the planner.
"""
```

### Step 3 — Add Delegation Rules to Project `AGENTS.md`

```markdown
## Execution Routing (Codex)
- Main session (`GLM-5.3`) owns planning, architecture/concurrency design, task decomposition, and final diff review.
- Break work into scoped Todo items of 200-600 LOC (2-5 files) with explicit interfaces, edge cases, and one verification command per step.
- Delegate concrete implementation and test-writing steps to the `qwen4_executor` subagent (`Qwen4-35B-A3B`, `BASALT_THINKING_MODE=off`).
- Never let `qwen4_executor` retry the same failing test more than twice; escalate failures back to the main session to revise the plan.
```

## 3. Optional Alternative — Direct `qwen4` Profile / Headless Execution

Run Codex directly against `qwen4-gateway` (or your aggregator's `Qwen4-35B-A3B` route) for planner-written specs or standalone tasks:

```sh
# Using the aggregator profile above
codex -p qwen4
codex exec -p qwen4 "$(cat plan.md)"
```

Direct connection to `qwen4-gateway` without an aggregator (`~/.codex/config.toml`):

```toml
model = "Qwen4-35B-A3B"
model_provider = "qwen4_local"
model_context_window = 262144

[model_providers.qwen4_local]
name = "Qwen4 Local Gateway"
base_url = "https://<your-tunnel-or-127.0.0.1:18080>/v1"
env_key = "QWEN4_API_KEY"
wire_api = "responses"
```

## 4. Compatibility & Aggregator Routing Notes (`codex-cli 0.179.0+`)

- **Native `function_call` and `custom_tool_call`**: `qwen4-gateway` implements `POST /v1/responses` streaming SSE (`response.created` through `response.completed`) and maps both standard `function` tools (`exec_command`) and freeform `custom` tools (`apply_patch`) natively.
- **Keep `multi_agent_v2 = false` (default) on custom providers**: On `codex-cli 0.179.0` with custom `wire_api = "responses"` endpoints, default `multi_agent` is stable whereas enabling `[features] multi_agent_v2 = true` can omit `spawn_agent` or drop streams on custom providers.
- **Model metadata warning**: Codex logs a non-fatal warning when a custom model name (`Qwen4-35B-A3B`) is not in OpenAI's built-in catalog; setting `model_context_window = 262144` keeps compaction thresholds aligned with `qwen4-gateway`'s 256K window.
- **Concurrency sizing**: Sequential subagents run fastest on `--parallel 1 --kv q4_0 --spec 8` (`95–162 tok/s`); if dispatching 4+ parallel `qwen4_executor` threads concurrently, run `qwen4-gateway` with `--parallel 4 --kv int8` (or `--parallel 8 --kv int8`).

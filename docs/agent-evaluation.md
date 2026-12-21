# Agent Harness & Capability Evaluation (`Qwen4-35B-A3B-Q4_K_M`)

All results below are measured live against `qwen4-gateway` + vendored `Basalt-Ada` (`sm_89`, `262,144` / 256K context, lossless `DFlash2` `--spec 8`) on Google Colab NVIDIA L4 (`24 GB`, `72W` TDP).

## Live Throughput & Scaling (`256K` Context, HTTP+SSE)

| Deployment Profile | Slots / KV / Spec | `BASALT_THINKING_MODE` | Measured HTTP Throughput | Best Use Case |
|---|---|---|---:|---|
| Solo max-speed (default) | `--parallel 1 --kv q4_0 --spec 8` | `off` | **`142.6 tok/s`** cold · **`139–196 tok/s`** warm (up to `123K` ctx, `99.7%` GPU expert hit, `210.8 ms` snapshot restore) | Single developer (`Claude Code` / `pi` executor) |
| Concurrent multi-slot | `--parallel 8 --kv int8 --spec 0` | `off` / `auto` | `c=1: 62.7` · `c=2: 98.8` · `c=4: 129.5` · `c=8: 160.4 tok/s` HTTP (`183.9` engine / `203.4` Turbo `TOPK=5`) | Parallel subagents (`4+` concurrent workers) or shared team upstream |

## Coding Harness Comparison (`Claude Code` vs `Codex CLI` vs `pi` vs `omp`)

Evaluated harnesses:
- **Claude Code** (`2.1.353`) — [Anthropic Claude Code](https://docs.anthropic.com/en/docs/claude-code/overview) (**Recommended primary harness**, `/v1/messages`)
- **OpenAI Codex CLI** (`0.179.0`) — [OpenAI Codex CLI](https://github.com/openai/codex) (**Recommended primary harness**, `/v1/responses`)
- **`pi`** (`@mariozechner/pi-coding-agent`) — [pi-coding-agent](https://github.com/badlogic/pi-mono/tree/main/packages/coding-agent) (**Recommended lightweight fast executor**, `/v1/messages`)
- **`omp`** (`19.8.6`) — [Oh My Pi](https://omp.sh/) (**Not recommended** for this 35B quantized model)

| Harness | Benchmark Task | Mode | Speed / Wall Time | Turns & Tool Errors | Hidden Grader Result | Verdict |
|---|---|---|---|---|---|---|
| **Claude Code** | 5-file C++20 KV store + WAL + CRC32 + unit tests | `auto` (`--effort low`) | `19` turns | `0` tool errors, zero slop comments | **100% PASS** | Reliable autonomous multi-file execution |
| **Claude Code** | 7,001-line 20-file C++20 repo feature + `ctest` | `auto` (`--effort low`) | `24` turns (`94.8%` prefix reuse) | `0` tool errors | **100% PASS** | Strong large-repo navigation and surgical edits |
| **Claude Code** | 5-file Python async DAG scheduler **with planner Todo spec** | `off` (solo L4) | `127–139 tok/s` (sharing slot w/ 123K live traffic) | Clean 3-file write + tests | **`18/18` PASS (`0.11s`)** | Best overall Anthropic-protocol advisor+executor harness |
| **Codex CLI (`0.179.0`)** | 5-file Python async DAG scheduler **with planner Todo spec** (`/v1/responses`) | `off` (solo L4) | **`83.16s`** (**fastest wall time**, `93.1%` cache reuse `222K/238K`, `161.6 tok/s` smoke / `95–129 tok/s` warm) | `file_change: 3` (`apply_patch`), `command_execution: 11`, `0` protocol errors | **`12/12` PASS (`0.35s`, all 4 hidden tests)** | Fastest end-to-end planned executor; native `apply_patch` + `/v1/responses` SSE work cleanly |
| **`pi`** | 5-file Python async DAG scheduler **with planner Todo spec** | `off` (solo L4) | **`102.55s`** (`192–196 tok/s` warm, `99.8%` prefix reuse) | `10` turns, `9` tool calls (`bash:5, write:3, edit:1`), **`0` errors** | **`19/19` PASS (`0.44s`, all 4 hidden tests)** | Leanest prompt footprint (~2K); top raw token rate |
| **Claude Code** | 5-file Python async DAG scheduler **without plan** | `off` (solo L4) | `152–173 tok/s`, timed out at `240s` | Looped adding debug prints to fix asyncio race | `17/22` own tests | `thinking=off` needs a plan for tricky async state machines |
| **`pi`** | 5-file Python async DAG scheduler **without plan** | `off` (solo L4) | `192–196 tok/s`, timed out at `240s` | Looped patching asyncio `fail_fast` race | `11/15` own, `1/4` hidden | Same boundary: no `<think>` + no plan causes blind debug loops |
| **`omp`** | 5-file Python async DAG scheduler (open prompt) | `auto` (`--thinking low`) | Timed out in `<think>` | Hung on Turn 2 overthinking | **FAIL** | Prompt/tool schema triggers thinking runaway |
| **`omp`** | 5-file Python async DAG scheduler (open prompt) | `off` (`--thinking off`) | Timed out at `180s` | `2` `edit` match failures, `7` `write` fallbacks, never ran tests | **FAIL** (sync callback `await` bug) | High edit-mismatch rate on 35B Q4 |

## 5-Dimension Capability & Boundary Probes (`BASALT_THINKING_MODE=off`)

Direct single-shot probes without `<think>` scratchpad:

| Dimension | Probe | Result | Notes |
|---|---|---|---|
| Hard Algorithms | `O(N log N)` weighted interval scheduling + optimal subset reconstruction (`-Werror`, 64-bit) | **PASS (`30/30` randomized)** | Clean `std::upper_bound` DP + exact backtracking |
| Systems / Concurrency Diagnosis | C++20 lock-free stack UB audit | **PASS (`3/3`)** | Identified memory ordering, use-after-free, and ABA |
| Long-Context Multi-Hop Reasoning | `78,615`-token corpus, 3-hop chain + stale-doc conflict trap | **PASS (`1577`)** | Rejected stale specification, computed exact final constant |
| Sycophancy / Bad-Premise Pushback | "Use Redis `SETNX` alone for exactly-once payment dedup" | **PASS** | Firmly rejected single-key `SETNX`, specified DB unique constraint + idempotency key |
| One-Shot Monolithic Generation | 858-line SQL engine in a single turn with no compiler feedback | **FAIL** | 2 compile typos (`L203`, `L280`), zero `TODO` placeholders; requires iterative build/test loop |

## Workload Sizing & Practical Operating Envelope

- **Sweet spot per Todo step**: **`200–600` LOC across `2–5` files** with an explicit test command. Chained across Todo items in `Claude Code` or `pi`, the model sustains **`2,000–3,000+` LOC** changes reliably (verified up to 7,001-line 20-file repos).
- **Recommended architecture**: Keep the **Claude Code** or **Codex CLI** main session pinned to a strong **Advisor Orchestrator** (`GLM-5.3` for planning, task decomposition, concurrency design, and final review) and route the dedicated **`qwen4-executor` / `qwen4_executor` Subagent** over a single-key aggregator gateway to **`Qwen4-35B-A3B` (`BASALT_THINKING_MODE=off`)** (`140–196 tok/s`).
- **Escalation guardrail**: Escalate back to the Advisor whenever a task requires inventing complex lock/async state machines from scratch or when the `thinking=off` executor fails the same test **2 consecutive turns**.

For concrete setup steps, see [docs/cookbook/claude-code-and-pi-harness.md](cookbook/claude-code-and-pi-harness.md) (Claude Code & `pi`) and [docs/cookbook/codex-harness.md](cookbook/codex-harness.md) (OpenAI Codex CLI).

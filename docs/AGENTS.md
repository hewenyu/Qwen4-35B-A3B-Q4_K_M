# AGENTS.md — Documentation standard

This file defines where each kind of fact lives and how documentation is written across `docs/`, `README.md`, and root `AGENTS.md`; [Agent Notes](../.agents/notes/README.md) follow their own format.

## One home per fact

| Tier | Job | Does not belong there |
|---|---|---|
| Root `AGENTS.md` | Standing orders needed in every session, linking their home | Stories, procedures, restated reference tables |
| `docs/architecture.md` | Component map, 3-tier memory flow, single-layer rootfs layout, extension seams | Per-flag tables, decision history |
| `docs/configuration.md` | Complete environment variable contract, hardware presets, Basalt v2 schema mapping | Deployment narratives, rejected alternatives |
| `docs/benchmarks.md` | Measured throughput, latency, VRAM/RAM footprint, and multimodal test evidence | Unmeasured estimates presented as measurements |
| `docs/cookbook/` | Step-by-step deployment and `.basalt` pack build guides with verification commands | Design rationale |
| `.agents/notes/` | Decision rationale and rejected alternatives | Current-state reference |

## Writing rules

- **One Diátaxis mode per document.** Keep Reference (`architecture.md`, `configuration.md`, `benchmarks.md`), How-to (`cookbook/`), and Explanation (`.agents/notes/`) separate.
- **Document current state.** Avoid historical phrasing ("previously", "we decided") outside `.agents/notes/`.
- **Link instead of restating.** State defaults and schemas once in `docs/configuration.md` and link to them.
- **Name exact artifacts.** Cite exact file paths, CLI subcommands, flags, and environment variables.

## Word budgets

`scripts/governance/doc-budgets.manifest.json` sets ceilings; `node scripts/governance/verify-doc-budgets.mjs` rejects excess. Relocate first, condense second, and raise a ceiling only with explicit justification.

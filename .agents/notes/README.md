# Agent Notes

An Agent Note records a decision that affects this repository: why it was made and what alternatives were rejected. `docs/` states how the system works now; notes state why it works that way.

## When to write one

Write or update a note in the same change only for lasting rationale that code, tests, and `docs/` do not explain:

| Write a note | Skip the note |
|---|---|
| A new capability, module, dependency, or public CLI/env interface | Typo, formatting, rename with no behavior change |
| Container image layout, `.basalt` pack provisioning, or CUDA compatibility strategy | A local bug fix whose cause is obvious from the diff |
| Choosing between real alternatives, or rejecting a tempting one | Copy edits or patch version bumps |
| A process or verification gate (`verify-single-layer.sh`, CI policy) | Work that follows an existing note's decision |

## Layout

`{lifecycle}/{class}/yyyy-mm-dd-topic.md`. The path is the index; there is no `INDEX.md`. Search live lifecycles before designing:

```sh
rg -l -i "<module or concept>" .agents/notes/{implemented,rejected,proposed} | xargs head -n 3
```

- `proposed/` — reviewed before building; may use future tense.
- `implemented/` — shipped; present tense; kept current when paths or defaults move.
- `rejected/` — declined; kept while it prevents a tempting mistake.
- `archived/` — frozen history; never edited.

| Class | Covers |
|---|---|
| `feature` | User- or API-facing capability |
| `bug-fix` | Defect or postmortem finding |
| `simplification` | Removing surface without adding capability |
| `architecture` | Structure of the shipped Docker image, scripts, and Python control plane |
| `process` | Tooling, gates, CI workflow, and governance policy |
| `testing` | Test and hardware benchmark verification strategy |

## Format

Line 1 `# Agent Note: <title>`, line 3 `Status: proposed | implemented | rejected — <reason>`. The body opens with `## Problem` and always includes `## Alternatives considered`.

- proposed: Problem, Proposal, Alternatives considered, Acceptance criteria, Risks
- implemented: Problem, Decision, Alternatives considered, Consequences
- rejected: Problem, Proposal, Alternatives considered

`node scripts/governance/verify-agent-notes.mjs` enforces layout and section rules.

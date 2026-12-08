# AGENTS.md

`Qwen4-35B-A3B-Q4_K_M` ships a single-layer NVIDIA Ada Lovelace (`sm_89`) Docker deployment and hardware-aware control plane for `Qwen4-35B-A3B` (`dealignai` `Q4_K_M` + `mmproj-BF16` + `RadixArk` `DFlash2`) on `Basalt-Ada`. Read [docs/architecture.md](docs/architecture.md) before changing `src/qwen4_basalt/`, `Dockerfile`, or `scripts/`; follow [docs/AGENTS.md](docs/AGENTS.md) when writing documentation.

## Repository layout

```text
src/qwen4_basalt/  hardware detection, Basalt v2 config builder, .basalt pack verifier/builder, container entrypoint
tests/             pytest unit and CLI tests for presets, config generation, and BASALTMF v2 pack validation
config/            reference Basalt v2 configurations for NVIDIA L4 (24 GB), RTX 4090 (24 GB), and RTX 4080 (16 GB)
profiles/          calibrated hot-expert placement profile (qwen4exp-40x256.prof)
scripts/           container entrypoint wrapper, single-layer Docker image verifier, and governance gates
docs/              current-state architecture, configuration, benchmark results, and deployment cookbooks
.agents/notes/     decision records: why, and what was rejected (.agents/notes/README.md)
```

## Commands

```sh
python3 -m pytest -q
python3 -m pytest tests/test_config_builder.py -q
docker buildx build --platform linux/amd64 --target runtime -t qwen4-basalt:sm89 .
bash scripts/verify-single-layer.sh qwen4-basalt:sm89
node scripts/governance/verify-doc-budgets.mjs
node scripts/governance/verify-agent-notes.mjs
node scripts/governance/verify-md-links.mjs
```

## Before designing a change

- **Search decision memory first.** `rg -l -i "<module or concept>" .agents/notes/{implemented,rejected,proposed} | xargs head -n 3`, then read matching notes. Never re-propose a rejected option without new evidence that beats its recorded reason ([format](.agents/notes/README.md)).
- **Mock only external boundaries** (`nvidia-smi` subprocess output, filesystem `/proc/meminfo`, network downloads, HTTP endpoints). Test `BASALTMF` header parsing and Basalt v2 JSON generation against real binary headers and CLI entry paths.

## Conventions

- **One home per fact.** State a rule once in its owning document and link to it elsewhere ([tiers](docs/AGENTS.md)).
- **Docs describe the current system; notes hold the why.** Rationale and rejected alternatives belong in an [Agent Note](.agents/notes/README.md), not in `docs/` or code comments.
- **Default to no comments.** Prefer self-explanatory names and types; keep only external quirks, public docstrings, license headers, and one-line links to an owning note or issue.
- **Write an Agent Note only for non-trivial decisions.** Mechanical fixes and copy edits are exempt ([threshold](.agents/notes/README.md)).
- **Extend hardware presets through `PRESET_REGISTRY`.** Register new GPU presets in `src/qwen4_basalt/presets.py`; never add GPU-model `if/elif` branches inside `config_builder.py` or `entrypoint.py`.
- **Single-layer image invariant.** Both `runtime` and `all-in-one` targets in `Dockerfile` must terminate in `FROM scratch` copying a cleaned rootfs (`len(.RootFS.Layers) == 1`), enforced by `scripts/verify-single-layer.sh` ([rationale](.agents/notes/implemented/architecture/2026-12-07-scratch-rootfs-over-multilayer-runtime.md)).
- **Never disrupt co-tenant GPUs.** Default container configuration binds a single target GPU (`BASALT_GPU=0` inside container visibility) and validates `CUDA_VISIBLE_DEVICES` / `NVIDIA_VISIBLE_DEVICES` isolation in `docker-compose.yml`.
- **Fail loudly on invalid configuration or corrupt packs.** Reject malformed environment overrides and truncated `.basalt` headers before invoking `basalt serve`.

## Before finishing a change

- Run `python3 -m pytest -q` and all three `node scripts/governance/verify-*.mjs` scripts.
- When changing `Dockerfile` or `scripts/`, rebuild the `linux/amd64` image and run `bash scripts/verify-single-layer.sh`.
- Prove each new or modified check fails on an invalid input before declaring it working.
- Update `README.md`, `docs/`, and the owning Agent Note in the same change as the behavior.

## Editing these instructions

`CLAUDE.md` imports this file (`@AGENTS.md`); edit `AGENTS.md`. Keep each rule concise and link its home.

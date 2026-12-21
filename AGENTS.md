# AGENTS.md

`Qwen4-35B-A3B-Q4_K_M` ships a **zero-Python, pure C++20** upstream Anthropic Messages API server (`qwen4-gateway`, single API key, zero external libraries beyond `pthread`), complete vendored C++/CUDA `Basalt-Ada` engine source (`engine/`), Colab L4 + Cloudflare Tunnel watchdog, and single-layer NVIDIA Ada Lovelace (`sm_89`) Docker image. Read [docs/architecture.md](docs/architecture.md) before changing `cpp/`, `engine/`, `Dockerfile`, or `scripts/`; follow [docs/AGENTS.md](docs/AGENTS.md) when writing documentation.

## Repository layout

```text
cpp/include/qwen4/ C++20 headers (JSON, SHA-256, BASALTMF v2 & BPE decoder, presets, Qwen4 protocol, Basalt IPC, HTTP server)
cpp/src/           C++20 implementation and `qwen4-gateway` CLI entrypoint
cpp/tests/         C++20 unit/integration tests and mock `basalt --serve` worker binary
engine/            vendored complete C++/CUDA `Basalt-Ada` inference engine source (zero Python; compiles `sm_89` `qwen4exp`)
profiles/          calibrated hot-expert placement profile (qwen4exp-40x256.prof)
scripts/           container entrypoint, Colab L4 tunnel + watchdog script, single-layer verifier, governance gates
docs/              current-state architecture, configuration, benchmark results, and deployment cookbooks
.agents/notes/     decision records: why, and what was rejected (.agents/notes/README.md)
```

## Commands

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j4
ctest --test-dir build --output-on-failure -V
docker buildx build --platform linux/amd64 --target runtime -t qwen4-basalt:sm89 .
bash scripts/verify-single-layer.sh qwen4-basalt:sm89
node scripts/governance/verify-doc-budgets.mjs
node scripts/governance/verify-agent-notes.mjs
node scripts/governance/verify-md-links.mjs
```

## Before designing a change

- **Search decision memory first.** `rg -l -i "<module or concept>" .agents/notes/{implemented,rejected,proposed} | xargs head -n 3`, then read matching notes. Never re-propose a rejected option without new evidence that beats its recorded reason ([format](.agents/notes/README.md)).
- **Zero-Python runtime invariant.** Do not reintroduce Python files, virtualenvs, or `serve/` into `cpp/`, `engine/`, `Dockerfile`, or `scripts/verify-single-layer.sh` ([rationale](.agents/notes/implemented/architecture/2026-12-20-cpp20-zero-python-anthropic-gateway-and-colab-pool.md)).
- **Single-upstream focus.** Multi-backend routing, user billing, and multi-key management belong in the caller's upper-layer gateway; keep `qwen4-gateway` a lean, zero-dependency single-key Anthropic upstream node.
- **Test real wire protocols.** Test `BASALTMF` v2 binary headers, Qwen4 `<think>`/`<tool_call>` parsing, Anthropic SSE streaming, and static API key auth against real C++ mock stdio workers and loopback TCP sockets.

## Conventions

- **One home per fact.** State a rule once in its owning document and link to it elsewhere ([tiers](docs/AGENTS.md)).
- **Docs describe the current system; notes hold the why.** Rationale and rejected alternatives belong in an [Agent Note](.agents/notes/README.md), not in `docs/` or code comments.
- **Default to no comments.** Prefer self-explanatory names and types; keep only external quirks, public headers, and one-line links to an owning note.
- **Extend hardware presets through `preset_registry()`.** Register new GPU presets in `cpp/src/presets.cpp`; never scatter GPU-model branches across `basalt_engine.cpp` or `main.cpp`.
- **Single-layer image invariant.** Both `runtime` and `all-in-one` targets in `Dockerfile` must terminate in `FROM scratch` (`len(.RootFS.Layers) == 1`), enforced by `scripts/verify-single-layer.sh` ([rationale](.agents/notes/implemented/architecture/2026-12-07-scratch-rootfs-over-multilayer-runtime.md)).
- **Never disrupt co-tenant GPUs.** Default container configuration binds a single target GPU (`BASALT_GPU=0` inside container visibility) and validates `HOST_GPU_ID` isolation in `docker-compose.yml`.
- **Fail loudly on invalid configuration or corrupt packs.** Reject malformed environment overrides, invalid `parallel > 1` KV modes, and corrupt `.basalt` SHA-256 headers before spawning `bin/basalt`.

## Before finishing a change

- Run `ctest --test-dir build --output-on-failure -V` and all three `node scripts/governance/verify-*.mjs` scripts.
- When changing `Dockerfile` or `scripts/`, rebuild the `linux/amd64` image and run `bash scripts/verify-single-layer.sh`.
- Update `README.md`, `docs/`, and the owning Agent Note in the same change as the behavior.

## Editing these instructions

`CLAUDE.md` imports this file (`@AGENTS.md`); edit `AGENTS.md`. Keep each rule concise and link its home.

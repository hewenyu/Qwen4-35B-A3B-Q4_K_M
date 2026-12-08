# Contributing

Contributions to `Qwen4-35B-A3B-Q4_K_M` are welcome. Follow the repository conventions in [AGENTS.md](AGENTS.md) and documentation standards in [docs/AGENTS.md](docs/AGENTS.md).

## Development workflow

1. Search decision records under `.agents/notes/` before changing architecture, presets, or Dockerfile targets:
   ```sh
   rg -l -i "<topic>" .agents/notes/{implemented,rejected,proposed} | xargs head -n 3
   ```
2. Add or update unit tests in `tests/` for every change in `src/qwen4_basalt/`.
3. Run the local verification suite:
   ```sh
   uv run --with pytest pytest -v
   node scripts/governance/verify-doc-budgets.mjs
   node scripts/governance/verify-agent-notes.mjs
   node scripts/governance/verify-md-links.mjs
   ```
4. If modifying `Dockerfile` or `scripts/`, build the `linux/amd64` image and verify the single-layer invariant:
   ```sh
   docker buildx build --platform linux/amd64 --target runtime --load -t qwen4-basalt:sm89 .
   bash scripts/verify-single-layer.sh qwen4-basalt:sm89
   ```
5. Record non-trivial design choices (with rejected alternatives) in `.agents/notes/implemented/` in the same pull request.

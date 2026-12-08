## Summary

- What changed and what entry path verifies it.

## Decision record

- Owning Agent Note under `.agents/notes/` (or state why this change is mechanical/local).

## Verification

- [ ] `uv run --with pytest pytest -v`
- [ ] `node scripts/governance/verify-doc-budgets.mjs`
- [ ] `node scripts/governance/verify-agent-notes.mjs`
- [ ] `node scripts/governance/verify-md-links.mjs`
- [ ] `bash scripts/verify-single-layer.sh` (when `Dockerfile` or `scripts/` changed)

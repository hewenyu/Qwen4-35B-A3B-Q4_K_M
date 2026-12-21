## Summary

- What changed and what entry path verifies it.

## Decision record

- Owning Agent Note under `.agents/notes/` (or state why this change is mechanical/local).

## Verification

- [ ] `make test` (`cmake` C++20 release build + `ctest --test-dir build --output-on-failure -V`)
- [ ] `node scripts/governance/verify-doc-budgets.mjs`
- [ ] `node scripts/governance/verify-agent-notes.mjs`
- [ ] `node scripts/governance/verify-md-links.mjs`
- [ ] `bash scripts/verify-single-layer.sh` (when `Dockerfile` or `scripts/` changed)

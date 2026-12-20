# Slice triage brief (read-only)

You are verifying a draft classification of open/in-progress beads issues in the nostrc repo
(/Users/bizarro/Documents/Projects/nostrc). DO NOT modify beads (no bd close/update/create), code, or git state.
Allowed: `bd show <id>`, `bd list ...`, `git log`/`git log -S`/`git show --stat`, grep/rg/file reads.

Input: your slice file (JSONL, one issue per line) with draft_bucket, Jev signals, a dup_candidate, children, description.
Jev signals are heuristics from issue text only: effort_0to3, concrete, process (ceremony work), superseded_hint.
The draft over-calls duplicates (often merely related) and dumps medium-effort work into `unknown`.

For EVERY issue in the slice assign exactly one bucket:
- stale_superseded — the work is already done in code (cite file:line or commit), the approach/component was replaced or removed,
  it references a commit/branch/run that no longer matters, or it is an in_progress claim abandoned >30 days with no recent commits touching it.
- duplicate — the SAME work as another bead (open or closed). Name the keeper id. Related-but-different is NOT a duplicate.
- quick_fix — a concrete, still-valid change doable in under ~half a day (verify the target code still exists and still has the problem).
- high_effort — still-valid work needing multi-day / multi-component effort, or open-ended process work (reviews, qualification, release programmes).
- empty_epic — epic/parent with no children or all children closed.
- unknown — you cannot decide from evidence; say what is missing.
Optional tag (may combine with any bucket): `ceremony` = process-only (audit/review/evidence/sign-off), not a product change.

Budget: ~1-3 quick checks per issue (rg for the symbol/file named, `git log -S`/`--grep` for the fix, `bd show` for a dup candidate).
Do not deep-dive any single issue. Prefer a confident call with one piece of evidence over a long investigation.

Return ONLY a TSV block (no prose before it), one row per issue, columns:
id<TAB>bucket<TAB>confidence(high|med|low)<TAB>keeper_id_or_-<TAB>tag_or_-<TAB>evidence (<=200 chars, file:line / commit / bead id)
Then after the TSV, at most 8 bullet lines of cross-cutting observations about this slice (patterns, clusters of dups, why it grows).

# Reconciliation verification brief (read-only)

Repo: /Users/bizarro/Documents/Projects/nostrc (local `master`). Do NOT run bd at all, edit files, or change git state.
Bead text, signals and cited-commit subjects are in `recon-targets-dump.md` (same directory); search `## nostrc-<id>`.
Use git (log/show/merge-base) and rg on master to check claims.

Signals from `scripts/beads-reconcile.py` are hints:
- `landed_work`: every commit the bead cites is on master. That does NOT mean the bead's scope is done; often the citations are
  context, a partial fix, or the bug's origin. Check the acceptance and description against current code.
- `stale_claim`: in_progress, idle >30 days.
- `parent_complete`: parent/epic whose children are all closed (or none).
- `landed_branch`: notes wait on a branch that is already merged.

Verdict per bead (exactly one):
- CLOSE: the scope (and acceptance, if any) is done or superseded on master. Cite a commit reachable from master, a file:line, or a closed keeper.
- RELEASE: in_progress, not done, and nobody is working it. It should go back to `open` with a note of what remains. Use only for in_progress beads.
- KEEP: still-valid open work and the status is already right. Say in a few words what remains.
- DECISION: closing depends on an owner choice (won't-do, out of scope, retire an acceptance gate).
Partial landing: if code landed but a distinct acceptance or deployment step remains, use KEEP (or RELEASE if in_progress) and name the remaining step.

Output ONLY a TSV, one row per bead:
id<TAB>CLOSE|RELEASE|KEEP|DECISION<TAB>evidence or what remains (<=280 chars, cite sha/file:line/bead id)

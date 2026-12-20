# Stale-bead verification brief (read-only)

Repo: /Users/bizarro/Documents/Projects/nostrc (local `master`; remote is not authoritative).
Do NOT run bd writes (close/update/create/comment), edit files, or change git state.
Allowed: `bd --readonly show <id>`, `git log/show/branch --contains/merge-base --is-ancestor`, rg, reading files.

Each bead below was triaged as stale/superseded. For each one, decide:
- CLOSE: you found concrete proof that the bead's scope is done or superseded. That means a commit reachable from `master`
  (`git merge-base --is-ancestor <sha> master`), current code on master that shows the fix (file:line), or a closed keeper
  bead whose scope covers this one. Note that the bead's notes claiming something are NOT proof; check the code or git.
- KEEP: proof is missing, or part of the scope is clearly still undone. Say what remains.
- DECISION: closing depends on an owner choice (out-of-scope / won't-do / policy), not on evidence.

AGENTS.md rule: a close reason must cite a reachable commit, a duplicate keeper id, or a recorded supersession decision.

Output ONLY a TSV, one row per bead:
id<TAB>CLOSE|KEEP|DECISION<TAB>close_reason_or_what_remains (<=300 chars, cite sha/file:line/bead id)

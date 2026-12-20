# Duplicate-pair verification brief (read-only)

Repo: /Users/bizarro/Documents/Projects/nostrc (local `master`).
Do NOT run bd writes, edit files, or change git state. Allowed: `bd --readonly show <id>`, git log/show/merge-base, rg, reading files.

Each row is `candidate -> keeper`. The triage judged the candidate a duplicate of the keeper. For each pair, read BOTH beads in full and decide:
- DUP: the same defect or work. The keeper's scope covers everything the candidate asks for. If the keeper is closed, check that
  its fix is on master (`git merge-base --is-ancestor`, or the code) and that the candidate does not describe the problem
  recurring AFTER that fix landed.
- DUP_ABSORB: the same core work, but the candidate carries a detail the keeper lacks (an extra failing test, a platform, a stack).
  Close it as a duplicate, and give a one-line note to add to the keeper so nothing is lost.
- REVERSE: same work, but the candidate is the better keeper (more complete or still active while the keeper is weaker). Say why.
- REGRESSION: the keeper is closed and fixed, but the candidate shows the failure again after that fix. It is not a duplicate; the keeper should be reopened or the candidate kept.
- DISTINCT: related but different work. Keep both open.

Output ONLY a TSV, one row per pair:
candidate<TAB>keeper<TAB>DUP|DUP_ABSORB|REVERSE|REGRESSION|DISTINCT<TAB>evidence (<=250 chars)<TAB>keeper_note_or_-

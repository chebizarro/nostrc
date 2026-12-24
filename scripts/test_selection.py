"""Dependency-selection policy, Git ranges and receipts (stdlib only).

Build realization/execution belongs to test_selection_realization, not this module.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import subprocess
import tempfile
from collections import deque

import test_selection_subset as subset
import test_selection_macos_nip5f_tcp as macos_tcp

SCHEMA_VERSION = 1
ID = re.compile(r"[a-z0-9_]+(?:\.[a-z0-9_]+)*\Z")
SEMVER = re.compile(r"(0|[1-9]\d*)\.(0|[1-9]\d*)\.(0|[1-9]\d*)(?:-([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?(?:\+([0-9A-Za-z-]+(?:\.[0-9A-Za-z-]+)*))?\Z")
OUTCOMES = frozenset({"passed", "failed", "cancelled", "missing", "unexpected_skip", "expected_incompatibility", "quarantined_failure", "advisory_failure", "not_applicable"})


class LegacyCommandExit(RuntimeError):
    def __init__(self, code, program, log):
        self.code = code
        super().__init__(f"command exited {code}: {program}; log={log}")


class ContractError(ValueError):
    """Malformed/uninterpretable contract; CLI exit 2."""


class CheckFailure(ValueError):
    """Interpretable contract failed verification; CLI exit 1."""


def require(condition, message):
    if not condition:
        raise ContractError(message)


def canonical(value):
    return json.dumps(value, sort_keys=True, ensure_ascii=True, separators=(",", ":"), allow_nan=False).encode("ascii")


def digest(value):
    return hashlib.sha256(canonical(value)).hexdigest()


NONMEMBER_PROFILE = "groundhog.linux.sanitizers"
NONMEMBER_AUTHORITY = "reviewed_diagnostic_nonmembers_v1"
NONMEMBER_ID = "groundhog_sanitizers_nonmembers"
NONMEMBER_BINDING_KEYS = {"source_identity", "inventory_hash", "profile_id", "profile_hash",
                "profile_fingerprint", "phase_context_hash", "configuration",
                "registration_hash", "descriptors_hash", "generation_hash", "toolchain_hash"}


def _nonmember_names(value):
    return (isinstance(value, list) and bool(value)
            and all(isinstance(n, str) and n and "\x00" not in n for n in value)
            and value == sorted(set(value)))


def diagnostic_nonmember_contracts(policy):
    records = policy.get("diagnostic_nonmembers", {})
    if not isinstance(records, dict) or set(records) - {NONMEMBER_PROFILE}:
        raise ValueError("unsupported diagnostic nonmember profile")
    for profile_id, record in records.items():
        if (not isinstance(record, dict)
                or set(record) != {"schema_version", "profile_hash", "registrations", "required_closure", "review"}
                or type(record.get("schema_version")) is not int or record["schema_version"] != 1
                or profile_id not in policy.get("profiles", {})
                or record["profile_hash"] != digest(policy["profiles"][profile_id])
                or not _nonmember_names(record["registrations"]) or not _nonmember_names(record["required_closure"])
                or set(record["registrations"]) & set(record["required_closure"])):
            raise ValueError("malformed/stale diagnostic nonmember contract")
        review = record["review"]
        if (not isinstance(review, dict) or set(review) != {"source_sha", "post_audit_sha256"}
                or not re.fullmatch(r"[0-9a-f]{40}", str(review.get("source_sha")))
                or not re.fullmatch(r"[0-9a-f]{64}", str(review.get("post_audit_sha256")))):
            raise ValueError("invalid diagnostic nonmember review provenance")
    return records


def validate_nonmember_record(record, contract, identities):
    """Check accounting at the receipt boundary; execution also checks fresh CTest."""
    keys = set(contract) | {"id", "profile", "status", "authority", "target_ids", "audit_build_targets", "binding"}
    if (not isinstance(record, dict) or set(record) != keys
            or any(record.get(k) != v for k, v in contract.items())
            or record.get("id") != NONMEMBER_ID or record.get("profile") != NONMEMBER_PROFILE
            or record.get("status") != "not_executed" or record.get("authority") != NONMEMBER_AUTHORITY
            or not isinstance(record.get("binding"), dict) or set(record["binding"]) != NONMEMBER_BINDING_KEYS):
        raise ValueError("missing/mismatched diagnostic nonmember accounting")
    binding = record["binding"]
    if binding["profile_id"] != NONMEMBER_PROFILE or binding["profile_hash"] != contract["profile_hash"]:
        raise ValueError("diagnostic nonmember profile mismatch")
    for key in NONMEMBER_BINDING_KEYS - {"source_identity", "profile_id", "configuration"}:
        if not re.fullmatch(r"[0-9a-f]{64}", str(binding[key])):
            raise ValueError("invalid diagnostic nonmember binding: " + key)
    if not isinstance(binding["configuration"], str):
        raise ValueError("invalid diagnostic nonmember configuration")
    for key, expected in identities.items():
        if binding.get(key) != expected:
            raise ValueError("stale diagnostic nonmember binding: " + key)
    for key in ("target_ids", "audit_build_targets"):
        # Script-only nonmembers can have no compiled target.
        value = record[key]
        if not isinstance(value, list) or any(not isinstance(v, str) or not v for v in value) or value != sorted(set(value)):
            raise ValueError("invalid diagnostic nonmember targets")


COVERAGE_STATE_FIELDS = ("coverage_gaps", "physical_coverage_gaps", "rollout_prerequisites",
                         "enforcement_ready", "rollout_readiness")


def coverage_state(policy):
    """Separate only the reviewed W11 administrative prerequisite; never waive coverage."""
    require(isinstance(policy, dict), "coverage policy must be a map")
    gaps = policy.get("coverage_gaps", [])
    require(isinstance(gaps, list), "coverage_gaps must be a list")
    enforcement = policy.get("enforcement_ready", False)
    require(type(enforcement) is bool, "enforcement_ready must be an explicit boolean")
    technical, prerequisites, seen = [], [], set()
    for gap in gaps:
        if isinstance(gap, dict) and isinstance(gap.get("id"), str):
            require(gap["id"] not in seen, "duplicate coverage gap ID")
            seen.add(gap["id"])
        if not isinstance(gap, dict) or not ({"classification", "authority"} & gap.keys()):
            technical.append(gap)  # Untyped historical rows remain technical, including shadow_cutover.
            continue
        require(set(gap) == {"id", "reason", "tracking", "classification", "authority"}
                and gap.get("id") == "shadow_cutover"
                and gap.get("classification") == "administrative_rollout_prerequisite"
                and gap.get("authority") == "reviewed_shadow_cutover_v1"
                and gap.get("tracking") == "nostrc-0cfsg.5"
                and isinstance(gap.get("reason"), str) and bool(gap["reason"].strip()),
                "unreviewed/malformed administrative rollout prerequisite")
        prerequisites.append(gap)
    # Source job/matrix snapshots are not validation contracts. Their unresolved
    # obligations cannot disappear merely by deleting the human-readable row.
    jobs = policy.get("workflow_jobs", {})
    require(isinstance(jobs, dict), "workflow_jobs must be a map")
    technical_ids = {g.get("id") for g in technical if isinstance(g, dict)}
    for job, record in jobs.items():
        require(isinstance(record, dict), f"malformed workflow job contract: {job}")
        gap = record.get("coverage_gap")
        require(not gap or (isinstance(gap, str) and gap in technical_ids),
                f"workflow job has an untracked technical coverage obligation: {job}")
        if gap:
            require(isinstance(record.get("unsupported_reason"), str)
                    and bool(record["unsupported_reason"].strip()),
                    f"workflow job lacks a concrete coverage remainder: {job}")
        else:
            require(isinstance(record.get("profiles"), list) and bool(record["profiles"])
                    and not record.get("unsupported_reason"),
                    f"workflow job has neither a supported contract nor a coverage obligation: {job}")
    return {"coverage_gaps": gaps, "physical_coverage_gaps": technical,
            "rollout_prerequisites": prerequisites, "enforcement_ready": enforcement,
            "rollout_readiness": {"schema_version": 1, "enforcement_ready": enforcement,
                "pending_prerequisite_ids": [g["id"] for g in prerequisites],
                "ready": enforcement and not gaps}}


def require_coverage_state(value, expected):
    require(isinstance(value, dict) and all(k in value for k in COVERAGE_STATE_FIELDS)
            and all(digest(value[k]) == digest(expected[k]) for k in COVERAGE_STATE_FIELDS),
            "missing/mismatched bound coverage and rollout readiness")


def require_rollout_ready(release, validation):
    """A physically complete shadow observation is not publication/cutover authority."""
    expected = coverage_state(release)
    require_coverage_state(release, expected)
    require_coverage_state(validation, expected)
    require(expected["rollout_readiness"]["ready"] is True
            and validation.get("complete_gate_eligible") is True,
            "rollout prerequisites/readiness do not authorize enforcement or publication")


def _nested_incomplete(value, *, rollout=False):
    """An optimistic wrapper cannot launder nested diagnostic evidence to release."""
    if isinstance(value, dict):
        if (("complete" in value and value["complete"] is not True) or value.get("partial_profiles")
                or ("complete_gate_eligible" in value and value["complete_gate_eligible"] is not True)
                or value.get("baseline_exclusions")
                or value.get("incomplete_lanes") or value.get("authority") == NONMEMBER_AUTHORITY
                or subset.marked(value) or value.get("receipt_kind") == "lane_failure_v1"
                or value.get('diagnostic_boundary') is not None):
            return True
        if rollout and (value.get("rollout_prerequisites") or
                ("rollout_readiness" in value and (not isinstance(value["rollout_readiness"], dict)
                 or value["rollout_readiness"].get("ready") is not True))):
            return True
        return any(_nested_incomplete(v, rollout=rollout) for v in value.values())
    return isinstance(value, list) and any(_nested_incomplete(v, rollout=rollout) for v in value)


def read_json(path):
    try:
        return json.loads(Path(path).read_text(), object_pairs_hook=_unique_object)
    except (OSError, ValueError) as exc:
        raise ContractError(f"cannot read JSON {path}: {exc}") from exc


def _unique_object(pairs):
    result = {}
    for key, value in pairs:
        require(key not in result, f"duplicate JSON key: {key}")
        result[key] = value
    return result


def write_json(path, value):
    """A killed writer must not leave an apparently complete receipt."""
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp = tempfile.mkstemp(prefix=f".{target.name}.", dir=target.parent)
    try:
        with os.fdopen(fd, "w") as stream:
            json.dump(value, stream, sort_keys=True, indent=2, ensure_ascii=True, allow_nan=False)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(tmp, target)
    finally:
        if os.path.exists(tmp):
            os.unlink(tmp)


def normalized_path(path):
    require(isinstance(path, str) and path and "\x00" not in path, "invalid repository path")
    require(not path.startswith("/") and all(p not in {"", ".", ".."} for p in path.split("/")), f"non-normalized path: {path!r}")
    return path


def _ids(value, known, description):
    require(isinstance(value, list) and all(isinstance(x, str) for x in value), f"{description}: expected string array")
    require(len(value) == len(set(value)), f"{description}: duplicate ID")
    require(not (set(value) - set(known)), f"{description}: unknown IDs {sorted(set(value) - set(known))}")


def validate_inventory(policy):
    require(isinstance(policy, dict) and type(policy.get("schema_version")) is int and policy["schema_version"] == 1, "unsupported inventory schema")
    for key in ("nodes", "profiles", "checks", "release_components"):
        require(isinstance(policy.get(key), dict), f"missing map: {key}")
        for ident, value in policy[key].items():
            # Canonical release IDs retain their public hyphens; internal IDs do not.
            pattern = r"[a-z0-9]+(?:-[a-z0-9]+)*" if key == "release_components" else ID.pattern
            require(isinstance(ident, str) and re.fullmatch(pattern, ident) and isinstance(value, dict), f"invalid {key} ID: {ident}")
    coverage_state(policy)
    if any('normal_execution' in profile for profile in policy.get('profiles', {}).values()):
        from test_selection_execution import validate_metadata as validate_normal_metadata
        validate_normal_metadata(policy)
    nodes, profiles, checks = (policy[k] for k in ("nodes", "profiles", "checks"))
    for ident, node in nodes.items():
        require(node.get("id", ident) == ident, f"node ID mismatch: {ident}")
        _ids(node.get("depends_on", []), nodes, f"{ident}.depends_on")
        _ids(node.get("build_depends_on", []), nodes, f"{ident}.build_depends_on")
        if node.get("build_depends_on"):
            require(bool(node.get("build_dependency_reason")), f"{ident}: build dependency rationale required")
        require(isinstance(node.get("owner_paths"), list) and node["owner_paths"], f"{ident}: missing owner_paths")
        for path in node["owner_paths"]:
            normalized_path(path.rstrip("/"))
        if node.get("depends_on"):
            require(bool(node.get("rationale")), f"{ident}: dependency rationale required")
    _validate_cycles(nodes)
    require(isinstance(policy.get("path_rules"), list), "missing path_rules")
    effects = {}
    for rule in policy["path_rules"]:
        require(isinstance(rule, dict) and (("exact" in rule) != ("prefix" in rule)), "rule needs exactly one exact/prefix")
        path = rule.get("exact", rule.get("prefix")).rstrip("/")
        normalized_path(path)
        require(rule.get("effect") in {"impact", "global", "non_execution"} and bool(rule.get("reason")), f"invalid rule: {path}")
        _ids(rule.get("nodes", []), nodes, f"rule {path}")
        require(rule["nodes"] or rule["effect"] != "impact", f"impact rule has no owner: {path}")
        require(path not in effects or effects[path] == rule["effect"], f"contradictory equal-specificity effects: {path}")
        effects[path] = rule["effect"]
    for ident, profile in profiles.items():
        for key in ("platform", "architecture", "compiler", "build_type", "instrumentation", "source_dir", "setup", "local_availability"):
            require(isinstance(profile.get(key), str) and profile[key], f"{ident}: missing {key}")
        require(isinstance(profile.get("configure_args"), list) and all(isinstance(x, str) for x in profile["configure_args"]), f"{ident}: configure_args")
        require(isinstance(profile.get("environment"), dict) and all(isinstance(k, str) and isinstance(v, str) for k, v in profile["environment"].items()), f"{ident}: environment")
        require(isinstance(profile.get("capabilities"), list), f"{ident}: capabilities")
        contexts = profile.get('contexts', ['local', 'ci', 'release'])
        require(isinstance(contexts, list) and contexts and len(contexts) == len(set(contexts))
                and all(x in {'local', 'ci', 'release'} for x in contexts), f'{ident}: invalid contexts')
        if profile.get('execution_domain') == 'prepared_peer_linux_v1':
            require(contexts == ['local'], f'{ident}: prepared runtime is local-only')
        if any(key in profile for key in ("phase_environments", "sanitizer_compatibility", "build_parallelism", "test_parallelism", "host_system")):
            from test_selection_realization import RealizationError, validate_phase_profile
            try:
                validate_phase_profile(profile)
            except RealizationError as exc:
                raise ContractError(f"{ident}: {exc}") from exc
    claimed = {}
    for ident, check in checks.items():
        _ids(check.get("nodes", []), nodes, f"{ident}.nodes")
        _ids(check.get("build_only_nodes", []), nodes, f"{ident}.build_only_nodes")
        require(set(check.get("build_only_nodes", [])) <= set(check.get("nodes", [])), f"{ident}: build-only nodes must be declared inputs")
        if check.get("build_only_nodes"):
            require(bool(check.get("build_dependency_reason")), f"{ident}: build-only rationale required")
        _ids(check.get("profiles", []), profiles, f"{ident}.profiles")
        require(check.get("nodes") and check.get("profiles"), f"{ident}: empty ownership/profiles")
        require(check.get("kind") in {"ctest", "command", "build_contract"}, f"{ident}: invalid kind")
        require(check.get("cost") in {"ordinary", "expensive"} and check.get("requirement") in {"blocking", "advisory"}, f"{ident}: invalid gating")
        if "build_scope" in check:
            require(check["kind"] == "build_contract" and check["build_scope"] == "default"
                    and check.get("build_targets") == [], f"{ident}: invalid default build scope")
        expected = check.get("expected_outcome", "pass")
        require(expected == "pass" or (isinstance(expected, dict) and expected.get("case") == "mdk09_incompatibility" and expected.get("exit_code") == 77), f"{ident}: unsupported expected exception")
        if check["kind"] == "ctest":
            inputs = check.get("runtime_inputs", [])
            require(isinstance(inputs, list) and all(isinstance(x, str) and x and "\x00" not in x for x in inputs)
                    and len(inputs) == len(set(inputs)), f"{ident}: invalid runtime_inputs")
            membership = check.get("ctest_tests")
            require(isinstance(membership, dict) and set(membership) == set(check["profiles"]), f"{ident}: exact per-profile CTest membership required")
            for profile, names in membership.items():
                require(isinstance(names, list) and names and all(isinstance(x, str) and x for x in names) and len(names) == len(set(names)), f"{ident}: empty/duplicate execution")
                for name in names:
                    require((profile, name) not in claimed, f"multiply claimed primary: {profile}/{name}")
                    claimed[profile, name] = ident
        else:
            require(isinstance(check.get("command"), list) and check["command"] and all(isinstance(x, str) and x and "\x00" not in x for x in check["command"]), f"{ident}: argument-array command required")
            require(isinstance(check.get("working_directory"), str) and check["working_directory"], f"{ident}: working_directory required")
            require(isinstance(check.get("environment"), dict) and all(isinstance(k, str) and k and "=" not in k and isinstance(v, str) and "\x00" not in k + v for k, v in check["environment"].items()), f"{ident}: environment required")
            for field in ("runtime_inputs", "build_targets", "requires", "required_evidence"):
                values = check.get(field, [])
                require(isinstance(values, list) and all(isinstance(x, str) and x and "\x00" not in x for x in values) and len(values) == len(set(values)), f"{ident}: invalid {field}")
            require(expected == "pass", f"{ident}: non-CTest exceptions are unsupported")
    require(isinstance(policy.get("test_overrides", []), list), "invalid test_overrides")
    for alias, members in policy.get("aliases", {}).items():
        require(ID.fullmatch(alias) is not None, "invalid alias")
        _ids(members, checks, f"alias {alias}")
    try:
        diagnostic_nonmember_contracts(policy)
        subset.active_contracts(policy)
    except ValueError as exc:
        raise ContractError(str(exc)) from exc
    return policy


def _validate_cycles(nodes):
    # Tarjan SCCs: only explicitly named conservative groups permit cycles.
    index, low, stack, active = {}, {}, [], set()

    def visit(node):
        index[node] = low[node] = len(index)
        stack.append(node)
        active.add(node)
        for dep in nodes[node].get("depends_on", []):
            if dep not in index:
                visit(dep)
                low[node] = min(low[node], low[dep])
            elif dep in active:
                low[node] = min(low[node], index[dep])
        if low[node] == index[node]:
            group = []
            while True:
                member = stack.pop()
                active.remove(member)
                group.append(member)
                if member == node:
                    break
            if len(group) > 1 or node in nodes[node].get("depends_on", []):
                names = {nodes[m].get("conservative_group") for m in group}
                require(len(names) == 1 and None not in names and all(nodes[m].get("conservative") for m in group), f"undeclared impact cycle: {sorted(group)}")

    for node in sorted(nodes):
        if node not in index:
            visit(node)


def load_inventory(path):
    return validate_inventory(read_json(path))


def classify(policy, path, executable=False):
    normalized_path(path)
    matches = []
    for rule in policy["path_rules"]:
        root = rule.get("exact", rule.get("prefix")).rstrip("/")
        if path == root or ("prefix" in rule and path.startswith(root + "/")):
            matches.append((len(root), rule))
    if not matches:
        return {"path": path, "effect": "global", "nodes": [], "reason": "unclassified path", "unclassified": True}
    size = max(m[0] for m in matches)
    rules = [r for n, r in matches if n == size]
    effect = rules[0]["effect"]
    if effect == "non_execution":
        # Analysis probe scripts are retained documentation evidence, not gate inputs.
        probe_evidence = (any(r.get("prefix") == "docs/analysis" for r in rules)
                          and re.fullmatch(r"docs/analysis/[^/]+-probe-\d{4}-\d{2}-\d{2}/.+", path) is not None)
        triage_archive = (not executable and re.fullmatch(
            r"docs/investigations/beads-triage-2026-11-21/(?:final-buckets\.csv|results/[\w-]+\.tsv|slices/[\w-]+\.jsonl)",
            path) is not None)
        allowed = (path == "LICENSE" or path.startswith(".beads/") or triage_archive
                   or (path.startswith("docs/") and not executable
                       and PurePosixPath(path).suffix in {
                           ".md", ".rst", ".txt", ".png", ".jpg", ".jpeg", ".gif", ".svg", ".webp"})
                   or probe_evidence)
        if not allowed:
            return {"path": path, "effect": "global", "nodes": [], "reason": "non-documentation input under non-execution rule", "unclassified": True}
    return {"path": path, "effect": effect, "nodes": sorted({n for r in rules for n in r["nodes"]}), "reason": "; ".join(sorted({r["reason"] for r in rules})), "unclassified": False}


def impact_closure(policy, seeds):
    reverse = {node: [] for node in policy["nodes"]}
    for node, value in policy["nodes"].items():
        for dep in value.get("depends_on", []):
            reverse[dep].append(node)
    witnesses = {seed: [seed] for seed in sorted(seeds)}
    queue = deque(sorted(seeds))
    while queue:
        node = queue.popleft()
        for consumer in sorted(reverse[node]):
            if consumer not in witnesses:
                witnesses[consumer] = witnesses[node] + [consumer]
                queue.append(consumer)
    return witnesses


def omitted_context_profiles(policy, context):
    return [{'id': ident, 'profile_hash': digest(profile), 'context': context,
             'allowed_contexts': profile['contexts'], 'status': 'not_executed',
             'reason': 'profile is outside its explicitly admitted execution contexts'}
            for ident, profile in sorted(policy['profiles'].items())
            if context not in profile.get('contexts', ['local', 'ci', 'release'])]


def inventory_delta_profiles(policy, base_policies):
    """Check edits select those entries; profile edits broaden only those profiles.

    Ownership, selector policy and unknown metadata changes remain conservative.
    Both sides of changed/removed checks contribute profiles; lost profiles cannot
    be represented as successful execution of the remaining inventory.
    """
    if not base_policies:
        return set(), {}, set(), ["inventory changed without a trustworthy base inventory"]
    affected, changed_checks, full_profiles, reasons = set(), {}, set(), []
    for old in base_policies:
        changed_keys = {key for key in policy.keys() | old.keys() if policy.get(key) != old.get(key)}
        unsafe = changed_keys - {"checks", "profiles"}
        if unsafe:
            reasons.append("inventory ownership/policy changed: " + ", ".join(sorted(unsafe)))
        for key in ("checks", "profiles"):
            before, after = old[key], policy[key]
            for ident in before.keys() | after.keys():
                if before.get(ident) == after.get(ident):
                    continue
                if key == "profiles":
                    affected.add(ident)
                    full_profiles.add(ident)
                else:
                    previous, current = before.get(ident, {}), after.get(ident, {})
                    profiles = set(previous.get("profiles", [])) | set(current.get("profiles", []))
                    common_before = {k: v for k, v in previous.items() if k not in {"profiles", "ctest_tests"}}
                    common_after = {k: v for k, v in current.items() if k not in {"profiles", "ctest_tests"}}
                    changed = profiles if common_before != common_after else {
                        profile for profile in profiles
                        if (profile in previous.get("profiles", [])) != (profile in current.get("profiles", []))
                        or previous.get("ctest_tests", {}).get(profile) != current.get("ctest_tests", {}).get(profile)}
                    if ident in after:
                        changed_checks.setdefault(ident, set()).update(changed & set(current["profiles"]))
                        full_profiles.update(set(previous.get("profiles", [])) - set(current["profiles"]))
                    else:
                        full_profiles.update(previous["profiles"])
                    affected.update(changed)
    removed = affected - policy["profiles"].keys()
    if removed:
        reasons.append("inventory removed execution profiles: " + ", ".join(sorted(removed)))
    return affected & policy["profiles"].keys(), changed_checks, full_profiles & policy["profiles"].keys(), reasons


def make_plan(policy, changes, *, head, base=None, context="local", mode="affected", event=None, profiles=None, broadening=None, base_policies=None, source_identity=None):
    validate_inventory(policy)
    require(context in {"local", "ci", "release"} and mode in {"affected", "broad"}, "invalid context/mode")
    restriction = sorted(set(profiles or []))
    _ids(restriction, policy["profiles"], "profile restriction")
    omitted = omitted_context_profiles(policy, context)
    omitted_ids = {p['id'] for p in omitted}
    require(not (set(restriction) & omitted_ids), 'explicit profile is unsupported in requested context')
    reasons = list(broadening or [])
    if context == "release" and mode != "broad":
        reasons.append("release requires broad validation")
    classifications, seeds = [], set()
    records = sorted({canonical(c): c for c in changes}.values(), key=lambda c: canonical(c))
    inventory_changed = any("tests/selection/inventory.json" in (c.get("old_path"), c.get("new_path")) for c in records)
    metadata_profiles, metadata_checks, metadata_broad_profiles = set(), {}, set()
    if inventory_changed:
        metadata_profiles, metadata_checks, metadata_broad_profiles, metadata_reasons = inventory_delta_profiles(policy, base_policies)
        reasons.extend(metadata_reasons)
    for change in records:
        require(isinstance(change.get("status"), str) and change["status"], "missing changed status")
        for side in ("old_path", "new_path"):
            path = change.get(side)
            if path is None:
                continue
            if path == "tests/selection/inventory.json":
                owners = ["selection.operational"] if "selection.operational" in policy["nodes"] else []
                classifications.append({"path": path, "effect": "impact", "nodes": owners,
                                        "reason": "Inventory entry delta selects changed checks and changed/removed-entry profiles plus operational regressions.",
                                        "unclassified": False, "policy": "entry_delta"})
                seeds.update(owners)
                continue
            candidates = [("head", policy)]
            if side == "old_path":
                candidates += [(f"base:{i}", p) for i, p in enumerate(base_policies or [])]
            for origin, candidate in candidates:
                item = classify(candidate, path, executable=change.get("old_executable" if side == "old_path" else "executable", False))
                item["policy"] = origin
                classifications.append(item)
                seeds.update(item["nodes"])
                if item["effect"] == "global":
                    reasons.append(f"{path}: {item['reason']}")
                for node in item["nodes"]:
                    if node not in policy["nodes"]:
                        reasons.append(f"removed ownership node: {node}")
                    elif policy["nodes"][node].get("coverage_gap"):
                        reasons.append(f"{node}: {policy['nodes'][node]['coverage_gap']}")
    witnesses = impact_closure(policy, seeds & set(policy["nodes"]))
    effective = "broad" if mode == "broad" or reasons else "affected"
    selected, excluded, impacted_checks = [], [], set()
    for ident, check in sorted(policy["checks"].items()):
        if (set(check["nodes"]) - set(check.get("build_only_nodes", []))) & witnesses.keys():
            impacted_checks.add(ident)
        if effective == "broad" or ident in impacted_checks or ident in metadata_checks or metadata_broad_profiles.intersection(check["profiles"]):
            selected.append(ident)
        else:
            excluded.append({"check": ident, "reason": "unaffected"})
    lanes = []
    for profile, config in sorted(policy["profiles"].items()):
        members = [c for c in selected if profile in policy["checks"][c]["profiles"] and (
            effective == "broad" or profile in metadata_broad_profiles or profile in metadata_checks.get(c, set())
            or c in impacted_checks)]
        if members and profile not in omitted_ids and (not restriction or profile in restriction):
            lanes.append({"id": profile, "profile": profile, "profile_hash": digest(config), "checks": members})
    active = {c for lane in lanes for c in lane["checks"]}
    excluded += [{'check': c, 'reason': ('outside admitted execution context: ' + ','.join(sorted(set(policy['checks'][c]['profiles']) & omitted_ids))
                 if set(policy['checks'][c]['profiles']) & omitted_ids else 'outside explicit profile projection')}
                 for c in selected if c not in active]
    result = {"schema_version": 1, "context": context, "requested_mode": mode, "effective_mode": effective,
              "base": base, "head": head, "tested_sha": head, "event": event or {},
              "source_identity": source_identity or {"kind": "committed", "sha": head},
              "inventory_hash": digest(policy), "changes": records, "classifications": classifications,
              "broadening_reasons": sorted(set(reasons)), "metadata_affected_profiles": sorted(metadata_profiles),
              "metadata_broad_profiles": sorted(metadata_broad_profiles), "metadata_changed_checks": sorted(metadata_checks),
              "metadata_check_profiles": {k: sorted(v) for k, v in sorted(metadata_checks.items())}, "selected_checks": sorted(active),
              "excluded_checks": excluded, "witnesses": witnesses, "lanes": lanes,
              "expected_lane_ids": [lane["id"] for lane in lanes], "partial_profiles": restriction,
              **coverage_state(policy)}
    if omitted:
        result['omitted_profiles'] = omitted
    result["plan_id"] = digest(result)
    return result


def git(repo, *args, check=True):
    try:
        proc = subprocess.run(["git", "-c", "maintenance.autoDetach=false", "-c", "gc.autoDetach=false",
                               "-C", str(repo), *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except OSError as exc:
        raise ContractError(f"git unavailable: {exc}") from exc
    if check and proc.returncode:
        raise ContractError(f"git {' '.join(args)} failed: {os.fsdecode(proc.stderr).strip()}")
    return proc


def commit_sha(repo, revision):
    require(isinstance(revision, str) and revision and not revision.startswith("-"), "invalid revision")
    return os.fsdecode(git(repo, "rev-parse", "--verify", revision + "^{commit}").stdout).strip()


def zero_oid(value):
    return isinstance(value, str) and bool(value) and set(value) == {"0"}


def diff_records(repo, base, head):
    fields = git(repo, "diff", "--no-ext-diff", "--no-textconv", "--name-status", "-z", "--find-renames", base, head, "--").stdout.split(b"\0")
    require(fields.pop() == b"", "unterminated git diff")
    records, i = [], 0
    while i < len(fields):
        status = fields[i].decode("ascii")
        i += 1
        require(status and status[0] in "ACDMRTUXB", "invalid git diff status")
        count = 2 if status[0] in "RC" else 1
        require(i + count <= len(fields), "truncated git diff")
        paths = [os.fsdecode(p) for p in fields[i:i + count]]
        i += count
        old = paths[0] if status[0] != "A" else None
        new = paths[-1] if status[0] != "D" else None
        records.append({"status": status, "old_path": old, "new_path": new})
    return records


def git_plan(repo, policy, *, head, base=None, context="local", mode="affected", event=None, profiles=None, inventory_path="tests/selection/inventory.json"):
    events = event if isinstance(event, list) else [event or {"kind": "manual"}]
    reasons, ranges, identities = [], [], []
    head_sha = commit_sha(repo, head) if not zero_oid(head) else head
    deleted = zero_oid(head)
    for metadata in events:
        kind = metadata.get("kind", "manual")
        require(kind in {"manual", "local", "push", "pull_request", "merge_group", "release"}, "unknown event kind")
        if metadata.get("tested_sha"):
            require(commit_sha(repo, metadata["tested_sha"]) == head_sha, "event tested SHA mismatch")
        identities.append(metadata)
        if deleted:
            require(kind in {"local", "push"}, "deletion outside push context")
            continue
        if kind == "pull_request":
            require(all(isinstance(metadata.get(key), str) and metadata[key] for key in ("base_sha", "pr_head_sha", "tested_sha")), "PR requires base, PR head and tested merge identities")
        if kind == "merge_group":
            require(bool(metadata.get("base_sha")), "merge group requires event base SHA")
        if kind == "release":
            mode = "broad"
            require(context == "release", "release event requires release context")
        try:
            if kind == "pull_request":
                pr_head = commit_sha(repo, metadata["pr_head_sha"])
                endpoint = commit_sha(repo, metadata["base_sha"])
                merge_base = os.fsdecode(git(repo, "merge-base", endpoint, pr_head).stdout).strip()
                ranges.extend([(merge_base, pr_head), (endpoint, head_sha)])
            else:
                endpoint = metadata.get("base_sha", base)
                if zero_oid(endpoint):
                    default = metadata.get("default_branch")
                    if not default:
                        reasons.append("new branch has no available default-branch base")
                        continue
                    endpoint = os.fsdecode(git(repo, "merge-base", default, head_sha).stdout).strip()
                if endpoint:
                    ranges.append((commit_sha(repo, endpoint), head_sha))
                elif kind != "release":
                    reasons.append("no trustworthy base; broad validation")
        except (ContractError, KeyError) as exc:
            reasons.append(f"range unavailable; broad validation: {exc}")
    changes, old_policies = [], []
    for before, after in sorted(set(ranges)):
        records = diff_records(repo, before, after)
        old_modes = {}
        for entry in git(repo, "ls-tree", "-rz", before).stdout.split(b"\0"):
            if entry:
                meta, path = entry.split(b"\t", 1)
                old_modes[os.fsdecode(path)] = meta.split()[0]
        for record in records:
            record["old_executable"] = old_modes.get(record.get("old_path")) == b"100755"
            record["old_gitlink"] = old_modes.get(record.get("old_path")) == b"160000"
        changes.extend(records)
        if inventory_path != "tests/selection/inventory.json" and any(
                inventory_path in (c.get("old_path"), c.get("new_path")) for c in records):
            reasons.append("noncanonical inventory changed: broad validation")
        raw = git(repo, "show", f"{before}:{inventory_path}", check=False)
        if raw.returncode:
            if any(c.get("old_path") for c in changes):
                reasons.append("base inventory unavailable for old-path classification")
        else:
            try:
                old_policies.append(validate_inventory(json.loads(raw.stdout, object_pairs_hook=_unique_object)))
            except (ContractError, ValueError) as exc:
                reasons.append(f"base inventory uninterpretable: {exc}")
    # Git records executable docs and gitlinks without following symlinks.
    modes = {}
    if not deleted:
        for entry in git(repo, "ls-tree", "-rz", head_sha).stdout.split(b"\0"):
            if entry:
                meta, path = entry.split(b"\t", 1)
                modes[os.fsdecode(path)] = meta.split()[0]
    for record in changes:
        record["executable"] = modes.get(record.get("new_path")) == b"100755"
        record["gitlink"] = modes.get(record.get("new_path")) == b"160000"
    result = make_plan(policy, [] if deleted else changes, head=head_sha, base=base, context=context, mode=mode,
                       event=identities[0] if len(identities) == 1 else identities, profiles=profiles,
                       broadening=[] if deleted else reasons, base_policies=old_policies)
    if deleted:
        result.update({"deleted_ref": True, "lanes": [], "expected_lane_ids": [], "selected_checks": []})
        result.pop("plan_id")
        result["plan_id"] = digest(result)
    return result


def validate_plan(plan, policy):
    require(isinstance(plan, dict) and type(plan.get("schema_version")) is int and plan["schema_version"] == 1, "unsupported plan schema")
    expected = dict(plan)
    expected.pop("plan_id", None)
    require(plan.get("plan_id") == digest(expected), "plan identity hash mismatch")
    require(plan.get("inventory_hash") == digest(policy), "plan inventory mismatch")
    state = coverage_state(policy)
    require(digest(plan.get("coverage_gaps", [])) == digest(state["coverage_gaps"])
            and type(plan.get("enforcement_ready", False)) is bool
            and plan.get("enforcement_ready", False) is state["enforcement_ready"],
            "plan coverage/enforcement policy mismatch")
    if state["rollout_prerequisites"] or any(k in plan for k in
            ("physical_coverage_gaps", "rollout_prerequisites", "rollout_readiness")):
        require_coverage_state(plan, state)
    require(plan.get("source_identity", {}).get("sha") == plan.get("tested_sha") == plan.get("head"), "source/tested SHA mismatch")
    identity = plan["source_identity"]
    require(identity.get("kind") in {"committed", "dirty"}, "invalid source identity kind")
    require(identity["kind"] != "dirty" or bool(identity.get("snapshot_digest")), "dirty identity requires content digest")
    context = plan.get('context')
    if context is None and all('contexts' not in profile for profile in policy['profiles'].values()):
        context = 'local'  # Existing unrestricted schema-v1 plans predate context admission.
    require(context in {'local', 'ci', 'release'}, 'invalid plan context')
    require(plan.get('omitted_profiles', []) == omitted_context_profiles(policy, context),
            'omitted context/profile accounting mismatch')
    lanes = plan.get("lanes")
    require(isinstance(lanes, list), "missing lanes")
    seen = set()
    for lane in lanes:
        require(lane["id"] == lane["profile"] and lane["id"] not in seen, "duplicate/invalid lane")
        seen.add(lane["id"])
        require(lane["profile"] in policy["profiles"] and lane["profile_hash"] == digest(policy["profiles"][lane["profile"]]), "profile policy mismatch")
        require(context in policy['profiles'][lane['profile']].get('contexts', ['local', 'ci', 'release']),
                'lane profile is unsupported in plan context')
        _ids(lane["checks"], policy["checks"], "lane checks")
        require(all(lane["profile"] in policy["checks"][c]["profiles"] for c in lane["checks"]), "ineligible check/profile")
    require(sorted(seen) == plan.get("expected_lane_ids"), "expected lane identity mismatch")
    require(sorted({c for lane in lanes for c in lane["checks"]}) == plan.get("selected_checks"), "selected check accounting mismatch")
    return plan


def validate_phase_parallelism_evidence(profile, evidence, *, require_test=False,
                                       build_contracts=(), resolved_commands=None):
    if not any(key in profile for key in ("build_parallelism", "test_parallelism")):
        return None
    from test_selection_realization import authored_phase_parallelism
    expected = authored_phase_parallelism(profile)
    require(digest(evidence.get("execution_parallelism")) == digest(expected), "execution parallelism differs from authored profile")
    require(digest(evidence.get("phase_context", {}).get("execution_parallelism")) == digest(expected),
            "phase context parallelism differs from authored profile")
    commands = evidence.get("commands")
    require(isinstance(commands, list), "missing phase execution argv")

    def validate_command(command):
        require(isinstance(command, list) and command and all(isinstance(v, str) for v in command), "invalid phase execution argv")
        tool = Path(command[0]).name
        phase = "build" if tool == "cmake" and command[1:2] == ["--build"] else "test" if tool == "ctest" else None
        if phase is None:
            return None
        require(command.count("--parallel") == 1 and command[command.index("--parallel") + 1:command.index("--parallel") + 2] == [str(expected[phase])]
                and not any(v == "--" or v.startswith("--parallel=") or re.fullmatch(r"-j.*", v) for v in command),
                f"{phase} argv parallelism differs from authored profile")
        return phase

    phases = [validate_command(command) for command in commands]
    require(not require_test or "test" in phases, "missing actual CTest phase execution argv")
    for ident in build_contracts:
        argv = evidence.get("checks", {}).get(ident, {}).get("argv")
        require(validate_command(argv) == "build", f"missing physical build_contract argv: {ident}")
        if resolved_commands is not None:
            require(digest(argv) == digest(resolved_commands[ident]["argv"]),
                    f"build_contract argv differs from resolved spec: {ident}")
        require(argv in commands, f"missing global build_contract command identity: {ident}")
    return expected


def default_build_argv(profile, build, configuration):
    jobs = profile.get('build_parallelism', profile.get('parallelism', 1))
    require(type(jobs) is int and jobs > 0, 'invalid default build parallelism')
    command = ['cmake', '--build', build, '--parallel', str(jobs)]
    if configuration:
        command += ['--config', configuration]
    return command


def validate_default_build_evidence(profile, backend, checks, *, resolved=None):
    defaults = {ident: check for ident, check in checks.items() if check.get("build_scope") == "default"}
    if not defaults:
        require(not backend.get("default_build_required") and not backend.get("default_build_hash"), "unexpected default build evidence")
        return
    binding = backend.get("default_build_hash")
    require(backend.get("default_build_required") is True and isinstance(binding, str)
            and re.fullmatch(r"[a-f0-9]{64}", binding), "missing default build binding")
    audit = backend.get("input_audit", {})
    require(audit.get("default_build_required") is True and audit.get("default_build_hash") == binding,
            "default build audit identity mismatch")
    if resolved is not None:
        require(resolved.get("default_build_required") is True and resolved.get("default_build_hash") == binding,
                "default build resolved identity mismatch")
    prerequisite = audit.get("default_build_execution", {})
    process = prerequisite.get("process", {})
    build = backend.get("build_dir")
    require(backend.get('configuration') == backend.get('phase_context', {}).get('configuration')
            and ('build_type' not in profile or backend.get('configuration') == profile['build_type']),
            'default build configuration differs from authored profile/phase')
    require(isinstance(build, str) and Path(build).is_absolute(), "default build directory missing")
    command = process.get("argv", [])
    require(prerequisite.get("default_build_hash") == binding
            and prerequisite.get("profile_fingerprint") == backend.get("profile_fingerprint")
            and process.get("outcome") == "passed" and type(process.get("exit_code")) is int and process["exit_code"] == 0
            and process.get("environment_hash") == backend.get("phase_context", {}).get("environment_hashes", {}).get("build")
            and process.get("output_sha256") == prerequisite.get("log_sha256")
            and command == default_build_argv(profile, build, backend.get('configuration', '')),
            "physical default prerequisite build did not qualify")
    for ident, check in defaults.items():
        record = backend.get("checks", {}).get(ident)
        if record is None:  # eligible but unselected contracts still had full audits
            continue
        argv = record.get("argv", [])
        require(bool(argv) and Path(argv[0]).is_absolute() and Path(argv[0]).name == "cmake", "default build executable missing")
        expected = [arg.replace("{build}", build) for arg in check["command"]]
        expected[0] = argv[0]
        expected += ["--parallel", str(profile.get("build_parallelism", profile.get("parallelism", 1)))]
        status = record.get("process", {})
        require(record.get("build_scope") == "default" and record.get("default_build_hash") == binding
                and argv == expected and argv in backend.get("commands", [])
                and status.get("argv") == argv and status.get("environment_hash") == record.get("environment_hash")
                and status.get("output_sha256") == record.get("log_sha256")
                and type(status.get("exit_code")) is int and status["exit_code"] == record.get("exit_code")
                and status.get("outcome") == record.get("outcome"), "physical default build execution mismatch: " + ident)
        if resolved is not None:
            require(argv == resolved.get("command_executions", {}).get(ident, {}).get("argv"), "default build resolved argv changed")


def aggregate(policy, plan, receipts, *, complete=True, selection_conclusion=None, job_conclusions=None, repo=None):
    validate_plan(plan, policy)
    errors, visible, incomplete_lanes = [], [], []
    state = coverage_state(policy)
    if complete:
        try:
            require_coverage_state(plan, state)
        except ContractError as exc:
            errors.append(str(exc))
    if complete and state["physical_coverage_gaps"]:
        errors.append("inventory physical coverage cannot satisfy complete gate")
    if selection_conclusion != "success" and not (selection_conclusion is None and plan.get("context") == "local"):
        errors.append("selection job was not explicitly successful")
    if complete and (plan.get("partial_profiles") or plan["source_identity"].get("kind") != "committed"):
        errors.append("partial/dirty run cannot satisfy complete gate")
    expected = {lane["id"]: lane for lane in plan["lanes"]}
    subset_profiles = sorted({lane["profile"] for lane in plan["lanes"]} & subset.active_contracts(policy).keys())
    full_owned_profiles = subset.full_profiles(policy)
    seen = set()
    if job_conclusions is not None:
        require(isinstance(job_conclusions, dict), "malformed worker conclusions")
        if set(job_conclusions) != set(expected) or any(v != "success" for v in job_conclusions.values()):
            errors.append("selected worker job conclusions missing/skipped/failed/cancelled")
    elif complete and plan.get("context") == "ci":
        errors.append("complete CI aggregation requires independent worker job conclusions")
    quarantine = {}
    if repo is not None:
        raw = git(repo, "show", f"{plan['tested_sha']}:scripts/grotto-ci-quarantine.tsv", check=False)
        if raw.returncode == 0:
            for line in raw.stdout.decode().splitlines():
                if line and not line.startswith("#"):
                    parts = line.split("\t")
                    require(len(parts) == 3, "malformed named quarantine TSV")
                    quarantine[parts[0], parts[1]] = parts[2]
    for receipt in receipts:
        require(isinstance(receipt, dict) and type(receipt.get("schema_version")) is int and receipt["schema_version"] == 1, "malformed receipt")
        lane_id = receipt.get("lane_id")
        if lane_id in seen or lane_id not in expected:
            errors.append(f"duplicate/unexpected lane: {lane_id}")
            continue
        seen.add(lane_id)
        lane = expected[lane_id]
        if receipt.get('receipt_kind') == 'normal_execution_v1':
            try:
                from test_selection_execution import validate_receipt as validate_normal_receipt
                validate_normal_receipt(policy, plan, receipt)
                if coverage_state(receipt)['physical_coverage_gaps']:
                    incomplete_lanes.append(lane_id)
            except (OSError, RuntimeError, ValueError, KeyError, TypeError, AttributeError) as exc:
                errors.append(f'{lane_id}: normal execution did not qualify: {exc}')
            continue
        if receipt.get("receipt_kind") == "lane_failure_v1":
            failure = receipt.get("failure", {})
            errors.append(f"{lane_id}: lane failure at {failure.get('stage', 'unknown')}")
            visible.append({"lane": lane_id, "outcome": receipt.get("job_conclusion"),
                            "failure_stage": failure.get("stage"), "errors": failure.get("errors", []),
                            "input_audits": failure.get("input_audits", [])})
        for key in ("plan_id", "inventory_hash", "source_identity"):
            if receipt.get(key) != plan[key]:
                errors.append(f"{lane_id}: stale {key}")
        if receipt.get("profile") != lane["profile"] or receipt.get("profile_hash") != lane["profile_hash"] or not receipt.get("profile_fingerprint"):
            errors.append(f"{lane_id}: profile mismatch/missing fingerprint")
        for key, value in (("job_conclusion", "success"), ("registration_audit", "passed"), ("input_audit", "passed")):
            if receipt.get(key) != value:
                errors.append(f"{lane_id}: {key} did not pass")
        backend = receipt.get("backend_receipt", {})
        if complete:
            try:
                require_coverage_state(backend if backend else receipt, state)
                require("coverage_gaps" in receipt
                        and digest(receipt["coverage_gaps"]) == digest(state["coverage_gaps"]),
                        "receipt dropped coverage/rollout prerequisites")
                for key in COVERAGE_STATE_FIELDS:
                    if key in receipt:
                        require(digest(receipt[key]) == digest(state[key]), "receipt rollout state contradiction: " + key)
            except ContractError as exc:
                errors.append(f"{lane_id}: {exc}")
        profile = policy["profiles"][lane["profile"]]
        if any(key in profile for key in ("build_parallelism", "test_parallelism")):
            try:
                jobs = validate_phase_parallelism_evidence(profile, backend,
                    require_test=any(policy["checks"][ident]["kind"] == "ctest" for ident in lane["checks"]),
                    build_contracts=[ident for ident in lane["checks"] if policy["checks"][ident]["kind"] == "build_contract"])
                for ident in lane["checks"]:
                    if policy["checks"][ident]["kind"] == "build_contract":
                        require(digest(receipt.get("checks", {}).get(ident, {}).get("argv"))
                                == digest(backend.get("checks", {}).get(ident, {}).get("argv")),
                                f"receipt build_contract argv differs from backend: {ident}")
                require(digest(receipt.get("execution_parallelism")) == digest(jobs)
                        and digest(receipt.get("phase_context", {}).get("execution_parallelism")) == digest(jobs),
                        "receipt phase parallelism differs from authored profile")
            except (ValueError, KeyError, TypeError, AttributeError) as exc:
                errors.append(f"{lane_id}: phase parallelism did not qualify: {exc}")
        try:
            validate_default_build_evidence(profile, backend, {ident: check for ident, check in policy["checks"].items()
                if lane["profile"] in check["profiles"]})
            for ident in lane["checks"]:
                if policy["checks"][ident].get("build_scope") == "default":
                    require(receipt.get("checks", {}).get(ident) == backend.get("checks", {}).get(ident),
                            "default build outer/backend execution contradiction")
        except (ValueError, KeyError, TypeError, AttributeError) as exc:
            errors.append(f"{lane_id}: default build did not qualify: {exc}")
        if profile.get("execution_domain") == "prepared_peer_linux_v1":
            from test_selection_custody import CustodyError, validate_lifecycle
            try:
                validate_lifecycle(receipt.get("contained_lifecycle"), plan, lane["profile"], profile,
                                   receipt.get("profile_fingerprint"), evidence=receipt)
            except (CustodyError, KeyError, TypeError, ValueError) as exc:
                errors.append(f"{lane_id}: contained lifecycle did not qualify: {exc}")
            if complete:
                errors.append(f"{lane_id}: prepared contained route is diagnostic only; original image builds unexecuted")
        if (profile.get('execution_domain') == 'policy_controller_linux_v1'
                or 'namespace_policy_controller' in profile.get('capabilities', [])
                or 'namespace_policy_controller' in backend.get('required_capabilities', [])
                or 'policy_controller_runtime' in backend):
            try:
                from test_selection_policy import validate_runtime as validate_policy_runtime
                validate_policy_runtime(backend, plan, lane, profile)
            except (ImportError, ValueError, KeyError, TypeError) as exc:
                errors.append(f'{lane_id}: authored policy controller did not qualify: {exc}')
        if 'docker' in backend.get('required_capabilities', []) or 'mdk_runtime' in backend:
            try:
                from test_selection_mdk import validate_runtime as validate_mdk_runtime
                validate_mdk_runtime(backend, plan, lane, profile)
            except (ImportError, ValueError, OSError, KeyError, TypeError) as exc:
                errors.append(f'{lane_id}: original MDK runtime did not qualify: {exc}')
        required_caps = set(backend.get("required_capabilities", []))
        keyring_commands = [ident for ident in lane['checks'] if policy['checks'][ident]['kind'] != 'ctest'
                            and 'gnome_keyring' in policy['checks'][ident].get('requires', [])]
        if 'gnome_keyring' in required_caps or keyring_commands:
            keyring = backend.get('runtime_capability_evidence', {}).get('gnome_keyring', {})
            if ('gnome_keyring' not in profile.get('capabilities', [])
                    or keyring.get('executable') != 'gnome-keyring-daemon'
                    or not isinstance(keyring.get('path'), str) or not Path(keyring['path']).is_absolute()
                    or not isinstance(keyring.get('sha256'), str) or not re.fullmatch(r'[a-f0-9]{64}', keyring['sha256'])):
                errors.append(f'{lane_id}: gnome_keyring runtime executable evidence missing')
        if backend.get('keyring_runtime') is not None and profile.get('execution_domain') != 'prepared_peer_linux_v1':
            errors.append(f'{lane_id}: contained keyring setup cannot authorize an original native profile')
        if keyring_commands and (profile.get('execution_domain') != 'prepared_peer_linux_v1'
                or not isinstance(backend.get('keyring_runtime'), dict)
                or any('private_bus' not in policy['checks'][ident].get('requires', []) for ident in keyring_commands)):
            errors.append(f'{lane_id}: keyring command private bus/service contained custody missing')
        if "nak" in required_caps:
            nak = backend.get("runtime_capability_evidence", {}).get("nak", {})
            if ("nak" not in profile.get("capabilities", []) or nak.get('executable') != 'nak'
                    or not isinstance(nak.get('path'), str) or not Path(nak['path']).is_absolute()
                    or not isinstance(nak.get("sha256"), str) or not re.fullmatch(r"[a-f0-9]{64}", nak["sha256"])):
                errors.append(f"{lane_id}: nak runtime executable evidence missing")
            if lane['profile'] in {'groundhog.linux', 'grotto.linux'}:
                setup = nak.get('setup_receipt', {}).get('record', {})
                if (setup.get('kind') != 'ordinary_tool_setup_v1' or setup.get('setup_verified') is not True
                        or setup.get('scope') != 'executables_only_not_bus_display_or_profile_acceptance'
                        or setup.get('source_identity') != plan['source_identity']
                        or setup.get('workflow_sha') != plan['source_identity'].get('sha')
                        or setup.get('profile') != lane['profile'] or setup.get('plan_id') != plan['plan_id']
                        or setup.get('tools', {}).get('nak') != {k: v for k, v in nak.items() if k != 'setup_receipt'}):
                    errors.append(f'{lane_id}: ordinary nak setup receipt identity missing/mismatched')
        exclusions = receipt.get("baseline_exclusions", backend.get("baseline_exclusions", []))
        if not isinstance(exclusions, list):
            errors.append(f"{lane_id}: malformed baseline exclusions")
            exclusions = []
        if len(exclusions) > 1:
            errors.append(f"{lane_id}: duplicate/unapproved baseline exclusions")
        contract = diagnostic_nonmember_contracts(policy).get(lane["profile"])
        if contract is not None:
            try:
                _validate_nonmember_receipt(receipt, backend, exclusions, contract, plan, lane, profile)
            except (ValueError, KeyError, TypeError) as exc:
                errors.append(f"{lane_id}: diagnostic nonmember evidence did not qualify: {exc}")
        subset_contract = subset.active_contracts(policy).get(lane["profile"])
        try:
            if subset_contract is not None:
                subset.validate_receipt(receipt, backend, exclusions, subset_contract, plan, lane, profile,
                                        checks={ident: policy['checks'][ident] for ident in lane['checks']})
            else:
                subset.validate_nested(receipt, None)
                require(lane["profile"] in full_owned_profiles
                        or (subset.FULL_FIELD not in receipt and subset.FULL_FIELD not in backend),
                        "full ownership evidence on undeclared profile")
                if lane["profile"] in full_owned_profiles:
                    subset.validate_full_receipt(receipt, backend, plan, lane, profile,
                        checks={ident: policy['checks'][ident] for ident in lane['checks']})
        except (ValueError, KeyError, TypeError, AttributeError) as exc:
            errors.append(f"{lane_id}: ordinary subset evidence did not qualify: {exc}")
        for exclusion in exclusions:
            if isinstance(exclusion, dict) and exclusion.get("authority") == subset.AUTHORITY:
                if subset_contract is None:
                    errors.append(f"{lane_id}: unsupported ordinary subset profile")
                continue
            if isinstance(exclusion, dict) and exclusion.get("authority") == NONMEMBER_AUTHORITY:
                if contract is None:
                    errors.append(f"{lane_id}: unsupported diagnostic nonmember profile")
                continue
            if isinstance(exclusion, dict) and exclusion.get("authority") == macos_tcp.AUTHORITY:
                # Separate exact authority; the libgo record below stays immutable.
                try:
                    macos_tcp.validate_receipt_record(exclusion, policy, lane["profile"])
                except macos_tcp.ApplicabilityError as exc:
                    errors.append(f"{lane_id}: {exc}")
                continue
            known = next((g for g in policy.get("coverage_gaps", []) if g.get("id") == "libgo_macos_asan_stress_exclusion"), None)
            if (not isinstance(exclusion, dict) or known is None
                    or lane["profile"] != "libgo.macos.asan"
                    or exclusion.get("id") != "libgo_macos_asan_stress_exclusion"
                    or exclusion.get("profile") != lane["profile"]
                    or exclusion.get("registrations") != ["GoChannelStressTest"]
                    or exclusion.get("status") != "not_executed"
                    or exclusion.get("authority") != "existing_workflow_baseline"
                    or any(exclusion.get(k) != v for k, v in known.items())
                    or set(exclusion) != set(known) | {"status", "authority", "target_ids", "audit_build_targets"}
                    or exclusion.get("audit_build_targets") != ["go_channel_stress_test"]
                    or not isinstance(exclusion.get("target_ids"), list) or len(exclusion["target_ids"]) != 1
                    or any("GoChannelStressTest" in c.get("ctest_tests", {}).get(lane["profile"], []) for c in policy["checks"].values())):
                errors.append(f"{lane_id}: unknown/mismatched baseline exclusion")
        for field in ("baseline_exclusions", "coverage_gaps", "complete_gate_eligible", "diagnostic_eligible", "diagnostic_boundary"):
            if field in receipt and field in backend and receipt[field] != backend[field]:
                errors.append(f"{lane_id}: contradictory backend {field}")
        if "coverage_gaps" in receipt and receipt["coverage_gaps"] != plan.get("coverage_gaps", []):
            errors.append(f"{lane_id}: stale coverage gap accounting")
        if (receipt.get('diagnostic_boundary') in ('linux_pidns_v1', 'darwin_seatbelt_v1')
                or backend.get('diagnostic_boundary') in ('linux_pidns_v1', 'darwin_seatbelt_v1')):
            try:
                from test_selection_services import verify_native_public_receipt
                verify_native_public_receipt(receipt)
            except (OSError, ValueError, RuntimeError, KeyError, TypeError) as exc:
                errors.append(f'{lane_id}: native kernel custody final evidence refused: {exc}')
        incomplete = (receipt.get("complete_gate_eligible") is False or backend.get("complete_gate_eligible") is False
                      or receipt.get("baseline_exclusions") or backend.get("baseline_exclusions")
                      or coverage_state(receipt)["physical_coverage_gaps"]
                      or coverage_state(backend)["physical_coverage_gaps"] or _nested_incomplete(receipt)
                      or receipt.get('diagnostic_boundary') or backend.get('diagnostic_boundary'))
        if incomplete:
            incomplete_lanes.append(lane_id)
            if complete:
                errors.append(f"{lane_id}: diagnostic/incomplete receipt cannot satisfy complete gate")
        # Explicit diagnostic eligibility never overrides missing/skipped checks
        # or independent worker conclusions checked above/below.
        if receipt.get("diagnostic_eligible") is False or backend.get("diagnostic_eligible") is False:
            errors.append(f"{lane_id}: diagnostic execution did not qualify")
        results = receipt.get("checks")
        require(isinstance(results, dict), f"{lane_id}: malformed checks")
        if set(results) != set(lane["checks"]):
            errors.append(f"{lane_id}: missing/unexpected check results")
        for check_id in sorted(set(results) & set(lane["checks"])):
            check, result = policy["checks"][check_id], results[check_id]
            require(isinstance(result, dict) and result.get("outcome") in OUTCOMES, f"{check_id}: invalid outcome")
            outcome = result["outcome"]
            names = check.get("ctest_tests", {}).get(lane["profile"], [check_id])
            expected_names, observed = result.get("expected_executions"), result.get("observed_executions")
            if not isinstance(observed, list) or expected_names != names or sorted(observed) != sorted(names):
                errors.append(f"{lane_id}/{check_id}: incomplete execution accounting")
            acceptable = outcome == "passed" and check.get("expected_outcome", "pass") == "pass"
            if result.get("sanitizer_reports") and check["requirement"] == "blocking":
                errors.append(f"{lane_id}/{check_id}: blocking sanitizer report")
            if outcome == "expected_incompatibility":
                spec = check.get("expected_outcome")
                acceptable = isinstance(spec, dict) and result.get("exception_case") == spec["case"] and result.get("exit_code") == spec["exit_code"]
            if outcome == "advisory_failure":
                acceptable = check["requirement"] == "advisory"
            if outcome == "quarantined_failure":
                # Read the tested tree's existing TSV; never duplicate its policy.
                profile = policy["profiles"][lane["profile"]]
                platform = profile["platform"]
                if profile["instrumentation"] != "none":
                    platform += "-" + profile["instrumentation"].split("_", 1)[0]
                failures = result.get("failed_executions", [])
                acceptable = (isinstance(failures, list) and bool(failures)
                              and set(failures) <= set(names)
                              and all((platform, name) in quarantine for name in failures)
                              and result.get("sanitizer_reports") == []
                              and result.get("quarantine_beads") == sorted({quarantine[platform, name] for name in failures if (platform, name) in quarantine}))
            if not acceptable:
                errors.append(f"{lane_id}/{check_id}: {outcome}")
            if outcome != "passed" or result.get("initial_failure"):
                visible.append({"lane": lane_id, "check": check_id, "outcome": outcome, "initial_failure": bool(result.get("initial_failure"))})
    errors += [f"missing lane: {lane}" for lane in sorted(set(expected) - seen)]
    return {"schema_version": 1, "plan_id": plan["plan_id"], "passed": not errors, "errors": errors, "non_clean_results": visible,
            "tested_sha": plan["tested_sha"], "source_identity": plan["source_identity"], "inventory_hash": plan["inventory_hash"],
            "mode": plan["effective_mode"], "partial_profiles": plan["partial_profiles"], "complete": bool(complete and not subset_profiles),
            **({"diagnostic_nonmember_subset_profiles": subset_profiles} if subset_profiles else {}),
            "diagnostic_eligible": not errors, "incomplete_lanes": incomplete_lanes,
            "complete_gate_eligible": bool(complete and not errors and not incomplete_lanes),
            "tag": plan["event"].get("tag") if isinstance(plan["event"], dict) else None,
            **state}


def _semver(version):
    require(isinstance(version, str) and SEMVER.fullmatch(version) is not None, f"invalid SemVer: {version}")
    prerelease = SEMVER.fullmatch(version).group(4)
    if prerelease:
        require(all(not (part.isdigit() and len(part) > 1 and part.startswith("0")) for part in prerelease.split(".")), "leading zero prerelease identifier")
    return version.split("-", 1)[0].split("+", 1)[0]


def extract_version(source, content):
    matches = re.findall(source["pattern"], content, re.MULTILINE)
    require(len(matches) == 1, f"ambiguous/missing version in {source['path']}")
    match = matches[0]
    if source.get("join") == "." and isinstance(match, tuple):
        return ".".join(match)
    require(isinstance(match, str), f"invalid version capture in {source['path']}")
    return match


def release_plan(repo, policy, *, head, tag=None, component=None, dry_run=False, run_id=None):
    validate_inventory(policy)
    tested = commit_sha(repo, head)
    require(tag or dry_run, "release requires tag or explicit dry-run")
    version = None
    if tag:
        require(not tag.startswith("-") and "/" not in tag, "invalid release tag")
        peeled = commit_sha(repo, "refs/tags/" + tag)
        if peeled != tested:
            raise CheckFailure("tag does not identify tested SHA")
        if tag.startswith("v"):
            identity, version = "legacy_global", tag[1:]
        else:
            require("-v" in tag, "unknown release tag syntax")
            identity, version = tag.rsplit("-v", 1)
            require(identity in policy["release_components"], f"unknown component prefix: {identity}")
        base_version = _semver(version)
        require(component in {None, identity, "global" if identity == "legacy_global" else identity}, "component/tag mismatch")
        component = identity
    else:
        component = "legacy_global" if component == "global" else component
        require(component == "legacy_global" or component in policy["release_components"], "unsupported dry-run component")
        require(isinstance(run_id, str) and bool(run_id), "dry-run requires run identity")
    # Version files and manifest are read from the exact committed tree, never dirty cwd.
    manifest = git(repo, "show", f"{tested}:VERSION_MANIFEST.md").stdout.decode()
    components = policy["release_components"] if component == "legacy_global" else {component: policy["release_components"][component]}
    verified = {}
    for ident, spec in components.items():
        label = spec.get("manifest_name", ident)
        # Only the six-column version table is authoritative, not impact tables.
        rows = [line.split("|") for line in manifest.splitlines() if line.startswith("|")]
        rows = [row for row in rows if len(row) == 8 and row[1].strip() == label]
        require(len(rows) == 1, f"missing/duplicate manifest component: {ident}")
        declared_full = rows[0][3].strip().split()[0]
        declared = _semver(declared_full)
        versions = []
        for source in spec.get("version_sources", []):
            path = normalized_path(source["path"])
            content = git(repo, "show", f"{tested}:{path}").stdout.decode()
            value = extract_version(source, content)
            if "expected_literal" in source:
                require(value == source["expected_literal"], f"derived version template changed: {path}")
                value = declared
            versions.append(value)
        require(versions, f"no authoritative sources: {ident}")
        if any(_semver(v) != declared for v in versions):
            raise CheckFailure(f"{ident}: source/manifest version disagreement")
        if tag and component != "legacy_global" and declared != base_version:
            raise CheckFailure(f"{ident}: tag/declared base-version mismatch")
        if spec.get("full_version_source"):
            src = spec["full_version_source"]
            text = git(repo, "show", f"{tested}:{src['path']}").stdout.decode()
            suffix = re.findall(src["pattern"], text, re.MULTILINE)
            require(len(suffix) == 1, "missing prerelease source")
            full = declared + ("-" + suffix[0] if suffix[0] else "")
            require(declared_full in {declared, full}, f"{ident}: prerelease source/manifest mismatch")
            require(all(v in {declared, full} for v in versions), f"{ident}: prerelease source/version disagreement")
            if tag and component != "legacy_global" and version.split("+", 1)[0] != full:
                raise CheckFailure(f"{ident}: prerelease source/tag mismatch")
        verified[ident] = declared
    route = policy.get("legacy_global", {}) if component == "legacy_global" else components[component]
    publishers = route.get("publishers", [route.get("publisher", "none")])
    jobs = sorted(route.get("package_jobs", []))
    return {"schema_version": 1, "identity": component, "tag": tag, "version": version, "tested_sha": tested,
            "source_identity": {"kind": "committed", "sha": tested}, "inventory_hash": digest(policy),
            "mode": "broad", "publishers": publishers, "required_package_jobs": jobs,
            "validation_only": publishers == ["none"], "dry_run": dry_run, "publish": bool(tag and not dry_run and publishers != ["none"]),
            "run_id": run_id, "verified_versions": verified, **coverage_state(policy),
            **({"diagnostic_nonmember_subset_profiles": sorted(subset.active_contracts(policy))} if subset.active_contracts(policy) else {})}


def _validate_nonmember_receipt(receipt, backend, exclusions, contract, plan, lane, profile):
    if (len(exclusions) != 1 or receipt.get("baseline_exclusions") != exclusions
            or receipt.get("complete_gate_eligible") is not False
            or receipt.get("diagnostic_eligible") is not True or receipt.get("complete") is not False):
        raise ValueError("exact nonmember accounting/incomplete flags required")
    evidence = backend if backend else receipt
    configuration = profile["build_type"]
    if (evidence.get("configuration") != configuration
            or evidence.get("phase_context", {}).get("configuration") != configuration
            or receipt.get("phase_context") != evidence.get("phase_context")):
        raise ValueError("nonmember configuration differs from retained phase/profile configuration")
    expected = {"source_identity": plan["source_identity"], "inventory_hash": plan["inventory_hash"],
                "profile_id": lane["profile"], "profile_hash": lane["profile_hash"],
                "profile_fingerprint": receipt["profile_fingerprint"],
                "configuration": configuration, "phase_context_hash": evidence["phase_context_hash"]}
    binding = evidence.get("nonmember_binding")
    if not isinstance(binding, dict) or any(binding.get(k) != v for k, v in expected.items()):
        raise ValueError("nonmember execution realization binding missing/stale")
    validate_nonmember_record(exclusions[0], contract, binding)
    audit = evidence.get("input_audit_details", evidence.get("input_audit"))
    if (not isinstance(audit, dict) or audit.get("passed") is not True or audit.get("after_build") is not True
            or audit.get("gaps") != [] or audit.get("selective_enforcement") is not False
            or audit.get("baseline_exclusions") != exclusions or audit.get("nonmember_binding") != binding
            or audit.get("complete_gate_eligible") is not False
            or audit.get("audit_hash") != digest({k: v for k, v in audit.items() if k != "audit_hash"})):
        raise ValueError("full-root post-build audit missing/stale")
    for key in ("source_identity", "inventory_hash", "profile_fingerprint", "phase_context_hash"):
        if audit.get(key) != expected[key]:
            raise ValueError("nonmember audit identity mismatch: " + key)
    if (evidence.get("plan_hash") != digest(plan)
            or evidence.get("complete_gate_eligible") is not False or evidence.get("complete") is not False
            or evidence.get("diagnostic_eligible") is not True
            or digest(evidence["phase_context"]) != expected["phase_context_hash"]
            or audit.get("phase_context") != evidence["phase_context"]
            or evidence.get("baseline_exclusions") != exclusions
            or not set(exclusions[0]["audit_build_targets"]).issubset(evidence.get("build_targets", []))):
        raise ValueError("nonmember execution binding/incomplete status mismatch")
    options = {"parallel": profile.get("parallelism", 1), "timeout_seconds": profile.get("timeout_seconds")}
    if evidence.get("execution_options") != options:
        raise ValueError("nonmember effective execution options differ from authored profile")
    commands = evidence.get("commands", [])
    if not any(command and command[0] == "ctest" for command in commands):
        raise ValueError("nonmember CTest execution argv missing")
    for command in commands:
        if command and command[0] in ("cmake", "ctest"):
            flags = [("--parallel", options["parallel"])]
            if command[0] == "ctest" and options["timeout_seconds"] is not None:
                flags.append(("--timeout", options["timeout_seconds"]))
            for flag, value in flags:
                if command.count(flag) != 1 or command[command.index(flag) + 1:command.index(flag) + 2] != [str(value)]:
                    raise ValueError("nonmember effective argv differs from authored profile")
    executed = set(evidence.get("expected_executions", []))
    if executed & set(contract["registrations"]) or not executed.issubset(contract["required_closure"]):
        raise ValueError("nonmember execution membership overlap")


def aggregate_release(release, validation, jobs):
    require(isinstance(jobs, dict), "malformed package conclusions")
    errors = []
    if subset.references_profiles(validation, release.get("diagnostic_nonmember_subset_profiles", [])):
        errors.append("ordinary subset receipt cannot authorize complete release validation")
    try:
        require_rollout_ready(release, validation)
        rollout_ready = True
    except ContractError:
        rollout_ready = False
    if (not rollout_ready or validation.get("passed") is not True or validation.get("complete") is not True
            or _nested_incomplete(validation, rollout=True)
            or validation.get("source_identity") != release["source_identity"]
            or validation.get("tested_sha") != release["tested_sha"]
            or validation.get("inventory_hash") != release["inventory_hash"]
            or validation.get("mode") != "broad" or validation.get("partial_profiles")
            or validation.get("tag") != release.get("tag")):
        errors.append("missing/mismatched broad exact-tag validation")
    required = set(release["required_package_jobs"])
    for job in sorted(required):
        if jobs.get(job) != "success":
            errors.append(f"applicable package did not succeed: {job}")
    for job in sorted(set(jobs) - required):
        if jobs[job] != "not_applicable":
            errors.append(f"unexpected package applicability: {job}")
    return {"schema_version": 1, "passed": not errors, "publish": release["publish"] and not errors, "errors": errors}

import copy
import json
from pathlib import Path
import unittest
from selector_support import ROOT, s, policy, plan, change


class PolicyTests(unittest.TestCase):
    def test_broad_grotto_room_flow_targets_match_configured_lanes(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        expected = {
            "grotto.linux.asan_ubsan": False,
            "core.linux": False,
            "core.linux.asan": False,
            "groundhog.linux": True,
            "groundhog.mdk08": True,
            "groundhog.mdk011": True,
        }
        selected = plan(p, paths=(), context="ci", mode="broad", profiles=list(expected))
        lanes = {lane["profile"]: lane["checks"] for lane in selected["lanes"]}
        self.assertEqual(set(lanes), set(expected))
        for profile, room_flow_enabled in expected.items():
            with self.subTest(profile=profile):
                self.assertIn("supported.apps.grotto.tests.display.private_bus", lanes[profile])
                checks = [p["checks"][ident] for ident in lanes[profile]]
                targets = {target for check in checks for target in check.get("build_targets", [])}
                tests = {name for check in checks for name in check.get("ctest_tests", {}).get(profile, [])}
                for target in ("room-flow-schemas", "test-room-flow"):
                    self.assertEqual(target in targets, room_flow_enabled, target)
                self.assertEqual("signer/room-flow" in tests, room_flow_enabled)

    def test_consumer_change_does_not_select_prerequisite_tests(self):
        self.assertEqual(plan()["selected_checks"], ["app.live", "app.unit"])

    def test_shared_change_selects_downstream_and_expensive(self):
        result = plan(paths=("core/header.h",))
        self.assertEqual(result["selected_checks"], ["app.live", "app.unit", "core.unit"])
        self.assertEqual(result["witnesses"]["app"], ["core", "app"])

    def test_fixture_only_does_not_select_production_consumers(self):
        self.assertEqual(plan(paths=("fixture/vector.json",))["selected_checks"], ["fixture.unit"])

    def test_unknown_and_boundary_broaden(self):
        for path in ("unknown.c", "coreopsis/file.c", "docs/run.py"):
            with self.subTest(path=path):
                result = plan(paths=(path,))
                self.assertEqual(result["effective_mode"], "broad")
                self.assertEqual(len(result["selected_checks"]), 5)
                self.assertTrue(result["broadening_reasons"])

    def test_gitlink_prefix_without_slash(self):
        self.assertEqual(s.classify(policy(), "core")["nodes"], ["core"])

    def test_docs_and_no_changes_are_explicit_empty(self):
        self.assertEqual(plan(paths=("docs/guide.md",))["lanes"], [])
        self.assertEqual(plan(paths=())["lanes"], [])

    def test_documentation_assets_use_non_execution_inventory_rule(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for suffix in (".md", ".rst", ".txt", ".png", ".jpg", ".jpeg", ".gif", ".svg", ".webp"):
            path = "docs/reviews/screenshot" + suffix
            with self.subTest(path=path):
                classified = s.classify(p, path)
                self.assertEqual((classified["effect"], classified["nodes"], classified["unclassified"]),
                                 ("non_execution", [], False))
                result = plan(p, paths=(path,))
                self.assertEqual((result["effective_mode"], result["selected_checks"], result["lanes"]),
                                 ("affected", [], []))
                self.assertTrue(s.classify(p, path, executable=True)["unclassified"])
                self.assertEqual(s.make_plan(p, [dict(change(path), executable=True, old_executable=True)],
                                            head="a" * 40)["effective_mode"], "broad")
                outside = "assets/screenshot" + suffix
                self.assertNotEqual(s.classify(p, outside)["effect"], "non_execution")
                # Even an explicit non-execution rule cannot exempt assets outside docs.
                p["path_rules"].append(dict(exact=outside, effect="non_execution", nodes=[],
                                            reason="Negative test of documentation boundary."))
                self.assertTrue(s.classify(p, outside)["unclassified"])
                self.assertEqual(plan(p, paths=(outside,))["effective_mode"], "broad")
        for path in ("docs/reviews/payload.bin", "docs/reviews/run.py", "docs/reviews/run.sh"):
            with self.subTest(path=path):
                self.assertTrue(s.classify(p, path)["unclassified"])
                self.assertEqual(plan(p, paths=(path,))["effective_mode"], "broad")

    def test_executable_prose_cannot_use_docs_allowlist(self):
        p = policy()
        result = s.make_plan(p, [dict(change("docs/guide.md"), executable=True, old_executable=True)], head="a" * 40)
        self.assertEqual(result["effective_mode"], "broad")

    def test_dated_analysis_probe_is_documentation_evidence(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for path in ("docs/analysis/fscrypt-home-key-probe-2026-10-28/fsc.py",
                     "docs/analysis/fscrypt-home-key-probe-2026-10-28/policy-params.sh",
                     "docs/analysis/fscrypt-home-key-probe-2026-10-28/probe.sh",
                     "docs/analysis/another-probe-2027-01-02/run.py"):
            with self.subTest(path=path):
                classified = s.classify(p, path, executable=True)
                self.assertEqual((classified["effect"], classified["nodes"], classified["unclassified"]),
                                 ("non_execution", [], False))
                result = s.make_plan(p, [dict(change(path), executable=True, old_executable=True)], head="a" * 40)
                self.assertEqual(result["effective_mode"], "affected")
                self.assertEqual(result["selected_checks"], [])
        for path in ("docs/analysis/standalone.py", "docs/analysis/not-a-probe/run.sh", "docs/run.py"):
            with self.subTest(path=path):
                self.assertTrue(s.classify(p, path)["unclassified"])

    def test_longest_rule_replaces_parent_equal_rules_union(self):
        p = policy()
        p["path_rules"] += [{"exact": "app/vector", "nodes": [n], "effect": "impact", "reason": "specific"} for n in ("fixture", "other")]
        self.assertEqual(s.classify(p, "app/vector")["nodes"], ["fixture", "other"])

    def test_contradictory_rules_invalid(self):
        p = policy()
        p["path_rules"].append({"exact": "app", "nodes": ["other"], "effect": "global", "reason": "contradiction"})
        with self.assertRaises(s.ContractError):
            s.validate_inventory(p)

    def test_cycles_require_explicit_conservative_group(self):
        p = policy()
        p["nodes"]["core"]["depends_on"] = ["app"]
        with self.assertRaises(s.ContractError):
            s.validate_inventory(p)
        for n in ("core", "app"):
            p["nodes"][n].update(conservative=True, conservative_group="shared")
        self.assertEqual(plan(p, paths=("core/source.c",))["witnesses"]["app"], ["core", "app"])

    def test_malformed_inventory_fatal_not_fail_broad(self):
        for mutate in (lambda p: p.update(schema_version=2), lambda p: p["nodes"]["core"].update(depends_on=["missing"]), lambda p: p["checks"]["core.unit"].update(profiles=["missing"]), lambda p: p["checks"]["core.unit"].update(ctest_tests={"linux": []}), lambda p: p["path_rules"][0].update(prefix="../core")):
            p = policy()
            mutate(p)
            with self.assertRaises(s.ContractError):
                s.validate_inventory(p)

    def test_primary_executions_cannot_be_claimed_twice(self):
        p = policy()
        p["checks"]["duplicate"] = copy.deepcopy(p["checks"]["core.unit"])
        with self.assertRaises(s.ContractError):
            s.validate_inventory(p)

    def test_model_gui_same_executable_are_distinct_checks(self):
        p = policy()
        p["checks"]["app.gui"] = copy.deepcopy(p["checks"]["app.unit"])
        p["checks"]["app.gui"]["ctest_tests"] = {"linux": ["app.gui"]}
        self.assertIn("app.gui", plan(p)["selected_checks"])
        self.assertIn("app.unit", plan(p)["selected_checks"])

    def test_only_named_expected_incompatibility(self):
        p = policy()
        p["checks"]["app.live"]["expected_outcome"] = {"case": "generic_skip", "exit_code": 77}
        with self.assertRaises(s.ContractError):
            s.validate_inventory(p)

    def test_profile_projection_recorded_and_hashed(self):
        p = policy()
        p["profiles"]["macos"] = dict(p["profiles"]["linux"], platform="macos")
        p["checks"]["app.unit"]["profiles"].append("macos")
        p["checks"]["app.unit"]["ctest_tests"]["macos"] = ["app.unit"]
        result = plan(p, profiles=["linux"])
        self.assertEqual(result["partial_profiles"], ["linux"])
        self.assertEqual(result["expected_lane_ids"], ["linux"])
        self.assertEqual(result["lanes"][0]["profile_hash"], s.digest(p["profiles"]["linux"]))

    def test_base_and_head_policy_union(self):
        p, old = policy(), policy()
        old["path_rules"][1]["nodes"] = ["core"]
        result = s.make_plan(p, [change("app/source.c", "D")], head="a" * 40, base_policies=[old])
        self.assertIn("core.unit", result["selected_checks"])

    def test_determinism_and_dirty_digest_identity(self):
        a = plan(paths=("core/a.c", "app/b.c"))
        b = plan(paths=("app/b.c", "core/a.c"))
        self.assertEqual(s.canonical(a), s.canonical(b))
        d1 = plan(source_identity={"kind": "dirty", "sha": "a" * 40, "snapshot_digest": "one"})
        d2 = plan(source_identity={"kind": "dirty", "sha": "a" * 40, "snapshot_digest": "two"})
        self.assertNotEqual(d1["plan_id"], d2["plan_id"])

    def test_nip78_source_and_fixture_select_only_its_checks(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for path in ("nips/nip78/src/nip78.c", "nips/nip78/tests/test_nip78.c",
                     "nips/nip78/include/nostr/nip78/nip78.h", "nips/nip78/CMakeLists.txt"):
            with self.subTest(path=path):
                result = plan(p, paths=(path,))
                self.assertEqual(result["effective_mode"], "affected")
                self.assertEqual(result["selected_checks"],
                                 ["root.asan.nip78", "supported.nips.nip78"])
        for check in ("root.asan.nip78", "supported.nips.nip78"):
            for tests in p["checks"][check]["ctest_tests"].values():
                self.assertEqual(tests, ["test_nip78", "test_nip78_signer"])

    def test_checked_inventory_golden_cases(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        cases = s.read_json(ROOT / "tests/selection/golden/selection.json")
        for case in cases:
            with self.subTest(case=case["name"]):
                result = plan(p, paths=case["paths"])
                self.assertEqual(result["effective_mode"], case["mode"])
                if "checks" in case:
                    self.assertEqual(result["selected_checks"], case["checks"])
                for prefix in case.get("required_prefixes", []):
                    self.assertTrue(any(x.startswith(prefix) for x in result["selected_checks"]))
                for prefix in case.get("excluded_prefixes", []):
                    self.assertFalse(any(x.startswith(prefix) for x in result["selected_checks"]))

    def test_vaultctl_profiles_configure_prerequisites(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for check_id in ("root.asan.vaultctl", "supported.vaultctl"):
            check = p["checks"][check_id]
            for profile_id in check["profiles"]:
                with self.subTest(check=check_id, profile=profile_id):
                    args = p["profiles"][profile_id]["configure_args"]
                    for option in ("BUILD_LIBVAULT", "ENABLE_NIP42", "ENABLE_NIP11"):
                        self.assertIn(f"-D{option}=ON", args)
                        self.assertNotIn(f"-D{option}=OFF", args)
                    result = plan(p, paths=("CMakeLists.txt",), profiles=[profile_id])
                    self.assertIn(check_id, result["selected_checks"])
                    self.assertIn("test_vaultctl_fixtures", check["ctest_tests"][profile_id])
        result = plan(p, paths=("tools/vaultctl/tests/fixtures.py",),
                      profiles=["core.macos.asan"])
        self.assertEqual(result["selected_checks"], ["root.asan.vaultctl"])

    def test_permission_repeat_enrollment(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for path in ("apps/grotto/tests/test-permission-repeat.c",
                     "apps/grotto/daemon/grotto_control.c",
                     "nips/nip55l/src/glib/signer_permissions.c",
                     "nips/nip55l/dbus/org.nostr.Signer.xml",
                     "tests/common/nostrc-test-bus.c"):
            with self.subTest(path=path):
                self.assertIn("grotto.permissions.repeat", plan(p, paths=(path,))["selected_checks"])
        self.assertNotIn("grotto.permissions.repeat",
                         plan(p, paths=("apps/relayd/src/relay_ingress.c",))["selected_checks"])

    def test_investigation_patch_draft_has_explicit_conservative_broadening(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        path = "docs/investigations/glib-gpoll-select-ebadf-2026-11-10.patch"
        classified = s.classify(p, path)
        self.assertEqual((classified["effect"], classified["nodes"], classified["unclassified"]),
                         ("global", ["build.global"], False))
        self.assertEqual(plan(p, paths=(path,))["effective_mode"], "broad")
        # The whitespace exception for upstream drafts is not a blanket
        # non-execution exemption for investigation inputs or executable probes.
        for unrelated in ("docs/investigations/unknown.patch", "docs/investigations/run.sh"):
            self.assertTrue(s.classify(p, unrelated)["unclassified"])

    def test_archived_triage_data_is_not_an_execution_input(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        archive = "docs/investigations/beads-triage-2026-11-21/"
        for entry in ("final-buckets.csv", "results/grotto.tsv", "slices/grotto.jsonl"):
            with self.subTest(entry=entry):
                self.assertEqual(s.classify(p, archive + entry)["effect"], "non_execution")
                self.assertTrue(s.classify(p, archive + entry, executable=True)["unclassified"])
        for path in (archive + "results/run.sh", "docs/investigations/other.csv"):
            self.assertTrue(s.classify(p, path)["unclassified"])

    def test_nix_lock_selects_the_same_consumers_as_the_flake(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        lock = s.classify(p, "flake.lock")
        self.assertEqual(lock["effect"], "impact")
        self.assertEqual(lock["nodes"], s.classify(p, "flake.nix")["nodes"])
        self.assertEqual(plan(p, paths=("flake.lock",))["selected_checks"],
                         plan(p, paths=("flake.nix",))["selected_checks"])

    def test_inventory_covers_all_tracked_paths_or_explicit_broadening(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        import os
        paths = s.git(ROOT, "ls-files", "-z").stdout.split(b"\0")
        self.assertEqual([os.fsdecode(path) for path in paths if path and s.classify(p, os.fsdecode(path))["unclassified"]], [])
        self.assertFalse(p["enforcement_ready"])
        self.assertTrue(p["coverage_gaps"])

    def test_duplicate_json_keys_rejected(self):
        with self.assertRaises(s.ContractError):
            json.loads('{"checks":{},"checks":{}}', object_pairs_hook=s._unique_object)


if __name__ == "__main__":
    unittest.main()

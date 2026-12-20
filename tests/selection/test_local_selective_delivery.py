"""Representative operational selection and real CMake/CTest regressions."""
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch

from selector_support import ROOT, change, policy, s
import test_selection_legacy as legacy


class AffectedDeliveryTests(unittest.TestCase):
    def test_reverse_closure_not_prerequisite_tests(self):
        p = policy()
        selected = s.make_plan(p, [change("app/source.c")], head="a" * 40)
        self.assertEqual(selected["selected_checks"], ["app.live", "app.unit"])
        self.assertNotIn("core.unit", selected["selected_checks"])
        selected = s.make_plan(p, [change("core/source.c")], head="a" * 40)
        self.assertEqual(selected["witnesses"]["app"], ["core", "app"])
        self.assertIn("app.live", selected["selected_checks"])

    def test_actual_inventory_expensive_inputs_and_unrelated_omission(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        def selected(path):
            return s.make_plan(p, [change(path)], head="a" * 40)
        unrelated = selected("nips/nip02/src/nip02.c")
        self.assertEqual(unrelated["effective_mode"], "affected")
        self.assertFalse(any(ident.startswith("mdk") for ident in unrelated["selected_checks"]))
        for path in ("libmarmot/src/marmot.c", "nips/nip44/src/nip44.c", "libgo/src/channel.c"):
            self.assertTrue(any(ident.startswith("mdk") for ident in selected(path)["selected_checks"]), path)
        unknown = selected("a-new-component/not-classified.c")
        self.assertEqual(unknown["effective_mode"], "broad")
        self.assertTrue(unknown["broadening_reasons"])
        self.assertTrue(any(ident.startswith("mdk") for ident in unknown["selected_checks"]))
        renamed = s.make_plan(p, [change("docs/moved.txt", status="R100", old="libmarmot/src/marmot.c")], head="a" * 40)
        self.assertTrue(any(ident.startswith("mdk") for ident in renamed["selected_checks"]))

    def test_bud02_inputs_select_codec_and_hanami_not_unrelated_suites(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        families = {"root.asan.bud02", "supported.nips.bud02",
                    "root.asan.libhanami", "supported.libhanami"}
        for path in ("nips/bud02/src/auth.c", "nips/bud02/include/nostr/bud02/auth.h",
                     "nips/bud02/CMakeLists.txt", "nips/bud02/bud02.pc.in"):
            with self.subTest(path=path):
                selected = s.make_plan(p, [change(path)], head="a" * 40)
                self.assertEqual(selected["effective_mode"], "affected")
                self.assertEqual(selected["broadening_reasons"], [])
                self.assertTrue(families <= set(selected["selected_checks"]))
                self.assertNotIn("root.asan.libnostr", selected["selected_checks"])
                self.assertNotIn("root.asan.nip98", selected["selected_checks"])
                self.assertEqual(selected["witnesses"]["libhanami"], ["bud02", "libblossom", "libhanami"])
        for family in ("root.asan.bud02", "supported.nips.bud02"):
            self.assertEqual(p["checks"][family]["build_targets"], ["test-bud02-auth"])
            for tests in p["checks"][family]["ctest_tests"].values():
                self.assertEqual(tests, ["test-bud02-auth"])
        for family in ("root.asan.libhanami", "supported.libhanami"):
            for tests in p["checks"][family]["ctest_tests"].values():
                self.assertEqual(set(tests), {
                    "test-hanami-config", "test-hanami-grasp", "test-hanami-index",
                    "test-hanami-integration", "test-hanami-nostr", "test-hanami-odb-backend",
                    "test-hanami-refdb-backend", "test-hanami-transport", "test-hanami-types",
                    "test-hanami-nostr-protocol", "test_hanami_sealed_roundtrip",
                })
                self.assertNotIn("test-bud02-auth", tests)

    def test_bud02_test_inputs_do_not_select_hanami_consumers(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        selected = s.make_plan(p, [change("nips/bud02/tests/test_bud02_auth.c")], head="a" * 40)
        self.assertEqual(selected["effective_mode"], "affected")
        self.assertEqual(selected["selected_checks"], ["root.asan.bud02", "supported.nips.bud02"])
        selected = s.make_plan(p, [change("libhanami/src/hanami-odb-backend.c")], head="a" * 40)
        self.assertNotIn("root.asan.bud02", selected["selected_checks"])
        self.assertNotIn("supported.nips.bud02", selected["selected_checks"])

    def test_blossom_inputs_select_transport_and_consumers_not_codec_prerequisite(self):
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        for path in ("libblossom/src/client.c", "libblossom/include/blossom/client.h",
                     "libblossom/CMakeLists.txt", "libblossom/blossom.pc.in"):
            result = s.make_plan(p, [change(path)], head="a" * 40)
            self.assertEqual(result["effective_mode"], "affected")
            self.assertEqual(result["broadening_reasons"], [])
            self.assertTrue({"root.asan.libblossom", "supported.libblossom",
                             "root.asan.libhanami", "supported.libhanami", "homed.units"}
                            <= set(result["selected_checks"]))
            self.assertNotIn("root.asan.bud02", result["selected_checks"])
            self.assertNotIn("root.asan.libnostr", result["selected_checks"])
        result = s.make_plan(p, [change("libblossom/tests/test_blossom_shim.c")], head="a" * 40)
        self.assertEqual(result["selected_checks"], ["root.asan.libblossom", "supported.libblossom"])

    def test_fixture_closure_transitive_and_missing_refusal(self):
        def test(name, **props):
            return dict(name=name, properties=[dict(name=k, value=v) for k, v in props.items()])
        export = {"tests": [test("a", FIXTURES_REQUIRED=["one"]),
                            test("setup", FIXTURES_SETUP=["one"], FIXTURES_REQUIRED=["two"]),
                            test("cleanup", FIXTURES_CLEANUP=["one"]),
                            test("setup2", FIXTURES_SETUP=["two"]), test("unrelated")]}
        self.assertEqual(legacy.fixture_closure(export, ["a"]), ["a", "cleanup", "setup", "setup2"])
        with self.assertRaisesRegex(RuntimeError, "missing"):
            legacy.fixture_closure(export, ["nonexistent"])

    def test_generated_fixture_capabilities_follow_selected_closure(self):
        with tempfile.TemporaryDirectory() as tmp:
            build = Path(tmp)
            (build / "nostrc-test-descriptors-Debug.json").write_text(json.dumps({"tests": [
                {"name": "setup", "requires": ["private_bus"]}, {"name": "unrelated", "requires": ["docker"]}]}))
            self.assertEqual(legacy.fixture_capabilities(build, "Debug", {"setup", "a"}), {"private_bus"})

    def test_skip_and_missing_result_are_not_success(self):
        with tempfile.TemporaryDirectory() as tmp:
            result = Path(tmp) / "result.xml"
            result.write_text('<testsuite><testcase name="a"><skipped/></testcase></testsuite>')
            with self.assertRaisesRegex(RuntimeError, "skipped"):
                legacy.check_junit(result, ["a"])
            with self.assertRaisesRegex(RuntimeError, "membership"):
                legacy.check_junit(result, ["a", "b"])

    def test_duplicate_names_are_rejected_before_name_based_execution(self):
        with self.assertRaisesRegex(RuntimeError, "duplicate"):
            legacy.fixture_closure({"tests": [{"name": "a"}, {"name": "a"}]}, ["a"])
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "result.xml"
            path.write_text('<testsuite><testcase name="a"><skipped/></testcase><testcase name="a"/></testsuite>')
            with self.assertRaisesRegex(RuntimeError, "duplicate"):
                legacy.check_junit(path, ["a"])

    def test_expected_incompatibility_requires_return77_and_original_marker(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "result.xml"
            marker = "XFAIL [unsupported]: MDK 0.9.0 (0xF2F1 v1 proof) is incompatible: verified"
            def write(message, output):
                path.write_text(f'<testsuite><testcase name="probe" status="notrun"><skipped message="{message}"/><system-out>{output}</system-out></testcase></testsuite>')
            for message, output in (("Disabled", marker), ("SKIP_RETURN_CODE=77", "driver unset")):
                write(message, output)
                with self.assertRaisesRegex(RuntimeError, "skipped"):
                    legacy.check_junit(path, ["probe"], ["probe"])
            write("SKIP_RETURN_CODE=77", marker)
            self.assertEqual(legacy.check_junit(path, ["probe"], ["probe"]), {"probe": "expected_incompatibility"})

    def test_unprovisioned_registration_needs_exact_marker_and_is_never_a_pass(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "result.xml"
            held = {"probe": {"kind": "skip", "marker": "SKIP: requires root", "bead": "nostrc-test"}}
            def write(body):
                path.write_text(f'<testsuite><testcase name="probe" {body}</testcase></testsuite>')
            write('status="notrun"><skipped message="SKIP_RETURN_CODE=77"/><system-out>SKIP: requires root (euid)</system-out>')
            self.assertEqual(legacy.check_junit(path, ["probe"], unprovisioned=held), {"probe": "not_executed"})
            with self.assertRaisesRegex(RuntimeError, "skipped"):
                legacy.check_junit(path, ["probe"])
            for body in ('status="notrun"><skipped message="SKIP_RETURN_CODE=77"/><system-out>something else</system-out>',
                         'status="notrun"><skipped message="Disabled"/><system-out>SKIP: requires root</system-out>'):
                write(body)
                with self.assertRaisesRegex(RuntimeError, "authored marker"):
                    legacy.check_junit(path, ["probe"], unprovisioned=held)
            write('status="fail"><failure message="Failed"/><system-out>SKIP: requires root</system-out>')
            with self.assertRaisesRegex(RuntimeError, "CTest failed"):
                legacy.check_junit(path, ["probe"], unprovisioned=held)
            write('status="run">')
            self.assertEqual(legacy.check_junit(path, ["probe"], unprovisioned=held), {"probe": "passed"})
            write('status="disabled">')
            with self.assertRaisesRegex(RuntimeError, "not run"):
                legacy.check_junit(path, ["probe"], unprovisioned=held)
            off = {"probe": {"kind": "disabled", "marker": "-", "bead": "nostrc-test"}}
            self.assertEqual(legacy.check_junit(path, ["probe"], unprovisioned=off), {"probe": "not_executed"})
            result = legacy.ctest_result(path, ["probe"], 0, unprovisioned=off)
            self.assertEqual(result["unprovisioned_registrations"][0]["validation"], "nonvalidation")

    def test_unprovisioned_registry_is_exact_and_claims_no_inventory_registration(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "registry.tsv"
            for bad in ("p\tname\tskip\tno marker\tnostrc-x", "p\tname\tmaybe\tSKIP: x\tnostrc-x",
                        "p\tname\tskip\tSKIP: x\tbead", "p\tname\tdisabled\tSKIP: x\tnostrc-x", "p\tname\tskip"):
                path.write_text(bad + "\n")
                with self.assertRaises(ValueError):
                    legacy.unprovisioned_registry(path, "p")
            path.write_text("# c\np\ta\tskip\tSKIP: x\tnostrc-x\nq\tb\tdisabled\t-\tnostrc-y\n")
            self.assertEqual(set(legacy.unprovisioned_registry(path, "p")), {"a"})
            path.write_text("p\ta\tskip\tSKIP: x\tnostrc-x\np\ta\tskip\tSKIP: x\tnostrc-x\n")
            with self.assertRaises(ValueError):
                legacy.unprovisioned_registry(path, "p")
        p = s.load_inventory(ROOT / "tests/selection/inventory.json")
        claimed = {name for check in p["checks"].values() for names in (check.get("ctest_tests") or {}).values() for name in names}
        for profile in p["profiles"]:
            self.assertFalse(set(legacy.unprovisioned_registry(ROOT / legacy.UNPROVISIONED, profile)) & claimed)
        self.assertEqual(len(legacy.unprovisioned_registry(ROOT / legacy.UNPROVISIONED, "core.macos.asan")), 9)

    def test_unknown_explicit_profile_and_capability_refuse(self):
        p = policy()
        plan = s.make_plan(p, [change("app/source.c")], head="a" * 40)
        with self.assertRaisesRegex(RuntimeError, "unknown explicit profiles"):
            legacy.run(p, plan, Path("."), Path("."), {"lanes": []}, command=None, materialize=None, profiles=["core.typo"])
        with self.assertRaisesRegex(RuntimeError, "specialized adapter"):
            legacy._prefix({"unsupported"})


class LegacySignerCompositionTests(unittest.TestCase):
    def test_approval_and_ambient_authority_refuse_before_service_contact(self):
        with self.assertRaisesRegex(RuntimeError, "explicit"):
            with legacy._signer_fixture({}, ROOT, ROOT, ROOT, {}):
                self.fail("unapproved fixture entered")
        profile = {"environment": {"NOSTRC_TEST_NIP5F_APPROVAL": "unidentified-get-public-key-once"}}
        with patch.dict(os.environ, NOSTR_SIGNER_TOKEN="not-a-test-token"):
            with self.assertRaisesRegex(RuntimeError, "ambient"):
                with legacy._signer_fixture(profile, ROOT, ROOT, ROOT, {}):
                    self.fail("ambient signer authority admitted")

    def test_existing_delivery_boundary_and_cleanup_on_success_and_failure(self):
        # Unit composition only: no daemon or Linux/native acceptance is claimed.
        profile = {"environment": {"NOSTRC_TEST_NIP5F_APPROVAL": "unidentified-get-public-key-once"}}
        for fail in (False, True):
            with self.subTest(fail=fail), tempfile.TemporaryDirectory() as tmp:
                lane = Path(tmp)
                class Owned:
                    def __init__(self, *args, **kwargs):
                        self.env = {"NOSTR_SIGNER_ENDPOINT": "tcp:127.0.0.1:12345", "NOSTR_SIGNER_TOKEN": "a" * 64}
                        self.token = self.env["NOSTR_SIGNER_TOKEN"]
                        self.result = {}
                    def start(self):
                        pass
                    def snapshot(self):
                        return "(uint32 1, uint32 1, uint32 0)"
                    def finish(self):
                        self.result["finished"] = True
                config = SimpleNamespace(inputs={})
                fixture = {"prepare_fixture": lambda *args, **kwargs: config, "Signer": Owned}
                state = {}
                with patch.dict(os.environ, {"NOSTR_SIGNER_ENDPOINT": "", "NOSTR_SIGNER_TOKEN": "", "NOSTR_SIGNER_SOCK": ""}), patch.object(legacy.runpy, "run_path", return_value=fixture):
                    try:
                        with legacy._signer_fixture(profile, ROOT, ROOT, lane, state) as argv:
                            spec = Path(argv[1])
                            self.assertTrue(spec.is_file())
                            self.assertEqual(argv[0], "--resource-spec-file")
                            if fail:
                                raise RuntimeError("test interruption")
                    except RuntimeError as exc:
                        self.assertTrue(fail)
                        self.assertEqual(str(exc), "test interruption")
                self.assertFalse(spec.exists())
                self.assertTrue(state["signer"]["cleanup"]["finished"])
                self.assertEqual(state["signer"]["status"], "failed" if fail else "passed")


@unittest.skipUnless(shutil.which("cmake") and shutil.which("ctest"), "requires CMake and CTest")
class PhysicalLegacyTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="nostrc-selective-")
        self.addCleanup(self.temp.cleanup)
        self.source = Path(self.temp.name) / "source"
        self.source.mkdir()
        (self.source / "CMakeLists.txt").write_text('''cmake_minimum_required(VERSION 3.22)
project(delivery_fixture NONE)
enable_testing()
add_custom_target(default_probe ALL COMMAND ${CMAKE_COMMAND} -E touch ${CMAKE_BINARY_DIR}/built)
add_test(NAME app.unit COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME app.live COMMAND ${CMAKE_COMMAND} -E true)
set_tests_properties(app.unit PROPERTIES FIXTURES_REQUIRED seed)
add_test(NAME setup COMMAND ${CMAKE_COMMAND} -E true)
set_tests_properties(setup PROPERTIES FIXTURES_SETUP seed)
add_test(NAME cleanup COMMAND ${CMAKE_COMMAND} -E true)
set_tests_properties(cleanup PROPERTIES FIXTURES_CLEANUP seed)
add_test(NAME unowned COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME core.unit COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME fixture.unit COMMAND ${CMAKE_COMMAND} -E true)
add_test(NAME other.unit COMMAND ${CMAKE_COMMAND} -E true)
''')
        self.p = policy()
        profile = self.p["profiles"]["linux"]
        profile.update(platform={"Darwin": "macos", "Linux": "linux"}[platform.system()],
                       architecture="any", compiler="none", configure_args=["-DCMAKE_BUILD_TYPE=Debug"])
        self.argv = []

    def command(self, argv, *, cwd=None, env=None, log=None):
        self.argv.append(list(map(str, argv)))
        with open(log, "xb") as stream:
            result = subprocess.run(list(map(str, argv)), cwd=cwd, env=env, stdout=stream, stderr=subprocess.STDOUT)
        if result.returncode:
            raise RuntimeError(f"exit {result.returncode}: {log}")

    def run_plan(self, *, mode="affected", profiles=("linux",)):
        plan = s.make_plan(self.p, [change("app/source.c")], head="a" * 40, mode=mode)
        directory = Path(self.temp.name) / ("run-" + str(len(list(Path(self.temp.name).glob("run-*")))))
        directory.mkdir()
        record = {"lanes": []}
        legacy.run(self.p, plan, self.source, directory, record, command=self.command,
                   materialize=lambda *args: None, profiles=list(profiles) if profiles else None)
        return record, directory

    def test_real_default_build_selected_tests_fixtures_and_omission(self):
        record, directory = self.run_plan()
        self.assertEqual(record["status"], "partial", record)
        lane = record["lanes"][0]
        self.assertEqual(lane["fixture_closure"], ["app.live", "app.unit", "cleanup", "setup"])
        self.assertTrue(list(directory.glob("*/build/built")))
        self.assertFalse(lane["complete"])
        self.assertFalse(lane["complete_gate_eligible"])
        self.assertNotIn("unowned", lane["fixture_closure"])

    def test_host_local_default_projection_executes_affected_lane(self):
        native = sorted(legacy.DEFAULT_PROFILES[platform.system()])[0]
        self.p["profiles"][native] = self.p["profiles"].pop("linux")
        for check in self.p["checks"].values():
            check["profiles"] = [native]
            check["ctest_tests"][native] = check["ctest_tests"].pop("linux")
        record, _ = self.run_plan(profiles=None)
        self.assertEqual(record["status"], "partial", record)
        self.assertEqual(record["lanes"][0]["profile"], native)
        self.assertEqual(record["scope"], "host local defaults")

    def test_broad_runs_unowned_registration_too(self):
        record, _ = self.run_plan(mode="broad")
        self.assertEqual(record["status"], "partial", record)
        self.assertIn("unowned", record["lanes"][0]["fixture_closure"])

    def test_missing_selected_registration_fails(self):
        self.p["checks"]["app.unit"]["ctest_tests"]["linux"] = ["absent"]
        record, _ = self.run_plan()
        self.assertEqual(record["status"], "failed")
        self.assertIn("missing", record["lanes"][0]["error"])

    def test_failure_retained_not_retried(self):
        cmake = self.source / "CMakeLists.txt"
        cmake.write_text(cmake.read_text().replace("NAME app.unit COMMAND ${CMAKE_COMMAND} -E true", "NAME app.unit COMMAND ${CMAKE_COMMAND} -E false"))
        record, directory = self.run_plan()
        self.assertEqual(record["status"], "failed")
        self.assertEqual(sum("--output-on-failure" in argv for argv in self.argv), 1)
        self.assertTrue(list(directory.glob("*/legacy-result.json")))

    def test_guards_run_with_no_selected_runtime_checks(self):
        script = self.source / "scripts/check-unsequenced-args.py"
        script.parent.mkdir(exist_ok=True)
        script.write_text('from pathlib import Path\nPath("guard-ran").touch()\n')
        selected = s.make_plan(self.p, [change("docs/notes.md")], head="a" * 40)
        directory = Path(self.temp.name) / "guards"
        directory.mkdir()
        record = {"lanes": []}
        legacy.run(self.p, selected, self.source, directory, record, command=self.command,
                   materialize=lambda *args: None, profiles=["linux"])
        self.assertTrue((self.source / "guard-ran").exists())
        self.assertEqual(record["lanes"], [])
        self.assertEqual(len(record["guards"]), 1)


@unittest.skipUnless(shutil.which("cmake") and shutil.which("ctest"), "requires CMake and CTest")
class GateEntrypointTests(PhysicalLegacyTests):
    def setUp(self):
        super().setUp()
        for relative in ("scripts/test-gate.sh", "scripts/test_selection.py", "scripts/test_selection_subset.py",
                         "scripts/test_selection_macos_nip5f_tcp.py", "scripts/test_selection_legacy.py",
                         "scripts/ctest_quarantine.py"):
            target = self.source / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(ROOT / relative, target)
        # This fixture does not exercise a keychain backend. Pin that the
        # adapter invokes the read-only guard around execution, without
        # requiring any particular developer login-keychain configuration.
        (self.source / "scripts/check-macos-keychain.sh").write_text("#!/bin/sh\necho fixture-read-only-guard\n")
        (self.source / "tests/selection").mkdir(parents=True)
        (self.source / "tests/selection/inventory.json").write_text(json.dumps(self.p))
        (self.source / "app").mkdir()
        (self.source / "app/source.c").write_text("base\n")
        self.git("init", "-q")
        self.git("config", "user.name", "Delivery Test")
        self.git("config", "user.email", "delivery@example.invalid")
        self.git("add", "-A")
        self.git("commit", "-qm", "fixture")
        self.base = self.git("rev-parse", "HEAD")
        (self.source / "app/source.c").write_text("changed\n")
        self.git("commit", "-qam", "app change")
        self.head = self.git("rev-parse", "HEAD")

    def git(self, *args):
        return subprocess.check_output(["git", "-C", str(self.source), *args], stderr=subprocess.PIPE).decode().strip()

    def gate(self, *args, profile="linux", exit_code=0):
        evidence = Path(self.temp.name) / "evidence"
        result = subprocess.run(["bash", str(self.source / "scripts/test-gate.sh"), "--repo", str(self.source),
                                 "--profile", profile, *([] if "--plan" in args else ["--base", self.base]),
                                 "--evidence-dir", str(evidence), *args],
                                capture_output=True, text=True, env=dict(os.environ, PYTHONDONTWRITEBYTECODE="1"))
        self.assertEqual(result.returncode, exit_code, result.stdout + result.stderr)
        path = next(evidence.glob("*/adapter-receipt.json"))
        return json.loads(path.read_text()), path.parent

    def test_default_entrypoint_uses_real_legacy_runner(self):
        record, directory = self.gate("--head", self.head)
        self.assertEqual(record["execution_api"], "legacy CMake/CTest")
        self.assertEqual(record["status"], "partial")
        self.assertTrue(list(directory.glob("*/legacy-*/build/built")))
        self.assertEqual(len(self.git("worktree", "list").splitlines()), 1)

    def test_grotto_named_quarantine_preserves_gate_failures(self):
        native = "grotto.linux"
        asan = "grotto.linux.asan_ubsan"
        profile = self.p["profiles"].pop("linux")
        self.p["profiles"].update({native: profile, asan: dict(profile, instrumentation="asan_ubsan")})
        for check in self.p["checks"].values():
            names = check["ctest_tests"].pop("linux")
            names = ["groundhog-nip29-service" if name == "app.unit" else name for name in names]
            check.update(profiles=[native, asan], ctest_tests={native: names, asan: names})
        inventory = self.source / "tests/selection/inventory.json"
        inventory.write_text(json.dumps(self.p))
        registry = ROOT / "scripts/grotto-ci-quarantine.tsv"
        # The fixture drives the real adapter on macOS too; only the fixture's
        # platform column is translated, not the instrumentation suffix.
        (self.source / "scripts/grotto-ci-quarantine.tsv").write_text(
            registry.read_text().replace("linux", profile["platform"])
            # No real linux-asan entry remains; keep that platform lookup covered.
            + f"{profile['platform']}-asan\tgroundhog-nip29-service\tnostrc-q1974\n")
        (self.source / "probe.py").write_text('''import os, signal, sys
from pathlib import Path

name, mode = Path(sys.argv[1]).read_text().split()
if name == sys.argv[2]:
    print('known baseline failure', flush=True)
    if mode == 'sanitizer':
        print('ERROR: AddressSanitizer: synthetic report', flush=True)
    if mode == 'abort':
        os.abort()
    os.kill(os.getpid(), signal.SIGTRAP)
''')
        cmake = self.source / "CMakeLists.txt"
        source = cmake.read_text()
        for name in ("app.unit", "app.live"):
            registration = "groundhog-nip29-service" if name == "app.unit" else name
            source = source.replace(f"add_test(NAME {name} COMMAND ${{CMAKE_COMMAND}} -E true)",
                f'add_test(NAME {registration} COMMAND "{sys.executable}" "${{CMAKE_SOURCE_DIR}}/probe.py" '
                f'"${{CMAKE_SOURCE_DIR}}/app/source.c" {registration})')
            source = source.replace(f'set_tests_properties({name} ', f'set_tests_properties({registration} ')
            source += f'\nset_tests_properties({registration} PROPERTIES ENVIRONMENT "PYTHONPATH=${{CMAKE_SOURCE_DIR}}/scripts")\n'
        cmake.write_text(source)
        self.git("add", "-A")
        self.git("commit", "-qm", "Grotto quarantine fixture")
        self.base = self.git("rev-parse", "HEAD")
        for profile_id, inputs, outcome, detail in (
            (native, "groundhog-nip29-service known", 0, "quarantined_failure"),
            (native, "groundhog-nip29-service abort", 0, "quarantined_failure"),
            (asan, "groundhog-nip29-service known", 0, "quarantined_failure"),
            (native, "app.live known", 1, "CTest failed: app.live"),
            (asan, "groundhog-nip29-service sanitizer", 1, "CTest sanitizer report: groundhog-nip29-service"),
        ):
            with self.subTest(profile=profile_id, inputs=inputs):
                (self.source / "app/source.c").write_text(inputs + "\n")
                self.git("commit", "-qam", inputs, "--allow-empty")
                record, directory = self.gate("--head", self.git("rev-parse", "HEAD"),
                                              profile=profile_id, exit_code=outcome)
                lane = record["executions"][0]["lanes"][0]
                if outcome:
                    self.assertEqual(lane["status"], "failed", lane)
                    self.assertIn(detail, lane["error"])
                else:
                    self.assertEqual(lane["outcome"], detail, lane)
                    self.assertEqual(lane["failed_executions"], ["groundhog-nip29-service"])
                    self.assertEqual(lane["quarantine_beads"], ["nostrc-q1974"])
                    self.assertEqual(lane["sanitizer_reports"], [])
                self.assertEqual(len(list(directory.rglob("ctest.xml"))), 1)
                shutil.rmtree(directory.parent)

    def test_saved_plan_keeps_ordinary_execution_and_exact_identity(self):
        plan = s.make_plan(self.p, [change("app/source.c")], head=self.head, base=self.base, context="local")
        path = Path(self.temp.name) / "saved-plan.json"
        s.write_json(path, plan)
        record, directory = self.gate("--head", self.head, "--plan", str(path))
        self.assertEqual(record["execution_api"], "legacy CMake/CTest")
        self.assertEqual(record["executions"][0]["plan_id"], plan["plan_id"])
        self.assertEqual(record["executions"][0]["status"], "partial")
        self.assertTrue(list(directory.glob("*/legacy-*/build/built")))
        self.assertEqual(len(self.git("worktree", "list").splitlines()), 1)

    def test_saved_plan_explicit_attested_and_custody_stay_diagnostic(self):
        plan = s.make_plan(self.p, [change("app/source.c")], head=self.head, base=self.base, context="local")
        path = Path(self.temp.name) / "saved-plan.json"
        s.write_json(path, plan)
        # Mode selection only, not kernel qualification: the explicit legacy
        # custody value needs no host-specific launcher even during checkout.
        for flags in (("--execution", "attested"), ("--native-custody", "legacy")):
            with self.subTest(flags=flags), tempfile.TemporaryDirectory() as tmp:
                result = subprocess.run(["bash", str(self.source / "scripts/test-gate.sh"),
                    "--repo", str(self.source), "--head", self.head, "--plan", str(path),
                    "--profile", "linux", "--explain", "--evidence-dir", tmp, *flags],
                    capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                record = json.loads(next(Path(tmp).glob("*/adapter-receipt.json")).read_text())
                self.assertEqual(record["execution_api"], "test-plan.py resolve/run")
                self.assertEqual(record["status"], "planned")
                self.assertFalse(record["complete_gate_eligible"])

    def test_full_alias_is_real_broad_ctest_execution(self):
        record, _ = self.gate("--head", self.head, "--full")
        lane = record["executions"][0]["lanes"][0]
        self.assertIn("unowned", lane["fixture_closure"])
        self.assertEqual(lane["test_outcomes"]["unowned"], "passed")
        self.assertFalse(lane["complete_gate_eligible"])

    def test_explain_is_plan_only_and_preserves_real_index(self):
        (self.source / "app/source.c").write_text("dirty, not executable\n")
        index = self.source / ".git/index"
        original = index.read_bytes()
        record, directory = self.gate("--explain")
        self.assertEqual(record["status"], "planned")
        self.assertEqual(index.read_bytes(), original)
        self.assertFalse(list(directory.rglob("CMakeCache.txt")))
        self.assertFalse(list(directory.rglob("ctest.xml")))
        self.assertEqual(len(self.git("worktree", "list").splitlines()), 1)


if __name__ == "__main__":
    unittest.main()

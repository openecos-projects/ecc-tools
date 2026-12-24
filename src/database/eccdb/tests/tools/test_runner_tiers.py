"""Exercise EccDB test groups against a temporary CTest project."""

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest


REPO = Path(__file__).resolve().parents[5]
RUNNER = Path(__file__).resolve().with_name("run_tests.sh")
CASES = {
    "Core.Pass": ("core",),
    "Bundled.Pass": ("bundled",),
    "Live.Bundled": ("live", "live_bundled"),
    "Live.External": ("live",),
    "External.Pass": ("external",),
    "Large.Pass": ("large",),
    "Stress.Pass": ("stress",),
    "Host.Pass": ("host",),
    "Host.Skip": ("host",),
}
LARGE_FLAGS = ("ECCDB_RUN_LARGE_DEF_TESTS", "ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS")
EXTERNAL_INPUTS = ("ECCDB_ICS55_V2_ROOT", "ECCDB_ISPD19_ROOT", "OPENROAD_SOURCE_DIR", "ECCDB_ROUTED_DEF")


class RunnerTiersTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.executed = root / "executed.jsonl"
        self.results = root / "results"
        self.compile_marker = root / "cmake-called"
        probe = root / "probe.py"
        probe.write_text(textwrap.dedent(f"""
            import json
            import os
            from pathlib import Path
            import sys

            keys = {LARGE_FLAGS + EXTERNAL_INPUTS!r}
            with Path(__file__).with_name("executed.jsonl").open("a") as stream:
                record = [sys.argv[1], {{key: os.environ[key] for key in keys if key in os.environ}}]
                print(json.dumps(record), file=stream)
            sys.exit(77 if sys.argv[1] == "Host.Skip" else 0)
        """))
        cmake = root / "bin" / "cmake"
        cmake.parent.mkdir()
        cmake.write_text('#!/bin/sh\n: > "$RUNNER_TEST_COMPILE_MARKER"\nexit 97\n')
        cmake.chmod(0o755)

        project = []
        for name, tiers in CASES.items():
            labels = ";".join(f"eccdb_{tier}" for tier in tiers)
            project.append(f'add_test("{name}" "{sys.executable}" "{probe}" "{name}")')
            project.append(f'set_tests_properties("{name}" PROPERTIES LABELS "{labels}" SKIP_RETURN_CODE 77)')
        for build in (root / "local", root / "diff"):
            build.mkdir()
            (build / "CTestTestfile.cmake").write_text("\n".join(project) + "\n")
            (build / "CMakeCache.txt").write_text(textwrap.dedent(f"""
                ECCDB_ECC_TOOLS_ROOT:PATH={REPO}
                ECCDB_STANDALONE_LEF_DEF:BOOL=ON
                ECCDB_BUILD_TESTS:BOOL=ON
                ECCDB_TEST_DATA_ROOT:PATH={REPO}
            """).lstrip())

        self.env = {
            key: value for key, value in os.environ.items()
            if not key.startswith(("ECCDB_", "OPENDB_", "OPENROAD_"))
        }
        self.env.update(
            PATH=f'{cmake.parent}{os.pathsep}{os.environ["PATH"]}',
            RUNNER_TEST_COMPILE_MARKER=str(self.compile_marker),
            ECCDB_SRC=str(REPO),
            ECCDB_WORKSPACE=str(root),
            ECCDB_TEST_DATA_ROOT=str(REPO),
            ECCDB_LOCAL_BUILD=str(root / "local"),
            ECCDB_DIFF_BUILD=str(root / "diff"),
            ECCDB_RESULTS_ROOT=str(self.results),
            OPENDB_PYTHON=str(root / "missing-opendb-python"),
            OPENDB_TCL=str(root / "missing-openroad"),
            LC_ALL="C",
        )

    def run_runner(self, *args, env=None):
        return subprocess.run(
            ["bash", str(RUNNER), *args], env=self.env if env is None else env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30,
        )

    def records(self):
        if not self.executed.exists():
            return []
        return [json.loads(line) for line in self.executed.read_text().splitlines()]

    def test_list_is_read_only_and_selects_groups(self):
        groups = {
            (): {"Core.Pass", "Bundled.Pass"},
            ("local",): {"Core.Pass", "Bundled.Pass"},
            ("bundled",): {"Bundled.Pass"},
            ("live",): {"Live.Bundled", "Live.External"},
            ("live-bundled",): {"Live.Bundled"},
            ("external",): {"External.Pass"},
            ("large",): {"Large.Pass"},
            ("stress",): {"Stress.Pass"},
            ("host",): {"Host.Pass", "Host.Skip"},
        }
        for group, expected in groups.items():
            with self.subTest(group=group):
                result = self.run_runner("list", *group)
                self.assertEqual(result.returncode, 0, result.stdout)
                listed = set(result.stdout.splitlines())
                self.assertEqual(listed.intersection(CASES), expected, result.stdout)
                self.assertIn(f"Total Tests: {len(expected)}", listed, result.stdout)
        self.assertFalse(self.executed.exists())
        self.assertFalse(self.compile_marker.exists())
        self.assertFalse(self.results.exists())

    def test_filter_uses_ctest_regex_within_group(self):
        result = self.run_runner("test", "bundled", "--no-build", "--filter", r"^(Bundled|Core)[.]Pass$")
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.records(), [["Bundled.Pass", {}]])

    def test_empty_filter_is_an_error(self):
        for command in ("list", "test"):
            for pattern in ("^NoMatch$", ""):
                with self.subTest(command=command, pattern=pattern):
                    result = self.run_runner(command, "large", "--no-build", "--filter", pattern)
                    self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertFalse(self.executed.exists())

    def test_live_bundled_needs_runtime_but_not_external_inputs(self):
        missing = self.run_runner("test", "live-bundled", "--no-build")
        self.assertNotEqual(missing.returncode, 0, missing.stdout)
        self.assertIn("OPENDB_TCL", missing.stdout)
        self.assertFalse(self.executed.exists())
        env = {**self.env, **dict.fromkeys(EXTERNAL_INPUTS, "/missing"), "OPENDB_TCL": sys.executable}
        result = self.run_runner("test", "live-bundled", "--no-build", env=env)
        self.assertEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.records(), [["Live.Bundled", {}]])

    def test_default_local_and_stress_clear_external_settings(self):
        env = {**self.env, **dict.fromkeys(LARGE_FLAGS, "1"), **dict.fromkeys(EXTERNAL_INPUTS, "/missing")}
        local = self.run_runner("test", "--no-build", env=env)
        self.assertEqual(local.returncode, 0, local.stdout)
        self.assertCountEqual(self.records(), [["Core.Pass", {}], ["Bundled.Pass", {}]])
        self.executed.unlink()
        stress = self.run_runner("test", "stress", "--no-build", env=env)
        self.assertEqual(stress.returncode, 0, stress.stdout)
        self.assertEqual(self.records(), [["Stress.Pass", {}]])

    def test_large_enables_both_large_flags(self):
        result = self.run_runner("test", "large", "--no-build")
        self.assertEqual(result.returncode, 0, result.stdout)
        records = self.records()
        self.assertEqual(len(records), 1, records)
        name, settings = records[0]
        self.assertEqual(name, "Large.Pass")
        self.assertEqual({flag: settings.get(flag) for flag in LARGE_FLAGS}, dict.fromkeys(LARGE_FLAGS, "1"))

    def test_skip_in_new_group_is_an_error(self):
        passing = self.run_runner("test", "host", "--no-build", "--filter", "^Host[.]Pass$")
        self.assertEqual(passing.returncode, 0, passing.stdout)
        skipped = self.run_runner("test", "host", "--no-build", "--filter", "^Host[.]Skip$")
        self.assertNotEqual(skipped.returncode, 0, skipped.stdout)
        self.assertEqual(self.records(), [["Host.Pass", {}], ["Host.Skip", {}]])


if __name__ == "__main__":
    unittest.main()

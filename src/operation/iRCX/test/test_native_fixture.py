"""Tests for the native RCX smoke fixture."""

import json
from pathlib import Path
import tempfile
import unittest

from native_fixture import check_nonzero_parasitics, prepare_rcx_config


SPEF = '*SPEF "IEEE 1481-1998"\n*D_NET n 1\n*CAP\n1 n:1 1\n*RES\n1 n:1 n:2 2\n*END\n'


class NativeFixtureTest(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.work = Path(self.directory.name)
        self.config = self.work / "rcx_ecc.json"
        self.original = '{"thread_num": 2, "output": "./output"}\n'
        self.config.write_text(self.original)
        self.manifest = {
            "work_dir": str(self.work),
            "output_dir": str(self.work / "output"),
            "config": {"rcx_ecc": str(self.config)},
        }

    def test_minimal_config_uses_module_fixtures_without_rewriting_source(self):
        config_path = prepare_rcx_config(self.manifest)
        config = json.loads(config_path.read_text())
        self.assertEqual(self.config.read_text(), self.original)
        self.assertEqual(config["thread_num"], 2)
        self.assertEqual(config["output"], self.manifest["output_dir"])
        fixture = Path(__file__).resolve().parent / "fixtures" / "native"
        mapping = Path(config["mapping_file"])
        self.assertEqual(mapping, fixture / "layers.map")
        self.assertTrue(mapping.is_file())
        corner = config["corners"][0]
        self.assertEqual(corner["name"], "TYPICAL")
        self.assertEqual(corner["temperature"], [25])
        process = Path(corner["process_file"])
        self.assertEqual(process, fixture / "nominal.itf")
        self.assertTrue(process.is_file())
        captab = Path(corner["captab_file"])
        self.assertEqual(captab.parent, config_path.parent)
        self.assertTrue(captab.is_file())

    def test_rcx_smoke_requires_positive_capacitance_and_resistance(self):
        spef_path = self.work / "gcd_TYPICAL_25C.spef"
        spef_path.write_text(SPEF)
        check_nonzero_parasitics(spef_path)
        for text, error in (
            (SPEF.replace("*D_NET n 1", "*D_NET n 0"), "capacitance"),
            (SPEF.replace("1 n:1 n:2 2", "1 n:1 n:2 0"), "resistance"),
        ):
            with self.subTest(error=error):
                spef_path.write_text(text)
                with self.assertRaisesRegex(AssertionError, error):
                    check_nonzero_parasitics(spef_path)

    def test_fixed_table_covers_the_stack_and_is_reproducible(self):
        config = json.loads(prepare_rcx_config(self.manifest).read_text())
        captab = Path(config["corners"][0]["captab_file"])
        original = captab.read_text()
        headers = [line for line in original.splitlines() if line.startswith("P ")]
        self.assertEqual(len(headers), 168)
        self.assertEqual(len(set(headers)), 168)
        self.assertIn("P MET1 SUBSTRATE MET2 0.1", headers)
        self.assertIn("P MET4 MET2 T4M2 1", headers)
        self.assertIn("P RDL T4M2 - 1", headers)
        for block in original.split("\n\n"):
            rows = [line for line in block.splitlines() if line and not line.startswith(("#", "P "))]
            self.assertEqual(len(rows), 16)
            self.assertIn("-1 -1 0.142 0 0", rows)
            self.assertIn("0.1 1 0.11 0.1 0.01", rows)
            for row in rows:
                self.assertEqual(len(row.split()), 5)
                self.assertTrue(all(float(value) >= 0 for value in row.split()[2:]))
        prepare_rcx_config(self.manifest)
        self.assertEqual(captab.read_text(), original)


if __name__ == "__main__":
    unittest.main()

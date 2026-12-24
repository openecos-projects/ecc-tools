"""Verify checked-in EccDB inputs and goldens without loading EDA tools."""

import hashlib
import json
from pathlib import Path
import unittest


ROOT = Path(__file__).resolve().parents[1] / "fixtures"


class FixtureCatalogTest(unittest.TestCase):
    def test_dataset_directories_match_catalog(self):
        catalog = json.loads((ROOT / "catalog.json").read_text())
        directories = {path.relative_to(ROOT).as_posix() for path in ROOT.glob("*/*") if path.is_dir()}
        self.assertTrue(directories)
        self.assertEqual(directories, set(catalog))

    def test_bundled_inputs_and_goldens_are_catalogued(self):
        catalog = json.loads((ROOT / "catalog.json").read_text())
        for name, dataset in catalog.items():
            with self.subTest(dataset=name):
                directory = ROOT / name
                files = set()
                for section in ("input", "golden"):
                    paths = {
                        path.relative_to(directory).as_posix()
                        for path in (directory / section).rglob("*")
                        if path.is_file()
                    }
                    self.assertTrue(paths, f"{name} has no {section} files")
                    files.update(paths)
                self.assertEqual(files, set(dataset["sha256"]))

    def test_dataset_contents(self):
        catalog = json.loads((ROOT / "catalog.json").read_text())
        for name, dataset in catalog.items():
            with self.subTest(dataset=name):
                directory = ROOT / name
                for relative, expected in dataset["sha256"].items():
                    path = directory / relative
                    self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), expected, str(path))


if __name__ == "__main__":
    unittest.main()

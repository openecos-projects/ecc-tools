"""Tests for the native RCX smoke fixture."""

import gzip
import json
from pathlib import Path
import struct
import tempfile
import unittest
import zlib

if __package__:
    from .native_fixture import check_nonzero_parasitics, prepare_rcx_config
else:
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
        self.assertEqual(captab, fixture / "nominal.captab")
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

    def test_signoff_fixture_is_reused_and_has_valid_integrity_checks(self):
        def table():
            config = json.loads(prepare_rcx_config(self.manifest).read_text())
            return Path(config["corners"][0]["captab_file"]).read_bytes()

        original = table()
        self.assertEqual(original[:2], b"\x1f\x8b")
        self.assertEqual(original[4:8], bytes(4))
        binary = gzip.decompress(original)
        self.assertEqual(binary[:16], b"IRCX_CAPTAB" + bytes(5))
        # The lateral window, geometry scale and background permittivity follow the magic directly.
        header = struct.Struct("<dddI")
        window, scale, er, fingerprint_size = header.unpack_from(binary, 16)
        self.assertEqual((window, scale, er), (8.0, 1.0, 1.0))
        offset = 16 + header.size + fingerprint_size
        for value in (b"physical-post-etch", b"fast"):
            field = struct.pack("<I", len(value)) + value
            self.assertEqual(binary[offset:offset + len(field)], field)
            offset += len(field)
        self.assertEqual(zlib.crc32(binary[:-4]), int.from_bytes(binary[-4:], "little"))
        self.assertEqual(table(), original)


if __name__ == "__main__":
    unittest.main()

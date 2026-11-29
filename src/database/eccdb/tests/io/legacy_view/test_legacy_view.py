# SPDX-License-Identifier: MulanPSL-2.0

import json
import struct
from pathlib import Path

import pytest
from ecc_py import eccdb

TOOLS = Path(__file__).resolve().parents[6]
FIXTURE = TOOLS / "test/native/fixtures/ilvs-ecc-py"
GCD = Path("/tmp/wp01_gcd_ics55v2/gcd_proj/default")
GCD_DEF = GCD / "12_filler_ecc/output/gcd_filler.def.gz"


def _check_snapshot(manifest):
    fields = dict(line.split("=", 1) for line in manifest.read_text().splitlines())
    assert fields["schema_version"] == "1"
    for name in (
        "meta",
        "shapes",
        "owners",
        "payload",
        "names",
        "name_index",
        "sidmap",
        "delta",
        "view",
        "clock_tree_meta",
        "clock_tree_nodes",
        "clock_tree_edges",
        "clock_tree_timing",
        "clock_tree_strings",
    ):
        assert (manifest.parent / fields[name]).read_bytes()[:8] == b"10MOEGCE"
    png = (manifest.parent / "thumbnail.png").read_bytes()
    assert png.startswith(b"\x89PNG\r\n\x1a\n")
    assert struct.unpack_from(">II", png, 16) == (1024, 1024)
    return fields


def test_exports_drc_and_native_metrics(tmp_path):
    db = eccdb.Database.open_lef_def(
        [FIXTURE / "tech.lef", FIXTURE / "cells.lef"], FIXTURE / "design.def"
    )
    db.packs.add_drc_violation(eccdb.Rect(0, 0, 10, 10), "spacing", "M1", [], 50)
    manifest = db.export_legacy_view(tmp_path / "view")
    fields = _check_snapshot(manifest)
    drc = json.loads((manifest.parent / fields["drc"]).read_text())["drc"]
    assert drc["distribution"]["spacing"]["layers"]["M1"]["list"] == [
        {"llx": 0, "lly": 0, "urx": 10, "ury": 10, "net": [], "inst": [], "required_size": 50}
    ]
    assert db.report_summary()["Design Statis"]["num_instances"] == 2
    assert db.placement_eval()["placed_instances"] == 2


@pytest.mark.skipif(not GCD_DEF.is_file(), reason="ICS55 v2 gcd fixture unavailable")
def test_gcd_dispatch_and_view(tmp_path):
    inputs = json.loads((GCD / "config/db_ecc.json").read_text())["INPUT"]
    db = eccdb.Database.open_lef_def([inputs["tech_lef_path"], *inputs["lef_paths"]], GCD_DEF)
    tools = eccdb.supported_tools()
    assert len(set(tools)) == len(tools) == 10
    revision = db.revision
    db.run_drc(options={"temp_directory_path": str(tmp_path / "drc"), "thread_number": 2})
    assert (tmp_path / "drc/violation_map.json").is_file()

    rcx = json.loads((GCD / "config/rcx_ecc.json").read_text())
    rcx["thread_num"] = 2
    rcx["output"] = str(tmp_path / "rcx")
    rcx["corners"] = rcx["corners"][:1]
    spef = tmp_path / "rcx/spef_writer/gcd_TYPICAL_25C.spef"
    rcx["corners"][0]["spef_file"] = [{"25": str(spef)}]
    config = tmp_path / "rcx.json"
    config.write_text(json.dumps(rcx))
    db.run_rcx(config)
    assert spef.stat().st_size > 0
    assert db.revision == revision
    fields = _check_snapshot(db.export_legacy_view(tmp_path / "view"))
    assert fields["design_name"] == "gcd"
    assert fields["dbu_per_micron"] == "1000"
    assert db.report_summary()["Design Layout"]["core_bounding_width"] == 54.6
    assert db.placement_eval()["hpwl_dbu"] > 0

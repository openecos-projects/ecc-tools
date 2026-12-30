# SPDX-License-Identifier: MulanPSL-2.0

import json
import struct
from pathlib import Path

from ecc_py import eccdb


FIXTURES = Path(__file__).resolve().parents[1] / "native" / "fixtures"


def test_replay_geometry():
    fixture = FIXTURES / "ilvs-ecc-py"
    db = eccdb.Database.open_lef_def([fixture / "tech.lef", fixture / "cells.lef"], fixture / "design.def")
    capture = db.replay_geometry()
    assert db.replay_geometry() == capture
    scene = json.loads(capture)
    assert scene["die"] == {"kind": "die", "name": "", "bbox": [0, 0, 4000, 1000], "layer": "0"}
    assert scene["inst:U0"] == {
        "kind": "instance",
        "name": "U0",
        "master": "BUF",
        "bbox": [1000, 0, 2000, 1000],
        "orient": 1,
        "fixed": False,
        "placed": True,
        "pins": {"A": {"net": "IN", "position": [1050, 500]}, "Y": {"net": "MID", "position": [1950, 500]}},
    }
    wires = {obj["name"]: obj for key, obj in scene.items() if key.startswith("g:wire:")}
    assert wires["MID"]["segment"] == {"begin": [1950, 500], "end": [2050, 500], "width": 100}
    assert {obj["name"] for obj in scene.values() if obj["kind"] == "pin"} == {"IN", "OUT"}


def test_filler_replay_patches_include_committed_instances(tmp_path, monkeypatch):
    fixture = FIXTURES / "imj-ecc-py"
    db = eccdb.Database.open_lef_def([fixture / "tech.lef", fixture / "cells.lef"], fixture / "design.def")
    before = json.loads(db.replay_geometry())
    capture = tmp_path / "replay"
    monkeypatch.setenv("ECC_REPLAY_CAPTURE_DIR", str(capture))
    db.run_mj(options={"operation": "filler", "filler": "FILL2 FILL1", "temp_directory_path": str(tmp_path / "mj")})
    frames = sorted((json.loads(path.read_text()) for path in capture.glob("*.json")), key=lambda frame: frame["sequence"])
    assert frames[0]["phase"] == "filler_start"
    added = {}
    for frame in frames[1:]:
        assert (frame["phase"], frame["scope"], frame["state_domain"]) == ("filler_row", "patch", "native_committed")
        assert len({obj["bbox"][1] for obj in frame["objects"].values()}) == 1
        assert not (added.keys() & frame["objects"].keys())
        added.update(frame["objects"])
    after = json.loads(db.replay_geometry())
    assert added and added.keys() == after.keys() - before.keys()
    assert added == {key: {field: value for field, value in after[key].items() if field != "pins"} for key in added}


def test_antenna_replay_publishes_dbu_display(tmp_path):
    fixture = FIXTURES / "imj-antenna"
    db = eccdb.Database.open_lef_def([fixture / "tech.lef", fixture / "gate.lef"], fixture / "violation.def")
    step_json = tmp_path / "antenna_check.json"
    db.run_mj(options={"operation": "antenna", "step_json": str(step_json), "temp_directory_path": str(tmp_path / "mj")})
    data = step_json.with_suffix(".gdisplay").read_bytes()
    magic, _, encoding, metadata_size, _, count, _ = struct.unpack_from("<8sIIIIQQ", data)
    metadata = json.loads(data[40:40 + metadata_size])
    assert (magic, encoding, count) == (b"ECOSDSP1", 2, 1)
    assert metadata == {
        "kind": "antenna", "key": "antenna", "label": "Antenna violations",
        "coordinate_unit": "dbu", "dbu_per_micron": 1000,
    }

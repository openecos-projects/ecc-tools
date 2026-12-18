# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

import gzip
import json
import os
import struct
from pathlib import Path

import pytest
from ecc_py import eccdb

FIXTURE = Path(__file__).resolve().parents[1] / "fixtures" / "gcd" / "v2"


@pytest.fixture
def gcd_inputs(tmp_path):
    pdk = os.environ.get("ECC_PDK_ROOT")
    if not pdk:
        pytest.skip("set ECC_PDK_ROOT to the ICS55 v2 PDK to run native GCD step reports")
    config = json.loads((FIXTURE / "config/db_ecc.json").read_text())["INPUT"]

    def pdk_path(name):
        return Path(pdk) / Path(name).relative_to("icsprout55-pdk")

    lefs = [pdk_path(name) for name in [config["tech_lef_path"], *config["lef_paths"]]]
    libs = [pdk_path(name) for name in config["lib_path"]]
    if not all(path.is_file() for path in lefs + libs):
        pytest.skip("ECC_PDK_ROOT does not contain the required ICS55 v2 LEFs and Liberty files")

    def open_design(stage):
        definition = tmp_path / f"{stage}.def"
        definition.write_bytes(gzip.decompress((FIXTURE / "input" / f"{stage}_in.def.gz").read_bytes()))
        return eccdb.Database.open_lef_def(lefs, definition)

    return open_design, libs


def _clock_tree_round_trip(db, tmp_path, *, stage, source, status, has_timing):
    summary = db.packs.clock_tree_summary()
    assert (summary["stage"], summary["analysis_source"], summary["status"]) == (stage, source, status)
    assert summary["clocks"] > 0
    assert summary["roots"] > 0
    assert summary["nodes"] > summary["roots"]
    assert summary["edges"] > 0
    assert bool(summary["timings"]) == has_timing

    archive = tmp_path / "clock.edb"
    db.write_binary(archive, codec="zlib")
    restored = eccdb.Database.open_binary(archive)
    assert restored.packs.clock_tree_summary() == summary
    return restored


def _chunk_kinds(archive):
    bundle = archive.read_bytes()
    toc_offset, chunk_count = struct.unpack_from("<QI", bundle, 48)
    return {struct.unpack_from("<I", bundle, toc_offset + i * 40)[0] for i in range(chunk_count)}


def test_topology_capture_round_trip_and_clear(gcd_inputs, tmp_path):
    open_design, _ = gcd_inputs
    db = open_design("cts")
    db.packs.capture_clock_tree_topology()
    restored = _clock_tree_round_trip(db, tmp_path, stage=1, source=0, status=2, has_timing=False)
    assert 0x000F in _chunk_kinds(tmp_path / "clock.edb")  # PackClockTreePod

    restored.packs.clear_clock_tree()
    assert restored.packs.clock_tree_summary() is None
    cleared = tmp_path / "cleared.edb"
    restored.write_binary(cleared)
    assert 0x000F not in _chunk_kinds(cleared)
    assert eccdb.Database.open_binary(cleared).packs.clock_tree_summary() is None


def test_topology_capture_without_clocks():
    db = eccdb.Database.create_empty()
    db.packs.capture_clock_tree_topology()
    summary = db.packs.clock_tree_summary()
    assert (summary["status"], summary["clocks"], summary["nodes"]) == (1, 0, 0)


@pytest.mark.parametrize("load_mask", ["full", "netlist_only"])
def test_sta_captures_filler_clock_tree(gcd_inputs, tmp_path, load_mask):
    open_design, libs = gcd_inputs
    archive = tmp_path / "routed.edb"
    open_design("harden").write_binary(archive)
    db = eccdb.Database.open_binary(archive, load_mask=load_mask)
    db.run_sta(FIXTURE / "config/sta_ecc.json", {
        "liberty_files": list(map(str, libs)),
        "sdc_file": str(FIXTURE / "config/gcd.sdc"),
        "spef_file": str(FIXTURE / "spef/gcd_TYPICAL_25C.spef"),
        "temp_directory_path": str(tmp_path),
        "output_timing_reports": 0,
        "output_timing_features": 0,
        "capture_clock_tree": True,
        "clock_tree_stage": "filler",
        "clock_tree_rc_corner": "TYPICAL",
        "clock_tree_liberty_corner": "TYP",
        "clock_tree_temperature_c": 25.0,
        "clock_tree_diagnostics": ["Fixture TYPICAL parasitics"],
    })
    summary = db.packs.clock_tree_summary()
    assert (summary["rc_corner"], summary["liberty_corner"], summary["temperature_c"]) == ("TYPICAL", "TYP", 25.0)
    assert "Fixture TYPICAL parasitics" in summary["diagnostics"]
    _clock_tree_round_trip(db, tmp_path, stage=3, source=2, status=4, has_timing=True)


def test_native_cts_writes_qor_and_fast_sta_reports(gcd_inputs, tmp_path):
    open_design, libs = gcd_inputs
    db = open_design("cts")
    initial_instances = db.netlist.instance_count()
    summary = tmp_path / "cts.step.json"
    timing = tmp_path / "cts.timing.json"
    db.run_cts(FIXTURE / "config/cts_ecc.json", {
        "liberty_files": list(map(str, libs)),
        "sdc_file": str(FIXTURE / "config/gcd.sdc"),
        "work_dir": str(tmp_path),
        "step_json": str(summary),
        "timing_json": str(timing),
        "capture_clock_tree": True,
    })

    cts = json.loads(summary.read_text())["cts"]
    added_buffers = db.netlist.instance_count() - initial_instances
    assert cts["buffer_num"] == added_buffers > 0
    assert cts["buffer_area"] > 0
    assert 0 < cts["clock_path_min_buffer"] <= cts["clock_path_max_buffer"]
    assert 0 < cts["max_clock_wirelength"] <= cts["total_clock_wirelength"]
    assert cts["max_level_of_clock_tree"] > 0

    facts = json.loads(timing.read_text())
    assert facts["availability"] == "available"
    assert facts["analysis_stage"] == "cts_fast_sta_post_optimization"
    assert facts["clock_count"] == len(facts["clocks"]) == 1
    clock = facts["clocks"][0]
    assert clock["sink_count"] == 36
    assert clock["leaf_sink_count"] == 34
    assert clock["gate_input_count"] == 2
    # One root, all sink pins (including gate inputs), the gate outputs,
    # and both pins of every buffer inserted into this single clock tree.
    tree = db.packs.clock_tree_summary()
    assert tree["roots"] == 1
    assert tree["nodes"] == 1 + clock["sink_count"] + clock["gate_input_count"] + 2 * added_buffers
    assert tree["edges"] == tree["nodes"] - 1
    assert facts["worst_optimized_skew_ns"] == max(c["optimized_skew_ns"] for c in facts["clocks"])
    assert facts["worst_max_insertion_latency_ns"] == max(c["max_insertion_latency_ns"] for c in facts["clocks"])
    assert facts["target_unmet_count"] == sum(not c["target_met"] for c in facts["clocks"])
    _clock_tree_round_trip(db, tmp_path, stage=2, source=1, status=4, has_timing=True)


def test_native_egr_placement_map(gcd_inputs, tmp_path):
    open_design, _ = gcd_inputs
    db = open_design("cts")
    quick = db.placement_eval()
    output = tmp_path / "place.map.json"
    result = db.eval_map(output, work_dir=tmp_path, threads=2)
    assert json.loads(output.read_text()) == result
    assert result["Wirelength"]["HPWL"] == quick["Wirelength"]["HPWL"]
    assert result["Wirelength"]["GRWL"] > 0
    assert "Congestion" not in quick
    overflow = result["Congestion"]["overflow"]
    assert set(overflow) == {"max", "total", "top_average"}
    for metric in overflow.values():
        assert set(metric) == {"horizontal", "vertical", "union"}
        assert all(value >= 0 for value in metric.values())
    total = overflow["total"]
    assert total["union"] == total["horizontal"] + total["vertical"]


def test_native_rt_writes_layer_and_iteration_reports(gcd_inputs, tmp_path):
    open_design, _ = gcd_inputs
    db = open_design("route")
    summary = tmp_path / "routing.step.json"
    db.run_rt(FIXTURE / "config/route_ecc.json", {
        "temp_directory_path": str(tmp_path),
        "thread_number": 2,
        "step_json": str(summary),
    })

    routing = json.loads(summary.read_text())["routing"]
    assert set(routing) == {"PA", "SA", "PR", "LA", "SR", "TA", "DR"}
    la = routing["LA"]
    assert la["total_demand"] == pytest.approx(sum(la["routing_demand_map"].values()))
    assert la["total_demand"] > 0
    assert la["routing_overflow_map"].keys() == la["routing_demand_map"].keys()
    assert la["total_overflow"] == pytest.approx(sum(la["routing_overflow_map"].values()))
    assert la["total_wire_length"] == pytest.approx(sum(la["routing_wire_length_map"].values()))
    assert la["total_wire_length"] > 0
    assert la["total_via_num"] == sum(la["cut_via_num_map"].values()) > 0
    latest = routing["DR"][-1]
    assert latest["iter"] == max(row["iter"] for row in routing["DR"])
    assert latest["total_wire_length"] == pytest.approx(sum(latest["routing_wire_length_map"].values()))
    assert latest["total_wire_length"] > 0
    assert latest["total_via_num"] == sum(latest["cut_via_num_map"].values()) > 0
    assert latest["total_patch_num"] == sum(latest["routing_patch_num_map"].values())
    assert latest["total_violation_num"] == sum(latest["routing_violation_num_map"].values())

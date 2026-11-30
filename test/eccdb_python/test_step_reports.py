# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

import gzip
import json
import os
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


def test_native_cts_writes_qor_and_fast_sta_reports(gcd_inputs, tmp_path):
    open_design, libs = gcd_inputs
    db = open_design("cts")
    summary = tmp_path / "cts.step.json"
    timing = tmp_path / "cts.timing.json"
    db.run_cts(FIXTURE / "config/cts_ecc.json", {
        "liberty_files": list(map(str, libs)),
        "sdc_file": str(FIXTURE / "config/gcd.sdc"),
        "work_dir": str(tmp_path),
        "step_json": str(summary),
        "timing_json": str(timing),
    })

    cts = json.loads(summary.read_text())["cts"]
    assert cts["buffer_num"] > 0
    assert cts["buffer_area"] > 0
    assert 0 < cts["clock_path_min_buffer"] <= cts["clock_path_max_buffer"]
    assert 0 < cts["max_clock_wirelength"] <= cts["total_clock_wirelength"]
    assert cts["max_level_of_clock_tree"] > 0

    facts = json.loads(timing.read_text())
    assert facts["availability"] == "available"
    assert facts["analysis_stage"] == "cts_fast_sta_post_optimization"
    assert facts["clock_count"] == len(facts["clocks"]) > 0
    assert facts["worst_optimized_skew_ns"] == max(c["optimized_skew_ns"] for c in facts["clocks"])
    assert facts["worst_max_insertion_latency_ns"] == max(c["max_insertion_latency_ns"] for c in facts["clocks"])
    assert facts["target_unmet_count"] == sum(not c["target_met"] for c in facts["clocks"])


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

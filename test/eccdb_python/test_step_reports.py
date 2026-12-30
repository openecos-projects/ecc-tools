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


@pytest.mark.parametrize(
    "platform",
    [{}, {"thread_number": 0, "routing_layer_1st": "MET1"}],
    ids=["default", "platform"],
)
def test_native_cts_writes_qor_and_fast_sta_reports(gcd_inputs, tmp_path, platform):
    open_design, libs = gcd_inputs
    db = open_design("cts")
    initial_instances = db.netlist.instance_count()
    summary = tmp_path / "cts.step.json"
    timing = tmp_path / "cts.timing.json"
    db.run_cts(FIXTURE / "config/cts_ecc.json", {
        **platform,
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


@pytest.fixture
def routing_design(tmp_path, monkeypatch):
    for name in (
        "ECC_RT_CHECKPOINT_DIR",
        "ECC_RT_RESUME_FROM",
        "ECC_RT_DIRTY_NETS_FILE",
        "ECC_RT_STOP_AFTER",
    ):
        monkeypatch.delenv(name, raising=False)
    lef = tmp_path / "probe.lef"
    lef.write_text("""VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 2 ; OFFSET 0 ; WIDTH 1 ; SPACING 1 ; END M1
LAYER V1 TYPE CUT ; SPACING 0.1 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 2 ; OFFSET 0 ; WIDTH 1 ; SPACING 1 ; END M2
VIA V12 DEFAULT
  LAYER M1 ; RECT -0.5 -0.5 0.5 0.5 ;
  LAYER V1 ; RECT -0.1 -0.1 0.1 0.1 ;
  LAYER M2 ; RECT -0.5 -0.5 0.5 0.5 ;
END V12
SITE CORE CLASS CORE ; SIZE 1 BY 1 ; SYMMETRY X Y ; END CORE
END LIBRARY
""")
    design = tmp_path / "probe.def"
    design.write_text("""VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN fast_probe ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 500000 500000 ) ;
ROW ROW0 CORE 0 0 N DO 500 BY 1 STEP 1000 0 ;
TRACKS X 2000 DO 249 STEP 2000 LAYER M1 M2 ;
TRACKS Y 2000 DO 249 STEP 2000 LAYER M1 M2 ;
COMPONENTS 0 ; END COMPONENTS
PINS 2 ;
- A + NET n0 + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 76000 256000 ) N ;
- B + NET n0 + DIRECTION OUTPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 406000 256000 ) N ;
END PINS
BLOCKAGES 1 ;
- LAYER M1 RECT ( 190000 170000 ) ( 310000 320000 ) ;
END BLOCKAGES
NETS 1 ;
- n0 ( PIN A ) ( PIN B ) + USE SIGNAL ;
END NETS
END DESIGN
""")
    return lef, design


def test_regional_probes(routing_design, tmp_path, monkeypatch):
    assert eccdb.SUPPORTS_FAST_GR_PROBE is True
    lef, design = routing_design
    database = eccdb.Database.open_lef_def([lef], design)
    region = [190000, 170000, 310000, 320000]
    full = [0, 0, 500000, 500000]
    options = {"thread_number": 1, "temp_directory_path": str(tmp_path / "rt")}
    config = tmp_path / "probe.json"
    config.write_text(json.dumps({"RT": options}))
    monkeypatch.setenv("ECC_RT_STOP_AFTER", "basegr")
    with pytest.raises(ValueError, match="positive area"):
        database.check_global_route_regions([], options=options)
    report = database.check_global_route_region(region, config=config)
    assert report == {
        "stage": "global_routing",
        "bbox_dbu": region,
        "dbu_per_um": 1000,
        "units": "tracks",
        "region_overflow_edges": 0,
        "region_max_overflow": 0,
        "affected_layers": [],
        "chip_overflow_edges": 0,
        "chip_total_overflow": 0,
        "global_route_gate_passed": True,
    }
    reports = eccdb.check_global_route_regions(
        database, [full, region], options=options
    )
    assert [item["bbox_dbu"] for item in reports] == [full, region]
    assert reports[1] == report
    maps = tmp_path / "rt" / "global_router"
    assert not list(maps.glob("*overflow_map*.csv"))
    monkeypatch.delenv("ECC_RT_STOP_AFTER")
    single = eccdb.check_global_route_region(database, region, options=options)
    exported = database.check_global_route_regions(
        [region], options=options, export_overflow_maps=True
    )
    assert exported == [single]
    for name in (
        "h_overflow_map",
        "v_overflow_map",
        "overflow_map_M1",
        "overflow_map_M2",
    ):
        assert (maps / f"{name}.csv").stat().st_size > 0
    assert database.routing.wires() == []


def test_dirty_net_writeback(routing_design, tmp_path, monkeypatch):
    assert eccdb.SUPPORTS_INCREMENTAL_ECO_ROUTING is True
    lef, design = routing_design
    design.write_text(
        design.read_text()
        .replace(
            "PINS 2 ;",
            """PINS 3 ;
- C + NET stale + DIRECTION OUTPUT + USE SIGNAL
  + LAYER M1 ( -500 -500 ) ( 500 500 ) + PLACED ( 76000 128000 ) N ;""",
        )
        .replace("NETS 1 ;", "NETS 2 ;")
        .replace(
            "- n0 ( PIN A ) ( PIN B ) + USE SIGNAL ;",
            """- n0 ( PIN A ) ( PIN B ) + USE SIGNAL + ROUTED M1 ( 76000 256000 ) ( 406000 * ) ;
- stale ( PIN C ) + USE SIGNAL + FIXED M1 ( 76000 128000 ) ( 80000 * )
    + ROUTED M1 ( 80000 128000 ) ( 406000 * ) ;""",
        )
    )
    database = eccdb.Database.open_lef_def([lef], design)
    dirty = tmp_path / "dirty.txt"
    dirty.write_text("stale\n")
    monkeypatch.setenv("ECC_RT_DIRTY_NETS_FILE", str(dirty))
    options = {"thread_number": 1, "temp_directory_path": str(tmp_path / "rt")}
    before = database.routing.wires()
    assert len(before) == 3
    with pytest.raises(ValueError, match="ECC_RT_DIRTY_NETS_FILE"):
        database.check_global_route_region([0, 0, 500000, 500000], options=options)
    assert database.routing.wires() == before
    database.run_rt(options=options)
    clean = database.netlist.find_net_id("n0")
    after = database.routing.wires()
    assert [w for w in after if w["net_id"] == clean] == [
        w for w in before if w["net_id"] == clean
    ]
    routed = next(w["status"] for w in before if w["net_id"] == clean)
    fixed = [w for w in before if w["status"] != routed]
    assert len(fixed) == 1
    assert [w for w in after if w["net_id"] != clean] == fixed

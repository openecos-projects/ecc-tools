# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

import ctypes
import gzip
import json
from pathlib import Path
from runpy import run_path

import ecc_py
import pytest
from ecc_py import eccdb

TEST_ROOT = Path(__file__).resolve().parents[1]
FIXTURE = TEST_ROOT / "native" / "fixtures" / "ilvs-ecc-py"
GCD_CONFIG = TEST_ROOT / "fixtures" / "gcd" / "v2" / "config"


@pytest.fixture
def lefs():
    return [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]


@pytest.fixture
def db(lefs):
    return eccdb.Database.open_lef_def(lefs, FIXTURE / "design.def")


@pytest.fixture
def openmp():
    runtime = ctypes.CDLL(ecc_py.__file__)
    runtime.omp_set_num_threads.restype = None
    previous = runtime.omp_get_max_threads()
    runtime.omp_set_num_threads(3)
    try:
        yield runtime
    finally:
        runtime.omp_set_num_threads(previous)


@pytest.mark.parametrize("tool", ["fp", "rcx"])
@pytest.mark.parametrize("value", [0, -1, "bad", "2", True, 2.0, 2**31])
def test_native_stage_rejects_invalid_threads(db, tmp_path, tool, value):
    config = tmp_path / f"{tool}.json"
    config.write_text("{}")
    with pytest.raises(ValueError, match="thread_number"):
        getattr(db, f"run_{tool}")(config, options={"thread_number": value})


@pytest.mark.parametrize("tool", ["fp", "rcx"])
def test_native_stage_rejects_unknown_options(db, tmp_path, tool):
    config = tmp_path / f"{tool}.json"
    config.write_text("{}")
    with pytest.raises(ValueError, match=f"{tool} configuration overrides are unsupported"):
        getattr(db, f"run_{tool}")(config, options={"unknown": 2})


def test_run_fp_rejects_mixed_type_thread_aliases(db, tmp_path):
    config = tmp_path / "fp.json"
    config.write_text("{}")
    with pytest.raises(ValueError, match="conflicting aliases"):
        db.run_fp(config, options={"-thread_number": 2.0, "thread_number": 2})


@pytest.mark.parametrize("include_thread_number", [False, True], ids=["omitted", "null"])
def test_run_fp_with_thread_override(lefs, tmp_path, openmp, include_thread_number):
    assert eccdb.NATIVE_THREAD_OVERRIDES is True
    tech = tmp_path / "io.lef"
    tech.write_text(lefs[0].read_text().replace("END LIBRARY", """LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
END M2
END LIBRARY"""))
    db = eccdb.Database.open_lef_verilog([tech, lefs[1]], FIXTURE / "reference.v", "top")
    settings = json.loads((GCD_CONFIG / "floorplan_ecc.json").read_text())
    settings["ifp"].pop("thread_number")
    if include_thread_number:
        settings["ifp"]["thread_number"] = None
    settings["macro_placer"]["file_path"] = ""
    settings["die_builder"].update(mode="die_size", site_name="CORE")
    settings["io_placer"]["io_layer_list"] = ["M1", "M2"]
    config = tmp_path / "fp.json"
    config.write_text(json.dumps(settings))

    db.run_fp(config, options={"simple": True, "thread_number": 2})
    assert openmp.omp_get_max_threads() == 2
    assert db.floorplan.core_bounds is not None


def test_macro_only_places_movable_block_and_preserves_fixed_block(lefs, tmp_path, openmp):
    cells = tmp_path / "macros.lef"
    cells.write_text(lefs[1].read_text().replace("CLASS CORE", "CLASS BLOCK"))
    rows = "\n".join(
        f"ROW c{i} CORE 2000 {2000 + i * 1000} N DO 100 BY 1 STEP 1000 0 ;" for i in range(100)
    )
    design = tmp_path / "macros.def"
    design.write_text(f"""VERSION 5.8 ;
DESIGN macro ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 105000 105000 ) ;
{rows}
COMPONENTS 2 ;
- U0 BUF + UNPLACED ;
- U1 BUF + FIXED ( 40000 40000 ) N ;
END COMPONENTS
NETS 1 ;
- n ( U0 Y ) ( U1 A ) ;
END NETS
END DESIGN
""")
    db = eccdb.Database.open_lef_def([lefs[0], cells], design)
    settings = json.loads((GCD_CONFIG / "floorplan_ecc.json").read_text())
    settings["macro_placer"].update(file_path="", adaptive_halo_spacing=True)
    settings["die_builder"].update(mode="die_size", site_name="CORE")
    settings["io_placer"]["io_layer_list"] = ["M1"]
    config = tmp_path / "fp.json"
    config.write_text(json.dumps(settings))

    with pytest.raises(ValueError, match="mutually exclusive"):
        db.run_fp(config, options={"simple": True, "macro_only": True})
    db.run_fp(config, options={"macro_only": True, "thread_number": 2})
    assert openmp.omp_get_max_threads() == 2
    assert db.netlist.find_instance("U0")["status"] == eccdb.PlacementStatus.FIXED
    fixed = db.netlist.find_instance("U1")
    assert fixed["status"] == eccdb.PlacementStatus.FIXED
    assert (fixed["origin"].x, fixed["origin"].y) == (40000, 40000)
    assert db.netlist.instance_count() == 2


@pytest.mark.parametrize(
    "options",
    [
        {"thread_number": 2},
        {"thread_num": 2},
        {"-thread_number": 2},
        {"-thread_num": 2},
        {"thread_number": 2, "thread_num": 2},
    ],
)
@pytest.mark.parametrize("compressed", [False, True])
def test_run_rcx_with_thread_override(lefs, tmp_path, options, openmp, compressed):
    rcx_lefs = [tmp_path / lef.name for lef in lefs]
    for source, destination in zip(lefs, rcx_lefs, strict=True):
        destination.write_text(source.read_text().replace("M1", "MET1"))
    definition = tmp_path / "routed.def"
    definition.write_text(
        (FIXTURE / "design.def")
        .read_text()
        .replace(" M1", " MET1")
        .replace(
            "COMPONENTS 2",
            "TRACKS X 50 DO 20 STEP 200 LAYER MET1 ;\n"
            "TRACKS Y 100 DO 5 STEP 200 LAYER MET1 ;\nCOMPONENTS 2",
        )
    )
    db = eccdb.Database.open_lef_def(rcx_lefs, definition)
    fixture = run_path(str(TEST_ROOT.parent / "src/operation/iRCX/test/native_fixture.py"))
    config = fixture["prepare_rcx_config"](
        {
            "work_dir": str(tmp_path),
            "output_dir": str(tmp_path / "output"),
            "config": {"rcx_ecc": str(GCD_CONFIG / "rcx_ecc.json")},
        }
    )
    settings = json.loads(config.read_text())
    settings["thread_num"] = None
    if compressed:
        settings["compress_spef"] = True
    config.write_text(json.dumps(settings))

    db.run_rcx(config, options=options)
    assert openmp.omp_get_max_threads() == min(
        2, openmp.omp_get_num_procs(), openmp.omp_get_thread_limit()
    )
    output = tmp_path / "output"
    log = (output / "rcx.log").read_text()
    assert "RCX config 'thread_num' must be a positive integer" not in log
    spef = output / "spef_writer/top_TYPICAL_25C.spef"
    if compressed:
        assert not spef.exists()
        with gzip.open(spef.with_suffix(".spef.gz"), "rt") as stream:
            assert "*SPEF" in stream.read()
    else:
        assert "*SPEF" in spef.read_text()


def test_run_rcx_rejects_conflicting_thread_aliases(db, tmp_path):
    config = tmp_path / "rcx.json"
    config.write_text("{}")
    with pytest.raises(ValueError, match="conflicting aliases"):
        db.run_rcx(config, options={"thread_number": 2, "thread_num": 3})
    with pytest.raises(ValueError, match="conflicting aliases"):
        db.run_rcx(config, options={"-thread_number": 2, "thread_num": 3})
    with pytest.raises(ValueError, match="thread_num"):
        db.run_rcx(config, options={"thread_number": 2, "thread_num": True})


@pytest.mark.parametrize(
    "key",
    [
        "wirelength_unit_um",
        "char_buf_redundancy_pct",
        "force_branch_buffer",
        "htree_topology_tolerance",
        "enable_analytical_htree",
        "enable_sink_clustering",
        "wirelength_iterations",
        "slew_steps",
        "cap_steps",
        "htree_depth_explore_window",
        "max_length",
        "use_netlist",
        "net_list",
    ],
)
def test_cts_rejects_retired_overrides_without_modifying_config(db, tmp_path, key):
    config = tmp_path / "cts.json"
    original = b'{ "skew_bound": 0.1, "wire_width": 0.12 }\n'
    config.write_bytes(original)
    with pytest.raises(ValueError, match="cts configuration overrides are unsupported"):
        db.run_cts(config, options={"thread_number": 2, "routing_layer_1st": "M1", "-" + key: None})
    assert config.read_bytes() == original


@pytest.mark.parametrize("value", [True, "2", 2.0, 2**31, -(2**31) - 1])
def test_cts_rejects_non_integer_worker_count_before_loading_liberty(db, tmp_path, value):
    config = tmp_path / "cts.json"
    config.write_text("{}")
    options = {
        "thread_number": value,
        "sdc_file": str(GCD_CONFIG / "gcd.sdc"),
        "liberty_files": [str(tmp_path / "missing.lib")],
    }
    with pytest.raises(ValueError, match="thread_number"):
        db.run_cts(config, options=options)


@pytest.mark.parametrize("source", ["json", "dict"])
@pytest.mark.parametrize(
    ("options", "invalid"),
    [
        ({}, None),
        ({"include_input_pins": True}, None),
        ({"-input_pins": False}, None),
        ({"input_pins": True, "-include_input_pins": False}, "conflicting aliases"),
        *[
            ({"-small_net_limit_ps": value}, None)
            for value in (None, "", 0, -0.0, "1e-320", "3.5")
        ],
        *[
            ({"-small_net_limit_ps": value}, "small_net_limit_ps")
            for value in (
                True,
                {},
                [],
                -1,
                "1e-999",
                "1.0ps",
                "1.0\x00ps",
                "nan",
                "inf",
            )
        ],
        *[({"-output_parasitic_usage": value}, None) for value in (1, "1", True)],
        *[
            ({"-output_parasitic_usage": value}, "output_parasitic_usage")
            for value in ("1.0", 1.5, [])
        ],
    ],
)
def test_sta_dispatch(db, tmp_path, source, options, invalid):
    # Missing Liberty input stops accepted options immediately after map conversion.
    if source == "json":
        path = tmp_path / "sta.json"
        path.write_text(json.dumps({"STA": options}))
        kwargs = {"config": path}
    else:
        kwargs = {"options": options}
    with pytest.raises(ValueError, match=invalid or "requires option 'liberty_files'"):
        db.run_sta(**kwargs)

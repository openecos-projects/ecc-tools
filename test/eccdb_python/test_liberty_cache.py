# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

import csv
import json
import os
from pathlib import Path

import ecc_py
import pytest
from ecc_py import eccdb

FIXTURE = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
LIBERTY = """library(buffers) {
  time_unit : "1ns"; capacitive_load_unit(1, pf);
  voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 1.0;
  voltage_map(CORE, 1.0); voltage_map(GND, 0);
  cell(BUF) {
    area : 1;
    pg_pin(VP) { pg_type : primary_power; voltage_name : CORE; }
    pg_pin(VG) { pg_type : primary_ground; voltage_name : GND; }
    leakage_power() { related_pg_pin : VP; value : 1.0; }
    pin(A) { direction : input; capacitance : 0.01; }
    pin(Y) { direction : output; function : "A";
      timing() {
        related_pin : "A"; timing_sense : positive_unate;
        cell_rise(scalar) { values("0.1"); }
        cell_fall(scalar) { values("0.1"); }
        rise_transition(scalar) { values("0.1"); }
        fall_transition(scalar) { values("0.1"); }
      }
    }
  }
}
"""


@pytest.fixture
def design(tmp_path):
    db = eccdb.Database.open_lef_def(
        [FIXTURE / "tech.lef", FIXTURE / "cells.lef"], FIXTURE / "design.def"
    )
    lib = tmp_path / "buffers.lib"
    lib.write_text(LIBERTY)
    sdc = tmp_path / "top.sdc"
    sdc.write_text("create_clock -name clk -period 10\n")
    options = {
        "thread_number": 1,
        "sdc_file": str(sdc),
        "liberty_files": [str(lib)],
        "reuse_liberty": True,
    }
    eccdb.clear_liberty_cache()
    try:
        yield db, options, lib
    finally:
        eccdb.clear_liberty_cache()


def sta_area(db, options, directory):
    db.run_sta(
        options={
            **options,
            "temp_directory_path": str(directory),
            "output_timing_reports": 0,
            "output_timing_features": 1,
        }
    )
    report = directory / "timing_reporter" / "qor_summary.json"
    return json.loads(report.read_text())["design_statistics"]["cella"]


def test_sta_and_power_share_liberty(design, tmp_path):
    assert ecc_py.eccdb.LIBERTY_CACHE is True
    db, options, _ = design
    before = eccdb.liberty_cache_stats()
    assert sta_area(db, options, tmp_path / "first") == 2
    loaded = {**before, "cached": True, "file_count": 1, "misses": before["misses"] + 1}
    assert eccdb.liberty_cache_stats() == loaded

    second_corner = {**options, "timing_corner": "Cworst"}
    assert sta_area(db, second_corner, tmp_path / "second") == 2
    assert eccdb.liberty_cache_stats() == {**loaded, "hits": before["hits"] + 1}
    dataset = db.run_pw(options={**options, "temp_directory_path": str(tmp_path / "pw")})
    with dataset.open() as stream:
        assert next(stream).strip() == "# mode=average"
        rows = csv.DictReader(stream, delimiter="\t")
        assert {row["instance_name"] for row in rows} == {"U0", "U1"}
    assert eccdb.liberty_cache_stats() == {**loaded, "hits": before["hits"] + 2}

    eccdb.clear_liberty_cache()
    assert eccdb.liberty_cache_stats() == {
        **loaded,
        "cached": False,
        "file_count": 0,
        "hits": before["hits"] + 2,
    }


@pytest.mark.parametrize("tool", ["sta", "pw"])
@pytest.mark.parametrize("thread_number", [1, 2])
def test_liberty_loader_respects_thread_number(design, tmp_path, capfd, tool, thread_number):
    db, options, _ = design
    options["thread_number"] = thread_number
    for name in ("extra1", "extra2"):
        lib = tmp_path / f"{name}.lib"
        lib.write_text(LIBERTY.replace("buffers", name).replace("BUF", name.upper()))
        options["liberty_files"].append(str(lib))

    run = getattr(db, f"run_{tool}")
    before = eccdb.liberty_cache_stats()
    run(options={**options, "temp_directory_path": str(tmp_path / "first")})
    captured = capfd.readouterr()
    log = captured.out + captured.err
    if thread_number == 1:
        assert "Loaded 3 Liberty files with" not in log
    elif (os.cpu_count() or 1) >= 2:
        assert "Loaded 3 Liberty files with 2 workers" in log
    loaded = {**before, "cached": True, "file_count": 3, "misses": before["misses"] + 1}
    assert eccdb.liberty_cache_stats() == loaded

    run(options={**options, "temp_directory_path": str(tmp_path / "second")})
    reused = {**loaded, "hits": before["hits"] + 1}
    assert eccdb.liberty_cache_stats() == reused
    eccdb.clear_liberty_cache()
    assert eccdb.liberty_cache_stats() == {**reused, "cached": False, "file_count": 0}


def test_reload_on_edit_replacement_and_reordering(design, tmp_path):
    db, options, lib = design
    misses = eccdb.liberty_cache_stats()["misses"]
    assert sta_area(db, options, tmp_path / "sta") == 2
    lib.write_text(LIBERTY.replace("area : 1", "area : 10"))
    assert sta_area(db, options, tmp_path / "sta") == 20

    replacement = tmp_path / "other.lib"
    replacement.write_text(LIBERTY.replace("area : 1", "area : 20"))
    # Preserve size and mtime so a path/size/mtime-only cache would be stale.
    if os.name == "posix":
        stat = lib.stat()
        os.utime(replacement, ns=(stat.st_atime_ns, stat.st_mtime_ns))
    os.replace(replacement, lib)
    assert sta_area(db, options, tmp_path / "sta") == 40

    replacement.write_text(LIBERTY)
    options["liberty_files"].append(str(replacement))
    assert sta_area(db, options, tmp_path / "sta") == 2
    options["liberty_files"].reverse()
    assert sta_area(db, options, tmp_path / "sta") == 40
    stats = eccdb.liberty_cache_stats()
    assert stats["misses"] == misses + 5
    assert stats["file_count"] == 2


@pytest.mark.parametrize("failure", ["missing", "corrupt", "empty"])
def test_failed_load_evicts_previous_entry(design, tmp_path, failure):
    db, options, _ = design
    assert sta_area(db, options, tmp_path / "sta") == 2
    before = eccdb.liberty_cache_stats()
    bad = tmp_path / "bad.lib"
    if failure == "corrupt":
        bad.write_text("not a Liberty file")
    paths = [] if failure == "empty" else [str(bad)]
    with pytest.raises(ecc_py.NativeToolError, match="bad.lib" if paths else "liberty_files"):
        db.run_sta(options={**options, "liberty_files": paths})
    assert eccdb.liberty_cache_stats() == {
        **before,
        "cached": False,
        "file_count": 0,
        "misses": before["misses"] + 1,
    }
    assert sta_area(db, options, tmp_path / "sta") == 2
    assert eccdb.liberty_cache_stats()["misses"] == before["misses"] + 2


def test_cts_evicts_before_loading_its_own_libraries(design, tmp_path):
    db, options, _ = design
    assert sta_area(db, options, tmp_path / "sta") == 2
    before = eccdb.liberty_cache_stats()
    config = tmp_path / "cts.json"
    config.write_text("{}")
    with pytest.raises(ecc_py.NativeToolError, match="missing.lib"):
        db.run_cts(config, options={**options, "liberty_files": [str(tmp_path / "missing.lib")]})
    assert eccdb.liberty_cache_stats() == {**before, "cached": False, "file_count": 0}


@pytest.mark.parametrize("override", [{}, {"reuse_liberty": False}], ids=["default", "disabled"])
def test_one_shot_evicts_previous_entry(design, tmp_path, override):
    db, options, _ = design
    assert sta_area(db, options, tmp_path / "sta") == 2
    before = eccdb.liberty_cache_stats()
    del options["reuse_liberty"]
    assert sta_area(db, options | override, tmp_path / "sta") == 2
    assert eccdb.liberty_cache_stats() == {**before, "cached": False, "file_count": 0}

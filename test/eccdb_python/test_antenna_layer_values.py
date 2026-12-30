# SPDX-License-Identifier: MulanPSL-2.0

import json
from pathlib import Path

import pytest
from ecc_py import eccdb


FIXTURE = (
    Path(__file__).resolve().parents[2] / "src/database/eccdb/tests/adapters/izh/data"
)


def check_pin(
    tmp_path,
    declarations,
    *,
    port="M1",
    direction="INPUT",
    duplicate=False,
    repeat_pin=False,
    extra_shape="",
    gate_plus_diff=False,
):
    """The 8 um² conductor exceeds both the PAR and CAR limits for a 1 um² gate."""
    cells = (FIXTURE / "repair_cells.lef").read_text()
    cells = cells.replace("ANTENNAGATEAREA 1 ;", declarations, 1)
    cells = cells.replace("DIRECTION INPUT", f"DIRECTION {direction}", 1)
    cells = cells.replace("      LAYER M1 ;", f"      LAYER {port} ;", 1)
    if extra_shape:
        cells = cells.replace("    END\n  END A", extra_shape + "\n    END\n  END A", 1)
    if repeat_pin:
        start, end = cells.index("  PIN A"), cells.index("END GATE_M1")
        cells = cells[:end] + cells[start:end] + cells[end:]
    if duplicate:
        start, end = cells.index("    PORT"), cells.index("  END A")
        cells = cells[:end] + cells[start:end] + cells[end:]
    lef = tmp_path / "cells.lef"
    lef.write_text(cells)
    design = tmp_path / "design.def"
    design.write_text(
        (FIXTURE / "repair.def.in").read_text().replace("ROUTED M1", f"ROUTED {port}")
    )
    tech = FIXTURE / "repair_tech.lef"
    if gate_plus_diff:
        rules = tech.read_text().replace(
            "ANTENNADIFFAREARATIO 20 ;",
            "ANTENNAGATEPLUSDIFF 1 ;\n  ANTENNADIFFAREARATIO 0.1 ;",
        )
        tech = tmp_path / "tech.lef"
        tech.write_text(rules)
    db = eccdb.Database.open_lef_def([tech, lef], design)
    step = tmp_path / "step.json"
    db.run_mj(
        options={
            "operation": "antenna",
            "step_json": str(step),
            "temp_directory_path": str(tmp_path / "mj"),
        }
    )
    return json.loads(step.read_text())


def test_upper_gate_does_not_weaken_lower_gate_check(tmp_path):
    result = check_pin(
        tmp_path, "ANTENNAGATEAREA 1 LAYER M1 ; ANTENNAGATEAREA 10 LAYER M2 ;"
    )
    assert result["antenna_check"]["coverage_complete"]
    assert result["antenna_check"]["violation_count"] == 2
    assert any("M1 PAR ratio=8 " in row for row in result["violations"])


def test_higher_gate_replaces_lower_gate_only_once_across_ports(tmp_path):
    result = check_pin(
        tmp_path,
        "ANTENNAGATEAREA 10 LAYER M1 ; ANTENNAGATEAREA 1 LAYER M2 ;",
        port="M2",
        duplicate=True,
    )
    assert result["antenna_check"]["pins_with_gate_area"] == 1
    assert any("M2 PAR ratio=8 " in row for row in result["violations"])


def test_same_layer_values_add_to_unqualified_area(tmp_path):
    result = check_pin(
        tmp_path,
        "ANTENNAGATEAREA 0.5 ; ANTENNAGATEAREA 0.25 LAYER M1 ; ANTENNAGATEAREA 0.25 LAYER M1 ;",
    )
    assert any("M1 PAR ratio=8 " in row for row in result["violations"])


@pytest.mark.parametrize(
    "diff", ["", "ANTENNADIFFAREA 0 ;", "ANTENNADIFFAREA 5 LAYER M2 ;"]
)
def test_output_direction_or_future_diffusion_does_not_protect_lower_gate(
    tmp_path, diff
):
    result = check_pin(tmp_path, f"{diff} ANTENNAGATEAREA 1 ;", direction="OUTPUT")
    assert any("M1 PAR ratio=8 " in row for row in result["violations"])


def test_lower_diffusion_is_available_at_an_upper_port(tmp_path):
    result = check_pin(
        tmp_path, "ANTENNADIFFAREA 5 LAYER M1 ; ANTENNAGATEAREA 1 ;", port="M2"
    )
    assert result["antenna_check"]["coverage_complete"]
    assert result["antenna_check"]["violation_count"] == 0


def test_unknown_annotation_layer_is_not_an_unqualified_gate(tmp_path):
    result = check_pin(
        tmp_path, "ANTENNAGATEAREA 1 ; ANTENNAGATEAREA 10 LAYER ABSENT ;"
    )
    assert not result["antenna_check"]["coverage_complete"]
    assert result["antenna_check"]["violation_count"] == 2
    assert any("ABSENT" in message for message in result["coverage_diagnostics"])


def test_diffusion_selects_highest_active_layer_independently_of_gate(tmp_path):
    result = check_pin(
        tmp_path,
        "ANTENNADIFFAREA 2 LAYER M1 ; ANTENNADIFFAREA 0.5 LAYER M2 ; "
        "ANTENNADIFFAREA 0.5 LAYER M2 ; ANTENNAGATEAREA 1 LAYER M1 ;",
        port="M2",
        gate_plus_diff=True,
    )
    # The denominator is M1 gate (1) + M2 diffusion (0.5 + 0.5).
    assert any("M2 DiffPAR ratio=4 " in row for row in result["violations"])


def test_partial_metal_before_first_port_uses_qualified_gate(tmp_path):
    result = check_pin(
        tmp_path,
        "ANTENNAPARTIALMETALAREA 3 LAYER M1 ; ANTENNAPARTIALMETALAREA 5 LAYER M1 ; "
        "ANTENNAGATEAREA 1 LAYER M2 ;",
        port="M2",
    )
    assert any("M1 PAR ratio=8 " in row for row in result["violations"])
    assert any("M2 CAR ratio=16 " in row for row in result["violations"])


@pytest.mark.parametrize("same_port, expected", [(True, 9), (False, 8)])
def test_disjoint_shapes_are_connected_only_within_one_port(
    tmp_path, same_port, expected
):
    separate = "" if same_port else "    END\n    PORT\n      LAYER M2 ;\n"
    result = check_pin(
        tmp_path,
        "ANTENNAGATEAREA 1 LAYER M1 ;",
        port="M2",
        extra_shape=separate + "        RECT 0.5 0.5 1.5 1.5 ;",
    )
    assert any(f"M2 PAR ratio={expected} " in row for row in result["violations"])


def test_repeated_pin_declarations_keep_both_same_layer_values(tmp_path):
    result = check_pin(tmp_path, "ANTENNAGATEAREA 0.5 LAYER M1 ;", repeat_pin=True)
    assert any("M1 PAR ratio=8 " in row for row in result["violations"])


def test_unmodeled_cumulative_ratios_are_counted_separately_from_violations(tmp_path):
    result = check_pin(
        tmp_path,
        "ANTENNAGATEAREA 10 ; "
        "ANTENNAMAXAREACAR 3 LAYER M1 ; ANTENNAMAXAREACAR 4 LAYER M2 ; "
        "ANTENNAMAXSIDEAREACAR 3 LAYER M1 ; ANTENNAMAXCUTCAR 3 LAYER V1 ;",
        duplicate=True,
    )
    block = result["antenna_check"]
    assert block["checked"] and block["coverage_complete"]
    assert block["violation_count"] == 0
    assert block["unmodeled_max_area_car_count"] == 2
    assert block["unmodeled_max_side_area_car_count"] == 1
    assert block["unmodeled_max_cut_car_count"] == 1
    for metric in ("ANTENNAMAXAREACAR", "ANTENNAMAXSIDEAREACAR", "ANTENNAMAXCUTCAR"):
        assert any(
            metric in message and "not evaluated" in message
            for message in result["coverage_diagnostics"]
        )

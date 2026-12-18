# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

from pathlib import Path

import pytest
from ecc_py import eccdb

FIXTURE = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"


@pytest.mark.parametrize("other", [None, "OUTPUT", "INOUT", "CLOCK"])
def test_detached_output_uses_paired_wire_name(tmp_path, other):
    lefs = [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]
    source = (FIXTURE / "design.def").read_text()
    # U1 drives OUT through OUT_internal. The upstream net is still named OUT.
    source = source.replace("OUT + NET OUT", "OUT + NET OUT_internal")
    source = source.replace("- OUT ( U1 Y )", "- OUT_internal ( U1 Y )").replace(
        "MID", "OUT"
    )
    if other == "CLOCK":
        source = source.replace("( U1 A ) + USE SIGNAL", "( U1 A ) + USE CLOCK")
    elif other:
        pin = f"- COPY + NET OUT + DIRECTION {other} + USE SIGNAL ;\n"
        source = source.replace("PINS 2 ;", "PINS 3 ;").replace(
            "END PINS", pin + "END PINS"
        )
        source = source.replace("( U1 A )", "( U1 A ) ( PIN COPY )")
    definition, verilog = tmp_path / "buffered.def", tmp_path / "buffered.v"
    definition.write_text(source)
    db = eccdb.Database.open_lef_def(lefs, definition)
    if other in {"INOUT", "CLOCK"}:
        assert db.netlist.rename_shared_output_nets() == {}
        return
    db.write_verilog(verilog)
    golden = verilog.read_text()
    assert db.netlist.rename_shared_output_nets() == {"OUT": "OUT_internal_1"}
    assert db.netlist.rename_shared_output_nets() == {}
    db.write_verilog(verilog)
    assert verilog.read_text() == golden
    assert "assign OUT = OUT_internal;" in golden and ".Y(OUT_internal_1)" in golden
    definition = tmp_path / "export.def"
    db.write_def(definition)
    restored = eccdb.Database.open_lef_def(lefs, definition)
    assert restored.netlist.find_net("OUT") is None
    assert len(restored.netlist.find_net("OUT_internal_1")["block_terms"]) == int(
        bool(other)
    )
    assert len(restored.netlist.find_net("OUT_internal")["block_terms"]) == 1
    assert (
        eccdb.Database.open_lef_verilog(lefs, verilog, "top").netlist.instance_count()
        == 2
    )

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

from pathlib import Path

import pytest
from ecc_py import eccdb

FIXTURE = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"


@pytest.mark.parametrize("explicit_use", [True, False])
@pytest.mark.parametrize("other", [None, "OUTPUT", "INOUT", "CLOCK"])
def test_detached_output_uses_paired_wire_name(tmp_path, other, explicit_use):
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
    if not explicit_use:
        source = source.replace(" + USE SIGNAL", "")
    definition, verilog = tmp_path / "buffered.def", tmp_path / "buffered.v"
    definition.write_text(source)
    db = eccdb.Database.open_lef_def(lefs, definition)
    if other in {"INOUT", "CLOCK"}:
        assert db.netlist.rename_detached_output_nets() == {}
        return
    db.write_verilog(verilog)
    golden = verilog.read_text()
    assert "assign OUT = OUT_internal;" in golden and ".Y(OUT_internal_1)" in golden
    assert db.netlist.rename_detached_output_nets() == {"OUT": "__ecc_net_0"}
    assert db.netlist.rename_detached_output_nets() == {}
    db.write_verilog(verilog)
    paired = verilog.read_text()
    assert "assign OUT = OUT_internal;" in paired and ".Y(__ecc_net_0)" in paired
    definition = tmp_path / "export.def"
    db.write_def(definition)
    restored = eccdb.Database.open_lef_def(lefs, definition)
    assert restored.netlist.find_net("OUT") is None
    assert len(restored.netlist.find_net("__ecc_net_0")["block_terms"]) == int(
        bool(other)
    )
    assert len(restored.netlist.find_net("OUT_internal")["block_terms"]) == 1
    assert (
        eccdb.Database.open_lef_verilog(lefs, verilog, "top").netlist.instance_count()
        == 2
    )


@pytest.mark.parametrize(
    "copy_use, net_use",
    [
        ("", ""),
        (" + USE SIGNAL", ""),
        ("", " + USE SIGNAL"),
        (" + USE CLOCK", ""),
        (" + USE POWER", ""),
        (" + USE GROUND", ""),
        (" + SPECIAL", ""),
    ],
)
def test_shared_output_default_signal_pair(tmp_path, copy_use, net_use):
    lefs = [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]
    source = (FIXTURE / "design.def").read_text()
    source = source.replace("PINS 2 ;", "PINS 3 ;").replace(
        "END PINS", f"- COPY + NET OUT + DIRECTION OUTPUT{copy_use} ;\nEND PINS"
    )
    source = source.replace(
        "( PIN OUT ) + USE SIGNAL", f"( PIN OUT ) ( PIN COPY ){net_use}"
    )
    if copy_use == " + SPECIAL":
        source = source.replace(
            "NETS 3 ;",
            "SPECIALNETS 1 ;\n- OUT ( PIN COPY ) ;\nEND SPECIALNETS\nNETS 3 ;",
        )
    definition, verilog = tmp_path / "shared.def", tmp_path / "shared.v"
    definition.write_text(source)
    db = eccdb.Database.open_lef_def(lefs, definition)
    assert db.netlist.rename_detached_output_nets() == {}
    if copy_use not in {"", " + USE SIGNAL"}:
        return
    db.write_verilog(verilog)
    exported = tmp_path / "export.def"
    db.write_def(exported)
    text = verilog.read_text()
    assert ".Y(OUT)" in text
    assert "assign COPY = OUT;" in text
    restored = eccdb.Database.open_lef_def(lefs, exported)
    assert len(restored.netlist.find_net("OUT")["block_terms"]) == 2


def test_sizer_aliases_follow_net_order_and_reserve_every_namespace(tmp_path):
    lefs = [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]
    # The DEF net order differs from port declaration and lexical order.
    source = (FIXTURE / "design.def").read_text().split("COMPONENTS 2 ;")[0]
    definition = tmp_path / "reserved.def"
    definition.write_text(
        source
        + """COMPONENTS 2 ;
- __ecc_net_1 BUF ;
- U1 BUF ;
END COMPONENTS
PINS 7 ;
- A + NET A_OUT + DIRECTION OUTPUT ;
- Z + NET Z_OUT + DIRECTION OUTPUT ;
- SHARED + NET SHARED + DIRECTION OUTPUT ;
- COPY + NET SHARED + DIRECTION OUTPUT ;
- A_COPY + NET A + DIRECTION OUTPUT ;
- Z_COPY + NET Z + DIRECTION OUTPUT ;
- __ecc_net_2 + NET __ecc_net_0 + DIRECTION INPUT ;
END PINS
SPECIALNETS 1 ;
- __ecc_net_3 + USE POWER ;
END SPECIALNETS
NETS 6 ;
- SHARED ( PIN SHARED ) ( PIN COPY ) ;
- Z ( __ecc_net_1 Y ) ( U1 A ) ( PIN Z_COPY ) ;
- A ( U1 Y ) ( PIN A_COPY ) ;
- Z_OUT ( PIN Z ) ;
- A_OUT ( PIN A ) ;
- __ecc_net_0 ( PIN __ecc_net_2 ) ( __ecc_net_1 A ) ;
END NETS
END DESIGN
"""
    )
    db = eccdb.Database.open_lef_def(lefs, definition)
    snapshot = tmp_path / "source.edb"
    db.write_binary(snapshot)
    expected = {"Z": "__ecc_net_4", "A": "__ecc_net_5"}
    for design in (db, eccdb.Database.open_binary(snapshot)):
        shared = design.netlist.find_net("SHARED")
        assert shared is not None
        before = {name: design.netlist.find_net(name) for name in expected}
        assert design.netlist.rename_detached_output_nets() == expected
        assert design.netlist.rename_detached_output_nets() == {}
        assert design.netlist.find_net("SHARED") == shared
        for name, alias in expected.items():
            assert design.netlist.find_net(name) is None
            assert design.netlist.find_net(alias) == {**before[name], "name": alias}


@pytest.mark.parametrize("delimiters", ["[]", "<>"])
def test_sizer_aliases_preserve_verilog_bus_declarations(tmp_path, delimiters):
    lefs = [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]
    header = (FIXTURE / "design.def").read_text().split("PINS 2 ;")[0]
    # The two input port bits and their internal wires form distinct buses.
    source = header + """PINS 4 ;
- __ecc_net_0[0] + NET __ecc_net_1[0] + DIRECTION INPUT ;
- __ecc_net_0[1] + NET __ecc_net_1[1] + DIRECTION INPUT ;
- OUT + NET PORT_NET + DIRECTION OUTPUT ;
- COPY + NET OUT + DIRECTION OUTPUT ;
END PINS
NETS 5 ;
- PORT_NET ( PIN OUT ) ;
- OUT ( U1 Y ) ( PIN COPY ) ;
- __ecc_net_1[0] ( PIN __ecc_net_0[0] ) ( U0 A ) ;
- __ecc_net_1[1] ( PIN __ecc_net_0[1] ) ( U1 A ) ;
- MID ( U0 Y ) ;
END NETS
END DESIGN
"""
    definition, verilog = tmp_path / "bus.def", tmp_path / "bus.v"
    definition.write_text(source.translate(str.maketrans("[]", delimiters)))
    db = eccdb.Database.open_lef_def(lefs, definition)
    assert db.netlist.rename_detached_output_nets() == {"OUT": "__ecc_net_2"}
    db.write_verilog(verilog)
    text = verilog.read_text()
    assert "input [1:0] __ecc_net_0;" in text
    assert "wire [1:0] __ecc_net_1;" in text
    assert ".Y(__ecc_net_2)" in text

"""Shared physical inputs and verification helpers for iEMIR integration tests."""
import csv
import gzip
import json
import math
import struct

POWER_HEADER = (
    "window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\t"
    "voltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\n"
)


def write_lef(root):
    (root / "pads.lef").write_text('''VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 1 ; WIDTH 0.2 ; RESISTANCE RPERSQ 0.1 ; END M1
LAYER C1 TYPE CUT ; WIDTH 0.1 ; END C1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 1 ; WIDTH 0.2 ; RESISTANCE RPERSQ 0.1 ; END M2
VIA V12 DEFAULT
 RESISTANCE 1 ;
 LAYER M1 ; RECT -0.1 -0.1 0.1 0.1 ;
 LAYER C1 ; RECT -0.05 -0.05 0.05 0.05 ;
 LAYER M2 ; RECT -0.1 -0.1 0.1 0.1 ;
END V12
MACRO PAD
 CLASS PAD POWER ;
 ORIGIN 0 0 ;
 SIZE 10 BY 20 ;
 SYMMETRY X Y R90 ;
 PIN VP
  DIRECTION INOUT ; USE POWER ;
  PORT LAYER M1 ; POLYGON 1 2 4 2 4 5 1 5 ; RECT 6 2 8 5 ; END

  PORT LAYER M2 ; RECT 1 2 4 5 ; END
 END VP

 PIN VG
  DIRECTION INOUT ; USE GROUND ;
  PORT LAYER M1 ; RECT 1 10 3 12 ; END
 END VG
END PAD
END LIBRARY
''')


def write_inputs(root):
    write_lef(root)
    pins = """PINS 2 ;
- PVDD + NET VDD + DIRECTION INOUT + USE POWER
  + LAYER M1 ( -100 -100 ) ( 100 100 ) + FIXED ( 100000 203000 ) N ;
- PVSS + NET VSS + DIRECTION INOUT + USE GROUND
  + LAYER M1 ( -100 -100 ) ( 100 100 ) + FIXED ( 100000 211000 ) N ;
END PINS
"""
    design = """VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN def_sources ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 500000 500000 ) ;
COMPONENTS 1 ;
- u0 PAD + FIXED ( 100000 200000 ) N ;
END COMPONENTS
{pins}
SPECIALNETS 2 ;
- VDD ( u0 VP ) {power_io} + USE POWER
  + ROUTED M1 200 ( 100000 203000 ) ( 108000 203000 ) ;
- VSS ( u0 VG ) {ground_io} + USE GROUND
  + ROUTED M1 200 ( 100000 211000 ) ( 108000 211000 ) ;
END SPECIALNETS
END DESIGN
"""
    (root / "io.def").write_text(design.format(pins=pins, power_io="( PIN PVDD )", ground_io="( PIN PVSS )"))
    (root / "no_io.def").write_text(design.format(pins="", power_io="", ground_io=""))
    wildcard = design.replace("( u0 VP )", "( * VP )").replace("( u0 VG )", "( * VG )")
    (root / "wildcard.def").write_text(wildcard.format(pins=pins, power_io="( PIN PVDD )", ground_io="( PIN PVSS )"))
    (root / "origin.ploc").write_text("PVDD 100 203 M1 VDD\nPVSS 100 211 M1 VSS\n")
    (root / "supply.ploc").write_text("supply 108 203 M1 VDD\nreturn 108 211 M1 VSS\n")
    (root / "power.tsv").write_text(
        "# mode=average\n" + POWER_HEADER + "0\t\t\tu0\t\t\t1\t0.001\t0\t0\n"
    )
    (root / "pin_power.tsv").write_text(
        "# mode=average\n" + POWER_HEADER + "0\t\t\tu0\tVP\tVG\t1\t0.001\t0\t0\n"
    )
    (root / "tech.txt").write_text("METAL M1 { RESISTANCE 0.1 EM 1 }\nMETAL M2 { RESISTANCE 0.1 EM 1 }\n")
    (root / "protected").mkdir(exist_ok=True)
    (root / "protected" / "keep").write_text("prior result")


def write_window_case(root):
    write_inputs(root)
    design = (root / "io.def").read_text().replace("COMPONENTS 1", "COMPONENTS 2")
    design = design.replace("END COMPONENTS", "- u1 PAD + FIXED ( 110000 200000 ) N ;\nEND COMPONENTS")
    for pin in ("VP", "VG"):
        design = design.replace(f"( u0 {pin} )", f"( u0 {pin} ) ( u1 {pin} )")
    (root / "io.def").write_text(design.replace("( 108000 ", "( 118000 "))
    trace = "# mode=windowed\n" + POWER_HEADER
    for i, loads in enumerate(((0, 0), (3, 1), (1, 3), (1, 3), (0, 0), (3, 3))):
        rows = "".join(f"u{j}\tVP\tVG\t1\t0\t{m/1000}\t0\n" for j, m in enumerate(loads))
        if i in (2, 5):
            (root / f"{i}.tsv").write_text(
                "# mode=average\n" + POWER_HEADER + "".join("0\t\t\t" + row for row in rows.splitlines(keepends=True))
            )
        if i < 5:
            trace += "".join(f"{i}\t{i*10}\t{i*10+10}\t" + row for row in rows.splitlines(keepends=True))
    (root / "trace.tsv").write_text(trace)
    with gzip.open(root / "trace.tsv.gz", "wt", encoding="utf-8") as gz:
        gz.write(trace)


def source_counts(directory):
    networks = set()
    for path in (directory / "emir_reporter").glob("ir-*-0.gdisplay"):
        data = path.read_bytes()
        magic, version, encoding, size, record_size, count, index = struct.unpack_from("<8sIIIIQQ", data)
        assert (magic, version, encoding, record_size, index) == (b"ECOSDSP1", 1, 1, 32, 0)
        meta = json.loads(data[40:40 + size])
        assert meta["coordinate_unit"] == "dbu" and meta["dbu_per_micron"] == 1000
        assert meta["unit"] == "V" and meta["layer"] == "" and count > 0
        networks.add(meta["network"])
        maximum = 0.0
        for row, col, lx, ly, hx, hy, value in struct.iter_unpack("<IIiiiid", data[40 + size:]):
            assert row < meta["rows"] and col < meta["columns"]
            assert 100000 <= lx < hx and 200000 <= ly < hy
            assert math.isfinite(value) and value >= 0
            maximum = max(maximum, value)
        assert abs(maximum - meta["maximum"]) < 1e-12
    assert networks == {"VDD", "VSS"}
    with (directory / "diagnostics" / "solver_diagnostics.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    return {row["net"]: int(row["source_count"]) for row in rows}

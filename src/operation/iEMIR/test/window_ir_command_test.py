"""Compare synchronized resistive windows (plain and gzip) against independent static solves."""

import csv
import gzip
import json
import math
import struct
import sys
import tempfile
from pathlib import Path

from emir_command_fixture import write_lef

POWER_HEADER = (
    "window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\t"
    "voltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\n"
)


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
    (root / "io.def").write_text(
        design.format(pins=pins, power_io="( PIN PVDD )", ground_io="( PIN PVSS )")
    )
    (root / "supply.ploc").write_text("supply 100 203 M1 VDD\nreturn 100 211 M1 VSS\n")
    (root / "tech.txt").write_text(
        "METAL M1 { RESISTANCE 0.1 EM 1 }\nMETAL M2 { RESISTANCE 0.1 EM 1 }\n"
    )


def source_counts(directory):
    networks = set()
    for path in (directory / "emir_reporter").glob("ir-*-0.gdisplay"):
        data = path.read_bytes()
        magic, version, encoding, size, record_size, count, index = struct.unpack_from(
            "<8sIIIIQQ", data
        )
        assert (magic, version, encoding, record_size, index) == (
            b"ECOSDSP1",
            1,
            1,
            32,
            0,
        )
        meta = json.loads(data[40 : 40 + size])
        assert meta["coordinate_unit"] == "dbu" and meta["dbu_per_micron"] == 1000
        assert meta["unit"] == "V" and meta["layer"] == "" and count > 0
        networks.add(meta["network"])
        maximum = 0.0
        for row, col, lx, ly, hx, hy, value in struct.iter_unpack(
            "<IIiiiid", data[40 + size :]
        ):
            assert row < meta["rows"] and col < meta["columns"]
            assert 100000 <= lx < hx and 200000 <= ly < hy
            assert math.isfinite(value) and value >= 0
            maximum = max(maximum, value)
        assert abs(maximum - meta["maximum"]) < 1e-12
    assert networks == {"VDD", "VSS"}
    with (directory / "diagnostics" / "solver_diagnostics.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    return {row["net"]: int(row["source_count"]) for row in rows}


def write_case(root):
    write_inputs(root)
    design = (root / "io.def").read_text().replace("COMPONENTS 1", "COMPONENTS 2")
    design = design.replace(
        "END COMPONENTS", "- u1 PAD + FIXED ( 110000 200000 ) N ;\nEND COMPONENTS"
    )
    for pin in ("VP", "VG"):
        design = design.replace(f"( u0 {pin} )", f"( u0 {pin} ) ( u1 {pin} )")
    (root / "io.def").write_text(design.replace("( 108000 ", "( 118000 "))
    trace = "# mode=windowed\n" + POWER_HEADER
    for i, loads in enumerate(((0, 0), (3, 1), (1, 3), (1, 3), (0, 0), (3, 3))):
        rows = "".join(
            f"u{j}\tVP\tVG\t1\t0\t{m / 1000}\t0\n" for j, m in enumerate(loads)
        )
        if i in (2, 5):
            (root / f"{i}.tsv").write_text(
                "# mode=average\n"
                + POWER_HEADER
                + "".join("0\t\t\t" + row for row in rows.splitlines(keepends=True))
            )
        if i < 5:
            trace += "".join(
                f"{i}\t{i * 10}\t{i * 10 + 10}\t" + row
                for row in rows.splitlines(keepends=True)
            )
    (root / "trace.tsv").write_text(trace)
    with gzip.open(root / "trace.tsv.gz", "wt", encoding="utf-8") as gz:
        gz.write(trace)


def main():
    sys.path.insert(0, str(Path(sys.argv[1]).resolve()))
    from ecc_py import eccdb

    with tempfile.TemporaryDirectory(prefix="iemir_windows_") as folder:
        root = Path(folder)
        write_case(root)
        db = eccdb.Database.open_lef_def([root / "pads.lef"], root / "io.def")

        def run(power, output, **sources):
            db.run_emir(
                options={
                    "power": str(root / power),
                    "temp_directory_path": str(root / output),
                    "technology_file_path": str(root / "tech.txt"),
                    "thread_number": 1,
                    **sources,
                }
            )

        ploc = [str(root / "supply.ploc")]
        for invalid in ({}, {"ploc_files": []}, {"add_ploc_from_top_def": True},
                        {"add_ploc_from_top_def": True, "ploc_files": ploc}):
            try:
                run("2.tsv", "invalid_source", **invalid)
            except ValueError as error:
                assert "ploc_files" in str(error)
            else:
                raise AssertionError("accepted invalid voltage source inputs")
        blank_ground = (root / "2.tsv").read_text().replace("\tVP\tVG\t", "\tVP\t\t")
        (root / "blank_ground.tsv").write_text(blank_ground)
        try:
            run("blank_ground.tsv", "missing_pair", ploc_files=ploc)
        except RuntimeError as error:
            assert "SUPPLY_PAIR_MISSING" in str(error), error
        else:
            raise AssertionError("accepted a missing return net")
        # The pair must refer to DEF nets, even though the cell pins are VP and VG.
        run("blank_ground.tsv", "paired", ploc_files=ploc, supply_ground_nets={"VDD": "VSS"})
        run("blank_ground.tsv", "alias", ploc_files=ploc, supply_ground_pins={"VDD": "VSS"})
        assert source_counts(root / "alias") == {"VDD": 1, "VSS": 1}
        assert source_counts(root / "paired") == {"VDD": 1, "VSS": 1}
        run("2.tsv", "file", ploc_files=ploc)
        assert source_counts(root / "file") == {"VDD": 1, "VSS": 1}
        for power, name in (
            ("2.tsv", "reference"),
            ("5.tsv", "envelope"),
            ("trace.tsv", "series"),
            ("trace.tsv.gz", "series_gz"),
        ):
            run(power, name, ploc_files=ploc)
        assert source_counts(root / "reference") == {"VDD": 1, "VSS": 1}
        for run_name in ("series", "series_gz"):
            report = root / run_name / "emir_reporter"
            with (report / "ir_windows.tsv").open() as stream:
                rows = list(csv.DictReader(stream, delimiter="\t"))
            assert len(rows) == 10
            for net in ("VDD", "VSS"):
                by_net = [r for r in rows if r["net"] == net]
                assert [int(r["window_index"]) for r in by_net] == list(range(5))
                assert [float(r["begin_time_ns"]) for r in by_net] == [
                    0,
                    10,
                    20,
                    30,
                    40,
                ]
                assert [float(r["end_time_ns"]) for r in by_net] == [10, 20, 30, 40, 50]
                for row, current in zip(by_net, (0, 0.004, 0.004, 0.004, 0)):
                    assert math.isclose(
                        float(row["load_current_a"]), current, abs_tol=1e-15
                    ), row
                drop = [float(r["max_drop_v"]) for r in by_net]
                assert drop[0] == drop[4] == 0 and 0 < drop[1] < drop[2] == drop[3], (
                    drop
                )
            for name in ("ir.rpt", "em.rpt"):
                text = (report / name).read_text()
                assert "IR window 2" in text, text[:500]

                def values(path):
                    return [
                        line
                        for line in path.read_text().splitlines()
                        if not line.startswith("#")
                    ]

                assert values(report / name) == values(
                    root / "reference/emir_reporter" / name
                )
                assert values(report / name) != values(
                    root / "envelope/emir_reporter" / name
                )
            # Consolidated solver diagnostics: one numeric preparation per net, reused across all later frames.
            with (
                root / run_name / "diagnostics/solver_diagnostics.csv"
            ).open() as stream:
                diagnostics = list(csv.DictReader(stream))
            assert len(diagnostics) == 10
            for row in diagnostics:
                idx = int(row["window_index"])
                assert (
                    int(row["numeric_preparations"]) == 1
                    and int(row["solve_count"]) == idx + 1
                ), row
                if idx > 0:
                    assert (
                        row["matrix_reused"] == "1"
                        and float(row["prepare_seconds"]) == 0
                    ), row
        assert not (root / "reference/emir_reporter/ir_windows.tsv").exists()

        # Bad later frames must not produce a completed history or silently lose a load.
        frame = root / "trace.tsv"
        original = frame.read_text()
        missing = "".join(
            line
            for line in original.splitlines(keepends=True)
            if not line.startswith("2\t20\t30\tu1")
        )
        changed_voltage = original.replace("2\t20\t30\tu0\tVP\tVG\t1\t", "2\t20\t30\tu0\tVP\tVG\t1.1\t").replace(
            "2\t20\t30\tu1\tVP\tVG\t1\t", "2\t20\t30\tu1\tVP\tVG\t1.1\t"
        )
        invalid_ground = original.replace("2\t20\t30\tu1\tVP\tVG", "2\t20\t30\tu1\tVP\tother")
        partial = original.replace("\tu1\t", "\tunknown\t")
        overflow = original.replace("\t0.003\t", "\t1e308\t").replace(
            "\t0.001\t", "\t1e308\t"
        )
        for bad, index, detail in (
            (missing, 2, "row count"),
            (changed_voltage, 2, "supply changed"),
            (invalid_ground, 2, "PG_CONNECTION_INVALID"),
            (partial, 1, "UNMATCHED_INSTANCE"),
            (overflow, 1, "Non-finite total power"),
        ):
            frame.write_text(bad)
            try:
                run("trace.tsv", "invalid", ploc_files=ploc)
            except (ValueError, RuntimeError) as error:
                assert f"Power window {index}" in str(error) and detail in str(error), (
                    error
                )
            else:
                raise AssertionError("accepted bad window")
            assert not (root / "invalid/emir_reporter/ir_windows.tsv").exists()
            assert not (root / "invalid/emir_reporter/ir_windows.tsv.tmp").exists()
        print("Window IR agrees with the earliest worst simultaneous snapshot")


if __name__ == "__main__":
    main()

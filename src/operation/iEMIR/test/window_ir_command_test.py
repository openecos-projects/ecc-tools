"""Compare synchronized resistive windows (plain and gzip) against independent static solves."""
import csv
import gzip
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from def_source_command_test import POWER_HEADER, write_inputs


def write_case(root):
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
            (root / f"{i}.tsv").write_text("# mode=average\n" + POWER_HEADER +
                                         "".join("0\t\t\t" + row for row in rows.splitlines(keepends=True)))
        if i < 5:
            trace += "".join(f"{i}\t{i*10}\t{i*10+10}\t" + row for row in rows.splitlines(keepends=True))
    (root / "trace.tsv").write_text(trace)
    with gzip.open(root / "trace.tsv.gz", "wt", encoding="utf-8") as gz:
        gz.write(trace)


def run(binary, root, commands):
    script = root / "window.tcl"
    script.write_text("""tech_lef_init -path pads.lef
def_init -path io.def
proc analyze {file out} {
    init_emir -power $file -technology_file_path tech.txt -add_ploc_from_top_def 1 -thread_number 1 -temp_directory_path $out
    run_emir
    destroy_emir
}
""" + commands + "\nputs WINDOW_TEST_OK\nflow_exit\n")
    proc = subprocess.run([binary, "-script", str(script)], cwd=root, capture_output=True, text=True, timeout=60)
    assert proc.returncode == 0 and "WINDOW_TEST_OK" in proc.stdout, proc.stdout + proc.stderr


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="iemir_windows_") as folder:
        root = Path(folder)
        write_case(root)
        run(binary, root, "analyze 2.tsv reference\nanalyze 5.tsv envelope\nanalyze trace.tsv series\nanalyze trace.tsv.gz series_gz")
        for run_name in ("series", "series_gz"):
            report = root / run_name / "emir_reporter"
            with (report / "ir_windows.tsv").open() as stream:
                rows = list(csv.DictReader(stream, delimiter="\t"))
            assert len(rows) == 10
            for net in ("VDD", "VSS"):
                by_net = [r for r in rows if r["net"] == net]
                assert [int(r["window_index"]) for r in by_net] == list(range(5))
                assert [float(r["begin_time_ns"]) for r in by_net] == [0, 10, 20, 30, 40]
                assert [float(r["end_time_ns"]) for r in by_net] == [10, 20, 30, 40, 50]
                for row, current in zip(by_net, (0, 0.004, 0.004, 0.004, 0)):
                    assert math.isclose(float(row["load_current_a"]), current, abs_tol=1e-15), row
                drop = [float(r["max_drop_v"]) for r in by_net]
                assert drop[0] == drop[4] == 0 and 0 < drop[1] < drop[2] == drop[3], drop
            for name in ("ir.rpt", "em.rpt"):
                text = (report / name).read_text()
                assert "IR window 2" in text, text[:500]
                def values(path):
                    return [line for line in path.read_text().splitlines() if not line.startswith("#")]
                assert values(report / name) == values(root / "reference/emir_reporter" / name)
                assert values(report / name) != values(root / "envelope/emir_reporter" / name)
            # Consolidated solver diagnostics: one numeric preparation per net, reused across all later frames.
            with (root / run_name / "diagnostics/solver_diagnostics.csv").open() as stream:
                diagnostics = list(csv.DictReader(stream))
            assert len(diagnostics) == 10
            for row in diagnostics:
                idx = int(row["window_index"])
                assert int(row["numeric_preparations"]) == 1 and int(row["solve_count"]) == idx + 1, row
                if idx > 0:
                    assert row["matrix_reused"] == "1" and float(row["prepare_seconds"]) == 0, row
        assert not (root / "reference/emir_reporter/ir_windows.tsv").exists()

        # Bad later frames must not produce a completed history or silently lose a load.
        frame = root / "trace.tsv"
        original = frame.read_text()
        missing = "".join(line for line in original.splitlines(keepends=True) if not line.startswith("2\t20\t30\tu1"))
        changed = original.replace("2\t20\t30\tu1\tVP\tVG", "2\t20\t30\tu1\tVP\tother")
        partial = original.replace("\tu1\t", "\tunknown\t")
        overflow = original.replace("\t0.003\t", "\t1e308\t").replace("\t0.001\t", "\t1e308\t")
        for bad, index, detail in ((missing, 2, "row count"), (changed, 2, "supply changed"),
                                   (partial, 1, "coverage is below 95%"), (overflow, 1, "Non-finite total power")):
            frame.write_text(bad)
            run(binary, root, f"""
if {{![catch {{analyze trace.tsv invalid}} message]}} {{error "accepted bad window"}}
if {{![string match "*Power window {index}*{detail}*" $message]}} {{error $message}}
""")
            assert not (root / "invalid/emir_reporter/ir_windows.tsv").exists()
            assert not (root / "invalid/emir_reporter/ir_windows.tsv.tmp").exists()
        print("Window IR agrees with the earliest worst simultaneous snapshot")


if __name__ == "__main__":
    main()

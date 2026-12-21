"""Run Liberty + VCD through native iPW and pass the returned dataset directly to iEMIR."""
import csv
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from emir_command_fixture import write_window_case


def write_waveform_case(root):
    write_window_case(root)
    lef = root / "pads.lef"
    lef.write_text(lef.read_text().replace("END PAD", """ PIN A
  DIRECTION INPUT ; USE SIGNAL ;
  PORT LAYER M1 ; RECT 1 15 3 17 ; END
 END A
END PAD"""))
    design = root / "io.def"
    design.write_text(design.read_text().replace("PINS 2 ;", """PINS 4 ;
- A + NET A + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -100 -100 ) ( 100 100 ) + FIXED ( 101000 216000 ) N ;
- B + NET B + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -100 -100 ) ( 100 100 ) + FIXED ( 111000 216000 ) N ;""").replace(
        "END DESIGN", """NETS 2 ;
- A ( PIN A ) ( u0 A ) + USE SIGNAL ;
- B ( PIN B ) ( u1 A ) + USE SIGNAL ;
END NETS
END DESIGN"""))
    (root / "pad.lib").write_text('''library(test) {
  time_unit : "1ns"; capacitive_load_unit(1, pf);
  voltage_unit : "1V"; leakage_power_unit : "1mW"; nom_voltage : 1.0;
  voltage_map(CORE, 1.0); voltage_map(GND, 0);
  cell(PAD) {
    area : 1;
    pg_pin(VP) { pg_type : primary_power; voltage_name : CORE; }
    pg_pin(VG) { pg_type : primary_ground; voltage_name : GND; }
    pin(A) { direction : input; related_power_pin : VP; related_ground_pin : VG;
      internal_power() { related_pg_pin : VP;
        rise_power(scalar) { values("10.0"); }
        fall_power(scalar) { values("10.0"); }
      }
    }
    leakage_power() { related_pg_pin : VP; value : 1.0; }
  }
}
''')
    (root / "test.sdc").write_text("create_clock -name clk -period 10\n")
    (root / "test.vcd").write_text("""$timescale 1ns $end
$scope module def_sources $end
$var wire 1 ! A $end
$var wire 1 % B $end
$upscope $end
$enddefinitions $end
#0
0!
0%
#10
#11
1!
#19
0!
#20
#21
1%
#29
0%
#30
#31
1!
#32
""")


def run_tcl(binary):
    with tempfile.TemporaryDirectory(prefix="ipw_iemir_tcl_") as directory:
        root = Path(directory)
        write_waveform_case(root)
        script = root / "run.tcl"
        script.write_text("""tech_lef_init -path pads.lef
def_init -path io.def
lib_init -path {pad.lib}
sdc_init -path test.sdc
vcd_init -path test.vcd
init_pw -temp_directory_path pw -thread_number 2
if {![catch {run_pw -mode average -window_ns 10}]} {error "accepted averaging with a window"}
if {![catch {run_pw -mode windowed}]} {error "accepted missing window_ns"}
set power [run_pw -mode windowed -window_ns 10]
set average [run_pw]
if {$average eq $power || ![file exists $average]} {error "missing average dataset"}
destroy_pw
init_emir -temp_directory_path emir -power $power -technology_file_path tech.txt -ploc_files {origin.ploc} -thread_number 1
run_emir
destroy_emir
flow_exit
""")
        result = subprocess.run([binary, "-script", script], cwd=root, capture_output=True, text=True, timeout=60)
        report = root / "emir/emir_reporter/ir.rpt"
        assert result.returncode == 0 and report.is_file(), result.stdout + result.stderr
        assert "IR window 2 [20, 30)" in report.read_text()


def main():
    if sys.argv[1] == "--tcl":
        run_tcl(Path(sys.argv[2]).resolve())
        return
    sys.path.insert(0, str(Path(sys.argv[1]).resolve()))
    import ecc_py

    with tempfile.TemporaryDirectory(prefix="ipw_iemir_windows_") as directory:
        root = Path(directory)
        write_waveform_case(root)
        ecc_py.tech_lef_init(str(root / "pads.lef"))
        ecc_py.def_init(str(root / "io.def"))
        ecc_py.lib_init([str(root / "pad.lib")])
        ecc_py.sdc_init(str(root / "test.sdc"))
        ecc_py.vcd_init(str(root / "test.vcd"))
        assert ecc_py.init_pw(config_dict={"-temp_directory_path": str(root / "pw"), "-thread_number": "2"})
        power = ecc_py.run_pw(mode="windowed", window_ns=10.0)
        assert isinstance(power, ecc_py.PowerDataset)
        assert power.mode == "windowed" and power.window_count == 3
        with power.path.open() as stream:
            assert stream.readline().strip() == "# mode=windowed"
            reader = csv.DictReader(stream, delimiter="\t")
            assert reader.fieldnames == ["window_index", "begin_time_ns", "end_time_ns", "instance_name",
                                         "power_pin", "ground_pin", "voltage_v", "internal_power_w",
                                         "switching_power_w", "leakage_power_w"]
            records = list(reader)
        assert [int(r["window_index"]) for r in records] == [0, 0, 1, 1, 2, 2]
        assert all((r["power_pin"], r["ground_pin"]) == ("VP", "VG") for r in records)
        # The SDC clock is 10 ns. Explicit 5 ns windows must override it.
        finer = ecc_py.run_pw(mode="windowed", window_ns=5)
        assert finer.window_count == 6
        average = ecc_py.run_pw(mode="average")
        assert average.mode == "average" and average.window_count == 1
        with average.path.open() as stream:
            assert stream.readline().strip() == "# mode=average"
            data = list(csv.DictReader(stream, delimiter="\t"))
            assert len(data) == 2
            assert all((r["begin_time_ns"], r["end_time_ns"]) == ("0", "32") for r in data)
            # u0's third transition at 31 ns only counts in the full-trace average.
            internal = {row["instance_name"]: float(row["internal_power_w"]) for row in data}
            assert math.isclose(internal["u0"], 3 * 0.010 / 32)
            assert math.isclose(internal["u1"], 2 * 0.010 / 32)
        for args in (dict(mode="invalid"), dict(mode="average", window_ns=1), dict(mode="windowed", window_ns=0),
                     dict(mode="windowed", window_ns=math.nan), dict(mode="windowed", window_ns=-1),
                     dict(mode="windowed", window_ns=0.5), dict(mode="windowed", window_ns=3.4),
                     dict(mode="windowed", window_ns=math.inf), dict(mode="windowed", window_ns=33)):
            try:
                ecc_py.run_pw(**args)
            except ValueError:
                continue
            raise AssertionError(f"unexpectedly accepted {args}")
        assert set(power.path.parent.glob("power*.tsv")) == {power.path, finer.path, average.path}
        retry = ecc_py.run_pw(mode="windowed", window_ns=10)
        assert retry.window_count == 3 and retry.path.read_bytes() == power.path.read_bytes()
        # Loading another trace with an equal signal count must replace both
        # the whole-trace activities and each worker's signal-to-pin mapping.
        changed = root / "changed.vcd"
        vcd = (root / "test.vcd").read_text().split("#20\n")[0]
        changed.write_text(vcd.replace("! A $", "! B $").replace("% B $", "% unused $") + "#40\n")
        assert ecc_py.vcd_init(changed)
        changed_avg = ecc_py.run_pw()
        changed_windows = ecc_py.run_pw(mode="windowed", window_ns=10)
        with changed_avg.path.open() as stream:
            next(stream)
            samples = list(csv.DictReader(stream, delimiter="\t"))
            assert all(r["end_time_ns"] == "40" for r in samples)
            activity = {r["instance_name"]: float(r["internal_power_w"]) for r in samples}
            assert math.isclose(activity["u1"], 2 * 0.010 / 40), activity
        with changed_windows.path.open() as stream:
            next(stream)
            activity = {int(r["window_index"]): float(r["internal_power_w"])
                        for r in csv.DictReader(stream, delimiter="\t") if r["instance_name"] == "u1"}
            assert activity == {0: 0.0, 1: 0.002, 2: 0.0, 3: 0.0}, activity
        ecc_py.destroy_pw()

        # A new session may keep the design name and instance count but use a
        # different clock. The fallback activity of unannotated A must follow it.
        (root / "slower.sdc").write_text("create_clock -name clk -period 20\n")
        assert ecc_py.sdc_init(root / "slower.sdc")
        assert ecc_py.init_pw(config_dict={"-temp_directory_path": str(root / "slower"), "-thread_number": "2"})
        slower = ecc_py.run_pw(mode="windowed", window_ns=10)
        with slower.path.open() as stream:
            next(stream)
            estimated = [float(r["internal_power_w"]) for r in csv.DictReader(stream, delimiter="\t")
                         if r["instance_name"] == "u0"]
            assert len(estimated) == 4 and all(math.isclose(v, 0.00005) for v in estimated), estimated
        # Adjacent ticks beyond the exact integer range of a double would both
        # serialize as the same ns value. Never publish this as an untimed load.
        late = root / "late.vcd"
        late.write_text(vcd.split("#0\n")[0] + "#9007199254740992\n0!\n0%\n#9007199254740993\n")
        assert ecc_py.vcd_init(late)
        try:
            ecc_py.run_pw(mode="windowed", window_ns=1)
        except ValueError as error:
            assert "bounds" in str(error), error
        else:
            raise AssertionError("accepted indistinguishable VCD window bounds")
        ecc_py.destroy_pw()

        # The first handle must still refer to the original samples after other runs and destroy_pw.
        for case, dataset in (("windows", power), ("average", average)):
            assert ecc_py.init_emir(power=dataset, temp_directory_path=str(root / case),
                                    technology_file_path=str(root / "tech.txt"),
                                    ploc_files=[str(root / "origin.ploc")], thread_number=1)
            assert ecc_py.run_emir()
            ecc_py.destroy_emir()
        assert (root / "average/emir_reporter/ir.rpt").exists()
        assert not (root / "average/emir_reporter/ir_windows.tsv").exists()
        with (root / "windows/emir_reporter/ir_windows.tsv").open() as stream:
            rows = list(csv.DictReader(stream, delimiter="\t"))
        assert len(rows) == 6, rows
        # VP has two disjoint M1 shapes ([1,4] center 2.5 and [6,8] center 7.0),
        # so exact per-rect extraction yields 24.5 mV on VDD (19.0 mV on VSS).
        assert math.isclose(max(float(r["max_drop_v"]) for r in rows), 0.0245, abs_tol=1e-12), rows
        assert "IR window 2 [20, 30)" in (root / "windows/emir_reporter/ir.rpt").read_text()
        for net in ("VDD", "VSS"):
            by_net = [r for r in rows if r["net"] == net]
            for row in by_net[1:]:
                assert math.isclose(float(row["load_current_a"]), 0.004), row
            assert float(by_net[2]["max_drop_v"]) > float(by_net[1]["max_drop_v"])
        print("A single power dataset interface drives average and synchronized IR solves")


if __name__ == "__main__":
    main()

"""Check explicit DEF supply selection and session lifecycle through Tcl/Python solves."""
import csv
import json
import math
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from emir_command_fixture import write_lef

POWER_HEADER = ("window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\t"
                "voltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\n")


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
    (root / "supply.ploc").write_text("supply 108 203 M1 VDD\nreturn 108 211 M1 VSS\n")
    (root / "power.tsv").write_text(
        "# mode=average\n" + POWER_HEADER + "0\t\t\tu0\t\t\t1\t0.001\t0\t0\n"
    )
    (root / "pin_power.tsv").write_text(
        "# mode=average\n" + POWER_HEADER + "0\t\t\tu0\tVP\tVG\t1\t0.001\t0\t0\n"
    )
    (root / "tech.txt").write_text("METAL M1 { RESISTANCE 0.1 EM 1 }\nMETAL M2 { RESISTANCE 0.1 EM 1 }\n")
    (root / "protected").mkdir()
    (root / "protected" / "keep").write_text("prior result")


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


def check_tcl(binary, root):
    script = root / "def_sources.tcl"
    script.write_text(r'''
proc must_fail {command pattern} {
    if {![catch {uplevel 1 $command} message]} { error "accepted invalid source selection: $command" }
    if {![string match $pattern $message]} { error "unexpected error: $message" }
}
tech_lef_init -path pads.lef
def_init -path io.def
set common [list -power power.tsv -technology_file_path tech.txt -thread_number 1]
must_fail {run_emir} {*not initialized*}
must_fail {init_emir {*}$common -temp_directory_path protected} {*ploc_files*add_ploc_from_top_def*}
must_fail {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def 0} {*ploc_files*add_ploc_from_top_def*}
must_fail {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def 2} {*0 or 1*}
must_fail {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def -1} {*0 or 1*}
foreach value {1garbage 1.5 garbage 0garbage {}} {
    must_fail {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def $value} {*0 or 1*}
}
must_fail {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def 1 -ploc_files {supply.ploc}} {*mutually exclusive*}
must_fail {init_emir {*}$common -temp_directory_path protected -thread_number 1garbage -add_ploc_from_top_def 1} {*integer*}
if {![file exists protected/keep]} { error "invalid source selection deleted prior results" }
init_emir {*}$common -temp_directory_path tcl_io -add_ploc_from_top_def 1
run_emir
destroy_emir
destroy_emir
# The omitted option must revert to off even after the preceding enabled run.
init_emir {*}$common -temp_directory_path tcl_file -ploc_files {supply.ploc}
run_emir
destroy_emir
init_emir {*}$common -temp_directory_path tcl_zero -ploc_files {supply.ploc} -add_ploc_from_top_def 0
run_emir
destroy_emir
# Preserves unrelated files in the output directory across a real run.
init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def 1
run_emir
destroy_emir
def_init -path wildcard.def
init_emir -power pin_power.tsv -technology_file_path tech.txt -thread_number 1 -temp_directory_path tcl_wildcard -ploc_files {supply.ploc}
run_emir
destroy_emir
set fh [open passed w]
puts $fh PASS
close $fh
flow_exit
''')
    result = subprocess.run([binary, "-script", str(script)], cwd=root, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0 and (root / "passed").exists(), result.stdout + result.stderr
    assert (root / "protected" / "keep").read_text() == "prior result"
    for name in ("tcl_io", "tcl_file", "tcl_zero", "protected", "tcl_wildcard"):
        assert source_counts(root / name) == {"VDD": 1, "VSS": 1}, name

    coverage = root / "tcl_wildcard" / "emir_reporter" / "supply_coverage.rpt"
    summary = {}
    for line in coverage.read_text().splitlines():
        if line and not line.startswith("#"):
            key, value = line.split()
            summary[key] = float(value)
    assert math.isclose(summary["total_explicit_supply_power_w"], 0.001, rel_tol=1e-9, abs_tol=1e-12), summary
    assert math.isclose(summary["power_side_analyzed_w"], 0.001, rel_tol=1e-9, abs_tol=1e-12), summary
    assert summary["incomplete_supply_power_w"] == 0.0, summary
    assert summary["unmapped_power_current_a"] == 0.0, summary
    assert summary["unmapped_ground_current_a"] == 0.0, summary
    assert summary["supplies_without_both_contacts"] == 0.0, summary

    # Opt-in does not invent a source when DEF has only routed PG geometry.
    # Also verify recoverable error in Tcl catch without ECC_LOGGER_THROW_ON_ERROR.
    script.write_text("""tech_lef_init -path pads.lef
def_init -path no_io.def
init_emir -temp_directory_path no_io -power power.tsv -technology_file_path tech.txt -thread_number 1 -add_ploc_from_top_def 1
if {![catch {run_emir} msg]} { error "accepted sourceless DEF" }
if {![string match {*does not have a PLOC or IO source*} $msg]} { error "unexpected: $msg" }
destroy_emir
set fh [open no_io_caught w]
puts $fh OK
close $fh
flow_exit
""")
    result = subprocess.run([binary, "-script", str(script)], cwd=root, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0 and (root / "no_io_caught").exists(), result.stdout + result.stderr


def check_python(module_dir, root):
    sys.path.insert(0, str(Path(module_dir).resolve()))
    import ecc_py

    ecc_py.tech_lef_init(str(root / "pads.lef"))
    ecc_py.def_init(str(root / "io.def"))
    common = dict(power=str(root / "power.tsv"), technology_file_path=str(root / "tech.txt"), thread_number=1)
    for options, detail in (({}, "add_ploc_from_top_def"),
                            ({"add_ploc_from_top_def": False}, "add_ploc_from_top_def"),
                            ({"add_ploc_from_top_def": True, "ploc_files": [str(root / "supply.ploc")]}, "mutually exclusive")):
        try:
            ecc_py.init_emir(temp_directory_path=str(root / "protected"), **common, **options)
        except (RuntimeError, ValueError) as error:
            assert detail in str(error), error
        else:
            raise AssertionError("Python accepted invalid source selection")
    assert (root / "protected" / "keep").exists()
    for name, options in (("python_io", {"add_ploc_from_top_def": True}),
                          ("python_file", {"ploc_files": [str(root / "supply.ploc")]}),
                          ("python_zero", {"ploc_files": [str(root / "supply.ploc")], "add_ploc_from_top_def": False})):
        assert ecc_py.init_emir(temp_directory_path=str(root / name), **common, **options)
        assert ecc_py.run_emir()
        ecc_py.destroy_emir()
        assert source_counts(root / name) == {"VDD": 1, "VSS": 1}, name


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="iemir_def_source_") as folder:
        root = Path(folder)
        write_inputs(root)
        check_tcl(binary, root)
        if len(sys.argv) > 2:
            check_python(sys.argv[2], root)
    print("Explicit DEF source selection passed")


if __name__ == "__main__":
    main()

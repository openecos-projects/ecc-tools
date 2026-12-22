"""Check strict ploc_files supply selection and session lifecycle through Tcl/Python solves."""
import math
from pathlib import Path
import subprocess
import sys
import tempfile

from emir_command_fixture import source_counts, write_inputs


def check_tcl(binary, root):
    (root / "blank_ground_power.tsv").write_text(
        "# mode=average\n"
        "window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\t"
        "voltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\n"
        "0\t\t\tu0\tVP\t\t1\t0.001\t0\t0\n"
    )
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
must_fail {init_emir {*}$common -temp_directory_path protected} {*ploc_files*}
must_fail {init_emir {*}$common -temp_directory_path protected -ploc_files {}} {*ploc_files*}
must_fail {init_emir {*}$common -temp_directory_path protected -thread_number 1garbage -ploc_files {supply.ploc}} {*integer*}
if {![catch {init_emir {*}$common -temp_directory_path protected -add_ploc_from_top_def 1} _]} {
    error "removed legacy -add_ploc_from_top_def option was accepted"
}
if {![catch {init_emir {*}$common -temp_directory_path protected -ploc_files {supply.ploc} -supply_ground_pins {VP=VG}} _]} {
    error "removed legacy -supply_ground_pins option was accepted"
}
must_fail {init_emir {*}$common -temp_directory_path protected -ploc_files {supply.ploc} -supply_ground_nets {VDD}} {*POWER_NET=GROUND_NET*}
if {![file exists protected/keep]} { error "invalid source selection deleted prior results" }
init_emir {*}$common -temp_directory_path tcl_file -ploc_files {supply.ploc}
run_emir
destroy_emir
destroy_emir
# Preserves unrelated files in the output directory across a real run.
init_emir {*}$common -temp_directory_path protected -ploc_files {supply.ploc}
run_emir
destroy_emir
def_init -path wildcard.def
init_emir -power pin_power.tsv -technology_file_path tech.txt -thread_number 1 -temp_directory_path tcl_wildcard -ploc_files {supply.ploc}
run_emir
destroy_emir
init_emir -power blank_ground_power.tsv -technology_file_path tech.txt -thread_number 1 -temp_directory_path tcl_missing_pair -ploc_files {supply.ploc}
must_fail {run_emir} {*SUPPLY_PAIR_MISSING*}
destroy_emir
init_emir -power blank_ground_power.tsv -technology_file_path tech.txt -thread_number 1 -temp_directory_path tcl_net_pair -ploc_files {supply.ploc} -supply_ground_nets {VDD=VSS}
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
    for name in ("tcl_file", "protected", "tcl_wildcard", "tcl_net_pair"):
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

    # Verify recoverable error in Tcl catch when PLOC coordinates miss routed PG geometry.
    (root / "off_grid.ploc").write_text("bad_vdd 0 0 M1 VDD\nbad_vss 0 0 M1 VSS\n")
    script.write_text("""tech_lef_init -path pads.lef
def_init -path no_io.def
init_emir -temp_directory_path off_grid -power power.tsv -technology_file_path tech.txt -thread_number 1 -ploc_files {off_grid.ploc}
if {![catch {run_emir} msg]} { error "accepted disconnected PLOC source" }
if {![string match {*not on routed net*} $msg]} { error "unexpected: $msg" }
destroy_emir
set fh [open off_grid_caught w]
puts $fh OK
close $fh
flow_exit
""")
    result = subprocess.run([binary, "-script", str(script)], cwd=root, capture_output=True, text=True, timeout=60)
    assert result.returncode == 0 and (root / "off_grid_caught").exists(), result.stdout + result.stderr


def check_python(module_dir, root):
    sys.path.insert(0, str(Path(module_dir).resolve()))
    import ecc_py

    ecc_py.tech_lef_init(str(root / "pads.lef"))
    ecc_py.def_init(str(root / "io.def"))
    common = dict(power=str(root / "power.tsv"), technology_file_path=str(root / "tech.txt"), thread_number=1)
    for options in ({}, {"ploc_files": []}):
        try:
            ecc_py.init_emir(temp_directory_path=str(root / "protected"), **common, **options)
        except (RuntimeError, ValueError) as error:
            assert "ploc_files" in str(error), error
        else:
            raise AssertionError("Python accepted empty ploc_files")
    try:
        ecc_py.init_emir(temp_directory_path=str(root / "protected"), **common, add_ploc_from_top_def=True)
    except TypeError:
        pass
    else:
        raise AssertionError("Python still accepted removed add_ploc_from_top_def argument")
    try:
        ecc_py.init_emir(temp_directory_path=str(root / "protected"), **common,
                         ploc_files=[str(root / "supply.ploc")], supply_ground_pins={"VP": "VG"})
    except TypeError:
        pass
    else:
        raise AssertionError("Python still accepted removed supply_ground_pins argument")
    assert (root / "protected" / "keep").exists()
    assert ecc_py.init_emir(temp_directory_path=str(root / "python_file"), **common,
                            ploc_files=[str(root / "supply.ploc")])
    assert ecc_py.run_emir()
    ecc_py.destroy_emir()
    assert source_counts(root / "python_file") == {"VDD": 1, "VSS": 1}
    assert ecc_py.init_emir(
        temp_directory_path=str(root / "python_net_pair"),
        power=str(root / "blank_ground_power.tsv"),
        technology_file_path=str(root / "tech.txt"),
        thread_number=1,
        ploc_files=[str(root / "supply.ploc")],
        supply_ground_nets={"VDD": "VSS"},
    )
    assert ecc_py.run_emir()
    ecc_py.destroy_emir()
    assert source_counts(root / "python_net_pair") == {"VDD": 1, "VSS": 1}


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="iemir_def_source_") as folder:
        root = Path(folder)
        write_inputs(root)
        check_tcl(binary, root)
        if len(sys.argv) > 2:
            check_python(sys.argv[2], root)
    print("PLOC supply selection and session lifecycle passed")


if __name__ == "__main__":
    main()

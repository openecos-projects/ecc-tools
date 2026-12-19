"""Exercise missing/invalid/case-folded EM rule semantics through real solves and canonical outputs."""
import csv
from pathlib import Path
import subprocess
import sys
import tempfile

from def_source_command_test import write_inputs


def main():
    binary = str(Path(sys.argv[1]).resolve())
    with tempfile.TemporaryDirectory(prefix="iemir_em_rules_") as directory:
        root = Path(directory)
        write_inputs(root)
        # io.def splits M1 across VP's two M1 port shapes (3 VDD edges) and VG (2 VSS edges) = 5 wire edges.
        cases = (
            ("missing", "METAL M1 { RESISTANCE 0.1 }", 0, 5, 0),
            ("zero", "METAL M1 { RESISTANCE 0.1 EM 0 }", 0, 0, 5),
            ("negative", "METAL M1 { RESISTANCE 0.1 EM -1 }", 0, 0, 5),
            ("nan", "METAL M1 { RESISTANCE 0.1 EM nan }", 0, 5, 0),
            ("infinite", "METAL M1 { RESISTANCE 0.1 EM inf }", 0, 5, 0),
            ("valid", "METAL M1 { RESISTANCE 0.1 EM 1 }", 5, 0, 0),
            ("case_folded", "metal m1 { Resistance 0.1 em 1 }", 5, 0, 0),
        )
        for name, tech_text, exp_eval, exp_no_rule, exp_invalid in cases:
            (root / "tech.txt").write_text(tech_text + "\n")
            script = root / "run.tcl"
            script.write_text(f'''tech_lef_init -path pads.lef
def_init -path io.def
init_emir -temp_directory_path {name} -power power.tsv -technology_file_path tech.txt -add_ploc_from_top_def 1 -thread_number 1
run_emir
destroy_emir
flow_exit
''')
            result = subprocess.run([binary, "-script", str(script)], cwd=root,
                                    stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                    universal_newlines=True)
            assert result.returncode == 0, result.stdout + result.stderr
            rep = root / name / "emir_reporter"
            with (rep / "em_summary.csv").open() as stream:
                row = next(csv.DictReader(stream))
            assert int(row["evaluated"]) == exp_eval, (name, row)
            assert int(row["no_rule"]) == exp_no_rule, (name, row)
            assert int(row["invalid_input"]) == exp_invalid, (name, row)
            em_rpt = (rep / "em.rpt").read_text()
            if exp_eval == 0:
                assert "\tN/A\t" in em_rpt, (name, em_rpt)
            else:
                assert "%" in em_rpt and "\tN/A\t" not in em_rpt, (name, em_rpt)
            # Legacy dump files must never be produced.
            assert not (rep / "em_evaluation.csv").exists()
            assert not (rep / "ir_drop.json").exists()

        # Verify hardcoded MET1 alias no longer matches LEF layer M1.
        (root / "tech.txt").write_text("METAL MET1 { RESISTANCE 0.1 EM 1 }\n")
        script = root / "run_alias.tcl"
        script.write_text('''tech_lef_init -path pads.lef
def_init -path io.def
init_emir -temp_directory_path alias_rejected -power power.tsv -technology_file_path tech.txt -add_ploc_from_top_def 1 -thread_number 1
if {![catch {run_emir} msg]} { error "accepted legacy MET1 alias for M1" }
if {![string match {*no sheet resistance for routing layer M1*} $msg]} { error "unexpected: $msg" }
destroy_emir
set fh [open alias_rejected_ok w]
puts $fh OK
close $fh
flow_exit
''')
        result = subprocess.run([binary, "-script", str(script)], cwd=root, capture_output=True, text=True)
        assert result.returncode == 0 and (root / "alias_rejected_ok").exists(), result.stdout + result.stderr

        # End-to-end LEF/DEF check: macro with asymmetric FS-sensitive multi-rect MET4 PG pins
        # contacted only by VIA4 drops from MET5 stripes (no MET4 specialnet wires over macro),
        # plus a gap VIA4 between fingers (must carry 0 current) and an edge-enclosure VIA4.
        (root / "macro.lef").write_text('''VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.005 ;
LAYER MET4 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 1 ; WIDTH 0.4 ; RESISTANCE RPERSQ 0.1 ; END MET4
LAYER VIA4 TYPE CUT ; WIDTH 0.1 ; END VIA4
LAYER MET5 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 1 ; WIDTH 1.0 ; RESISTANCE RPERSQ 0.1 ; END MET5
VIA V4_MACRO DEFAULT
 RESISTANCE 1 ;
 LAYER MET4 ; RECT -0.05 -0.05 0.05 0.05 ;
 LAYER VIA4 ; RECT -0.05 -0.05 0.05 0.05 ;
 LAYER MET5 ; RECT -0.05 -0.05 0.05 0.05 ;
END V4_MACRO
MACRO TEST_SRAM
 CLASS BLOCK ;
 ORIGIN 0 0 ;
 SIZE 20 BY 30 ;
 SYMMETRY X Y R90 ;
 PIN VDD
  DIRECTION INOUT ; USE POWER ;
  PORT LAYER MET4 ;
   RECT 2.0 0.0 3.0 10.0 ;
   RECT 12.0 0.0 13.0 10.0 ;
  END
 END VDD
 PIN VSS
  DIRECTION INOUT ; USE GROUND ;
  PORT LAYER MET4 ;
   RECT 6.0 0.0 7.0 10.0 ;
   RECT 16.0 0.0 17.0 10.0 ;
  END
 END VSS
END TEST_SRAM
END LIBRARY
''')
        # Under FS at (32000, 32000) with height=30000: y in [0, 10000] maps to [52000, 62000].
        # VDD fingers occupy x=[34000,35000] and [44000,45000], y=[52000,62000].
        # A gap via at x=39500 lies between fingers; an edge via at x=45030 overlaps only via bottom enclosure.
        (root / "macro.def").write_text('''VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN macro_via_contact ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100000 100000 ) ;
COMPONENTS 1 ;
- u_sram TEST_SRAM + FIXED ( 32000 32000 ) FS ;
END COMPONENTS
SPECIALNETS 2 ;
- VDD ( u_sram VDD ) + USE POWER
  + ROUTED MET5 1000 ( 30000 55000 ) ( 60000 55000 )
  NEW MET5 0 ( 34500 55000 ) V4_MACRO
  NEW MET5 0 ( 39500 55000 ) V4_MACRO
  NEW MET5 0 ( 44500 55000 ) V4_MACRO
  NEW MET5 0 ( 45030 55000 ) V4_MACRO ;
- VSS ( u_sram VSS ) + USE GROUND
  + ROUTED MET5 1000 ( 30000 58000 ) ( 60000 58000 )
  NEW MET5 0 ( 38500 58000 ) V4_MACRO
  NEW MET5 0 ( 48500 58000 ) V4_MACRO ;
END SPECIALNETS
END DESIGN
''')
        (root / "macro.ploc").write_text("S_VDD 30 55 MET5 VDD\nS_VSS 30 58 MET5 VSS\n")
        (root / "macro_power.tsv").write_text(
            "# mode=average\n"
            "window_index\tbegin_time_ns\tend_time_ns\tinstance_name\tpower_pin\tground_pin\t"
            "voltage_v\tinternal_power_w\tswitching_power_w\tleakage_power_w\n"
            "0\t\t\tu_sram\tVDD\tVSS\t1.2\t0.0036\t0\t0\n"
        )
        (root / "macro.tech").write_text(
            "METAL MET4 { RESISTANCE 0.1 EM 1.0 }\n"
            "METAL MET5 { RESISTANCE 0.1 EM 1.0 }\n"
            "VIA VIA4 { RESISTANCE 1.0 EM 1.0 AREA 0.01 LOWERLAYER MET4 UPPERLAYER MET5 }\n"
        )
        macro_script = root / "run_macro.tcl"
        macro_script.write_text('''tech_lef_init -path macro.lef
def_init -path macro.def
init_emir -temp_directory_path macro_out -power macro_power.tsv -technology_file_path macro.tech -ploc_files {macro.ploc} -allow_unmapped_pg_pins 0 -thread_number 1
run_emir
destroy_emir
flow_exit
''')
        macro_res = subprocess.run([binary, "-script", str(macro_script)], cwd=root, capture_output=True, text=True)
        assert macro_res.returncode == 0, macro_res.stdout + macro_res.stderr
        cov_values = {}
        for line in (root / "macro_out" / "emir_reporter" / "supply_coverage.rpt").read_text().splitlines():
            if line and not line.startswith("#"):
                k, v = line.split()
                cov_values[k] = float(v)
        assert cov_values["supplies_without_both_contacts"] == 0.0, cov_values
        assert cov_values["unmapped_power_current_a"] == 0.0, cov_values
        assert cov_values["unmapped_ground_current_a"] == 0.0, cov_values
        assert abs(cov_values["power_side_analyzed_w"] - 0.0036) < 1e-12, cov_values
        # 3 mA total divided equally across 3 contacted VDD vias (34.5, 44.5, 45.03) => 1.0 mA each; gap via 39.5 carries 0.
        em_lines = [ln for ln in (root / "macro_out" / "emir_reporter" / "em.rpt").read_text().splitlines() if "V4_MACRO" in ln]
        vdd_via_currents = {}
        for ln in em_lines:
            left, right = ln.split("\t", 1)
            coord = left.split()[-1]
            rfields = right.split()
            if len(rfields) >= 3 and rfields[2] == "VDD":
                vdd_via_currents[coord] = float(rfields[1])
        assert len(vdd_via_currents) == 4, (vdd_via_currents, em_lines)
        for coord in ("(34.500,55.000)", "(44.500,55.000)", "(45.030,55.000)"):
            assert coord in vdd_via_currents and abs(vdd_via_currents[coord] - 1.0e-3) < 1e-6, (coord, vdd_via_currents)
        assert "(39.500,55.000)" in vdd_via_currents and abs(vdd_via_currents["(39.500,55.000)"]) < 1e-9, vdd_via_currents
        print("EM rule file integration passed")


if __name__ == "__main__":
    main()

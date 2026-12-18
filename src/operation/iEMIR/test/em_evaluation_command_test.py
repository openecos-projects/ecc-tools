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
        cases = (
            ("missing", "METAL M1 { RESISTANCE 0.1 }", 0, 4, 0),
            ("zero", "METAL M1 { RESISTANCE 0.1 EM 0 }", 0, 0, 4),
            ("negative", "METAL M1 { RESISTANCE 0.1 EM -1 }", 0, 0, 4),
            ("nan", "METAL M1 { RESISTANCE 0.1 EM nan }", 0, 4, 0),
            ("infinite", "METAL M1 { RESISTANCE 0.1 EM inf }", 0, 4, 0),
            ("valid", "METAL M1 { RESISTANCE 0.1 EM 1 }", 4, 0, 0),
            ("case_folded", "metal m1 { Resistance 0.1 em 1 }", 4, 0, 0),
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
        print("EM rule file integration passed")


if __name__ == "__main__":
    main()

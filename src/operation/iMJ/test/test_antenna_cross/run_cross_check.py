#!/usr/bin/env python3
# ***************************************************************************************
# Copyright (c) 2023-2025 Peng Cheng Laboratory
# Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
#
# iEDA is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
# ***************************************************************************************
#
# run_cross_check.py -- run the same antenna test cases through iMJ and through a
# KLayout-based reference checker, then diff the two reports.
#
# For every case (a LEF/DEF pair, the single source of truth):
#   1. make_gds.py      builds the GDS KLayout consumes (KLayout's LEF/DEF reader).
#   2. ecc_bin          runs iMJ's antenna checker through a generated Tcl script;
#                       the result is antenna_violations.json.
#   3. reference_check.py runs the KLayout LayoutToNetlist-based reference; the
#                       result is ref.json with the same row schema.
#   4. The two violation sets are diffed row by row on (net, layer, type) with
#      ratio/threshold comparison:
#         FN    -- reference reports it, iMJ does not (the bug class we hunt)
#         FP    -- iMJ reports it, the reference does not
#         VALUE -- both report it but ratio/threshold disagree
#
# Exit code is non-zero when any difference is found (or when a step fails), so the
# script doubles as a regression test once the differences are fixed.

import argparse
import json
import os
import shutil
import subprocess
import sys

CASES = [
    {"name": "main", "tech": "tech.lef", "def": "cases_main.def.in"},
    {"name": "ruleless", "tech": "tech_ruleless_m2.lef", "def": "cases_ruleless.def.in"},
    {"name": "minusdiff", "tech": "tech_minusdiff.lef", "def": "cases_minusdiff.def.in"},
    {"name": "equality", "tech": "tech.lef", "def": "cases_equality.def.in"},
]

RATIO_REL_TOL = 1e-6
THRESHOLD_ABS_TOL = 1e-9


def run(cmd, cwd, log_path):
    with open(log_path, "w") as log:
        result = subprocess.run(
            cmd, cwd=cwd, stdout=log, stderr=subprocess.STDOUT, timeout=600
        )
    if result.returncode != 0:
        with open(log_path) as log:
            tail = "".join(log.readlines()[-40:])
        raise RuntimeError(f"command failed ({result.returncode}): {' '.join(cmd)}\n{tail}")
    return result


def build_gds(case, src, data, work, klayout):
    gds = os.path.join(work, f"{case['name']}.gds")
    run(
        [
            klayout, "-b", "-r", os.path.join(src, "make_gds.py"),
            "-rd", f"tech={os.path.join(data, case['tech'])}",
            "-rd", f"cells={os.path.join(data, 'cells.lef')}",
            "-rd", f"def_file={os.path.join(data, case['def'])}",
            "-rd", f"map_file={os.path.join(data, 'lefdef.map')}",
            "-rd", f"out={gds}",
        ],
        cwd=work,
        log_path=os.path.join(work, f"{case['name']}.make_gds.log"),
    )
    return gds


def run_imj(case, src, data, work, ecc_bin):
    out_dir = os.path.join(work, f"{case['name']}.imj")
    os.makedirs(out_dir, exist_ok=True)
    tcl_path = os.path.join(work, f"{case['name']}.imj.tcl")
    step_json = os.path.join(out_dir, "antennaCheck.step.json")
    with open(tcl_path, "w") as stream:
        stream.write(
            "tech_lef_init -path {{{tech}}}\n"
            "lef_init -path {{{cells}}}\n"
            "def_init -path {{{design}}}\n"
            "init_mj -temp_directory_path {{{out}}}\n"
            "check_antenna -step_json {{{step}}}\n"
            "destroy_mj\n"
            "flow_exit\n".format(
                tech=os.path.join(data, case["tech"]),
                cells=os.path.join(data, "cells.lef"),
                design=os.path.join(data, case["def"]),
                out=out_dir,
                step=step_json,
            )
        )
    run(
        [ecc_bin, "-script", tcl_path],
        cwd=work,
        log_path=os.path.join(work, f"{case['name']}.imj.log"),
    )
    if not os.path.isfile(step_json):
        raise RuntimeError(f"iMJ did not produce {step_json}")
    # Passing -step_json also enables the full, uncapped antenna_violations.json.
    detail = os.path.join(out_dir, "antenna_checker", "antenna_violations.json")
    if not os.path.isfile(detail):
        raise RuntimeError(f"iMJ did not produce {detail}")
    with open(detail) as stream:
        payload = json.load(stream)
    violations = payload["violations"]
    if payload.get("violation_count") != len(violations):
        raise RuntimeError(
            f"iMJ detail JSON truncated: {payload.get('violation_count')} "
            f"violations but only {len(violations)} rows"
        )
    return violations


def run_reference(case, src, data, work, klayout, gds):
    out = os.path.join(work, f"{case['name']}.ref.json")
    run(
        [
            klayout, "-b", "-r", os.path.join(src, "reference_check.py"),
            "-rd", f"gds={gds}",
            "-rd", f"tech={os.path.join(data, case['tech'])}",
            "-rd", f"map_file={os.path.join(data, 'lefdef.map')}",
            "-rd", f"out={out}",
        ],
        cwd=work,
        log_path=os.path.join(work, f"{case['name']}.ref.log"),
    )
    with open(out) as stream:
        return json.load(stream)["violations"]


def index_rows(rows):
    indexed = {}
    for row in rows:
        key = (row["net"], row["layer"], row["type"])
        if key in indexed:
            raise RuntimeError(f"duplicate violation key {key}")
        indexed[key] = row
    return indexed


def close(a, b, rel, abs_tol):
    return abs(a - b) <= max(rel * max(abs(a), abs(b)), abs_tol)


def diff_case(case_name, imj_rows, ref_rows):
    imj = index_rows(imj_rows)
    ref = index_rows(ref_rows)
    findings = []
    for key in sorted(set(imj) | set(ref)):
        in_imj, in_ref = key in imj, key in ref
        if in_imj and not in_ref:
            findings.append({
                "case": case_name, "kind": "FP", "net": key[0], "layer": key[1],
                "type": key[2], "imj_ratio": imj[key]["ratio"],
                "imj_threshold": imj[key]["threshold"],
            })
        elif in_ref and not in_imj:
            findings.append({
                "case": case_name, "kind": "FN", "net": key[0], "layer": key[1],
                "type": key[2], "ref_ratio": ref[key]["ratio"],
                "ref_threshold": ref[key]["threshold"],
            })
        else:
            a, b = imj[key], ref[key]
            problems = []
            if not close(a["ratio"], b["ratio"], RATIO_REL_TOL, 1e-9):
                problems.append(f"ratio imj={a['ratio']:.9g} ref={b['ratio']:.9g}")
            if not close(a["threshold"], b["threshold"], 1e-9, THRESHOLD_ABS_TOL):
                problems.append(
                    f"threshold imj={a['threshold']:.9g} ref={b['threshold']:.9g}"
                )
            if problems:
                findings.append({
                    "case": case_name, "kind": "VALUE", "net": key[0],
                    "layer": key[1], "type": key[2], "detail": "; ".join(problems),
                })
    return findings


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ecc-bin", required=True)
    parser.add_argument("--klayout", default=shutil.which("klayout") or "klayout")
    parser.add_argument("--src", required=True, help="directory of this script")
    parser.add_argument("--data", required=True, help="fixture data directory")
    parser.add_argument("--work", required=True, help="scratch/output directory")
    args = parser.parse_args()

    os.makedirs(args.work, exist_ok=True)
    all_findings = []
    summary = []
    for case in CASES:
        gds = build_gds(case, args.src, args.data, args.work, args.klayout)
        imj_rows = run_imj(case, args.src, args.data, args.work, args.ecc_bin)
        ref_rows = run_reference(case, args.src, args.data, args.work, args.klayout, gds)
        findings = diff_case(case["name"], imj_rows, ref_rows)
        all_findings.extend(findings)
        summary.append(
            f"{case['name']}: iMJ={len(imj_rows)} ref={len(ref_rows)} "
            f"diff={len(findings)}"
        )
        print(
            f"[{case['name']}] iMJ violations={len(imj_rows)} "
            f"reference violations={len(ref_rows)} differences={len(findings)}"
        )
        for finding in findings:
            if "detail" in finding:
                detail = finding["detail"]
            elif "imj_ratio" in finding:
                detail = "imj_ratio={} imj_threshold={}".format(
                    finding["imj_ratio"], finding["imj_threshold"])
            else:
                detail = "ref_ratio={} ref_threshold={}".format(
                    finding["ref_ratio"], finding["ref_threshold"])
            row = dict(finding)
            row["detail"] = detail
            print("   {kind:5s} {net}/{layer}/{type}: {detail}".format(**row))

    report = {"summary": summary, "findings": all_findings}
    report_path = os.path.join(args.work, "cross_check_report.json")
    with open(report_path, "w") as stream:
        json.dump(report, stream, indent=1)
    print(f"report: {report_path}")
    if all_findings:
        print(f"FAILED: {len(all_findings)} difference(s) between iMJ and reference")
        return 1
    print("OK: iMJ and the KLayout reference agree on every case")
    return 0


if __name__ == "__main__":
    sys.exit(main())

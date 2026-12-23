"""Regenerate native API inputs from an ICS55 v2 ECC GCD workspace."""

import argparse
import gzip
import hashlib
import json
import shutil
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("workspace", type=Path)
    parser.add_argument("--pdk-root", type=Path, required=True)
    args = parser.parse_args()
    workspace = args.workspace.resolve()
    pdk_root = args.pdk_root.resolve()
    fixture = Path(__file__).parent / "fixtures/gcd/v2"
    flow = json.loads((workspace / "home/flow.json").read_text())
    if not all(step["state"] == "Success" for step in flow["steps"]):
        raise ValueError("Regeneration requires a successfully completed workspace")
    db = json.loads((workspace / "config/db_ecc.json").read_text())
    workspace_pdk_root = Path(db["INPUT"]["tech_lef_path"]).parents[2]
    version = (pdk_root / "VERSION").read_text().strip()
    if version != "ics55-v2":
        raise ValueError("Expected an ICS55 v2 PDK")
    for vt in ("SVT", "LVT", "HVT"):
        lef = f"IP/STD_cell/ICsprout55_SC9T_BASIC_{vt}/lef/ICsprout55_9T{vt}_basic.lef"
        if not (pdk_root / lef).is_file() or str(workspace_pdk_root / lef) not in db["INPUT"]["lef_paths"]:
            raise ValueError(f"Missing ICS55 9T {vt} LEF in the PDK or workspace")
    stages = {step["name"].lower(): step for step in flow["steps"]}

    def output(stage, suffix):
        step = stages[stage]
        return f"{step['directory']}/output/gcd_{step['name']}.{suffix}"

    inputs = {
        "floorplan_in.v.gz": output("synthesis", "v.gz"),
        "cts_in.def.gz": output("diff_sizing", "def.gz"),
        "cts_in.v.gz": output("diff_sizing", "v.gz"),
        "route_in.def.gz": output("timing_optimization", "def.gz"),
        "route_in.v.gz": output("timing_optimization", "v.gz"),
        "harden_in.def.gz": output("filler", "def.gz"),
        "harden_in.v.gz": output("filler", "v.gz"),
    }
    for name, relative in inputs.items():
        data = gzip.decompress((workspace / relative).read_bytes())
        if b"_9T" not in data:
            raise ValueError(f"No ICS55 9T cells in {relative}")
        (fixture / "input" / name).write_bytes(gzip.compress(data, mtime=0))
    spef = workspace / stages["rcx"]["directory"] / "output/gcd_TYPICAL_25C.spef"
    compressed = spef.with_suffix(".spef.gz")
    target = fixture / "spef" / spef.name
    if compressed.is_file():
        target.write_bytes(gzip.decompress(compressed.read_bytes()))
    else:
        shutil.copyfile(spef, target)
    shutil.copyfile(pdk_root / "techfile/icsprout55.layermap", fixture / "config/gcd.gds.map")

    def portable(value):
        if isinstance(value, dict):
            return {key: portable(item) for key, item in value.items()}
        if isinstance(value, list):
            return [portable(item) for item in value]
        if not isinstance(value, str) or not Path(value).is_absolute():
            return value
        path = Path(value)
        if path.is_relative_to(workspace_pdk_root):
            return "./icsprout55-pdk/" + str(path.relative_to(workspace_pdk_root))
        return "./output"

    # RCX uses the repository's synthetic process fixture, independent of the workspace.
    configs = ["cts", "db", "drc", "floorplan", "route", "sta"]
    for name in configs:
        source = workspace / f"config/{name}_ecc.json"
        if name == "route" and not source.is_file():
            source = workspace / "config/routing_ecc.json"
        payload = portable(json.loads(source.read_text()))
        if name == "db":
            payload["INPUT"].update(
                def_path="", verilog_path="", sdc_path="./fixtures/gcd/config/gcd.sdc", spef=""
            )
        if name == "floorplan":
            payload["macro_placer"]["file_path"] = "macro_locations.txt"
        (fixture / f"config/{name}_ecc.json").write_text(json.dumps(payload, indent=4) + "\n")
    hashes = {
        str(path.relative_to(fixture)): hashlib.sha256(path.read_bytes()).hexdigest()
        for directory in ("input", "spef", "config")
        for path in sorted((fixture / directory).iterdir())
        if path.is_file()
    }
    (fixture / "provenance.json").write_text(
        json.dumps(
            {
                "pdk_version": version,
                "technology_lef_sha256": hashlib.sha256(
                    (pdk_root / "prtech/techLEF/N551P6M_ecos.lef").read_bytes()
                ).hexdigest(),
                "workspace": workspace.name,
                "source_outputs": inputs,
                "sha256": hashes,
                "note": (
                    "Generated from completed ECC v2 flow; GCD SDC retains the native API test's "
                    "50 MHz unconstrained-I/O contract. RCX uses the repository's synthetic process fixture."
                ),
            },
            indent=2,
        )
        + "\n"
    )


if __name__ == "__main__":
    main()

"""Synthetic process inputs and extraction checks for native API tests."""

import json
from pathlib import Path
from typing import Any


def prepare_rcx_config(manifest: dict[str, Any]) -> Path:
    """Point a temporary config at the matching ITF and signoff binary."""
    fixture = Path(__file__).resolve().parent / "fixtures" / "native"
    destination = Path(manifest["work_dir"]) / "config" / "rcx_native_fixture.json"
    destination.parent.mkdir(parents=True, exist_ok=True)
    captab = fixture / "nominal.captab"
    payload = json.loads(Path(manifest["config"]["rcx_ecc"]).read_text(encoding="utf-8"))
    payload["output"] = manifest["output_dir"]
    payload["mapping_file"] = str(fixture / "layers.map")
    payload["corners"] = [{
        "name": "TYPICAL",
        "temperature": [25],
        "process_file": str(fixture / "nominal.itf"),
        "captab_file": str(captab),
    }]
    destination.write_text(json.dumps(payload, indent=2), encoding="utf-8")
    return destination


def check_nonzero_parasitics(spef: Path) -> None:
    """Check the extracted RC values for the native RCX smoke case."""
    text = spef.read_text(encoding="utf-8")
    net_caps = [float(line.split()[-1]) for line in text.splitlines() if line.startswith("*D_NET ")]
    assert net_caps and any(value > 0 for value in net_caps), "RCX produced no nonzero net capacitance"
    section = ""
    resistance = []
    for line in text.splitlines():
        fields = line.split()
        if not fields:
            continue
        if fields[0].startswith("*"):
            section = fields[0]
        elif section == "*RES":
            resistance.append(float(fields[-1]))
    assert resistance and any(value > 0 for value in resistance), "RCX produced no nonzero resistance"

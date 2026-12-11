"""Synthetic process inputs and extraction checks for native API tests."""

import json
from pathlib import Path
from typing import Any


def _write_captab(destination: Path) -> None:
    """Write fixed synthetic samples; no design or reference data is consulted."""
    layers = ("MET1", "MET2", "MET3", "MET4", "MET5", "T4M2", "RDL")
    # gap (um), coupling (fF/um), ground contribution (fF/um).
    samples = ((-1, 0, .071), (.1, .1, .05), (1, .01, .06), (10, .001, .07))
    blocks = []
    for index, master in enumerate(layers):
        for below in ("SUBSTRATE", *layers[:index]):
            for above in (*layers[index + 1:], "-"):
                for width in (.1, 1):
                    rows = [f"P {master} {below} {above} {width:g}"]
                    for left, coupling_left, ground_left in samples:
                        for right, coupling_right, ground_right in samples:
                            values = (left, right, ground_left + ground_right, coupling_left, coupling_right)
                            rows.append(" ".join(f"{value:.12g}" for value in values))
                    blocks.append("\n".join(rows))
    destination.write_text(
        "# Synthetic P-grid coefficients for API tests, in fF/um.\n"
        "# Fixed process contexts, widths and gaps; independent of design inputs.\n"
        + "\n\n".join(blocks) + "\n",
        encoding="utf-8",
    )


def prepare_rcx_config(manifest: dict[str, Any]) -> Path:
    """Generate the synthetic P-grid and point a temporary config to it."""
    fixture = Path(__file__).resolve().parent / "fixtures" / "native"
    destination = Path(manifest["work_dir"]) / "config" / "rcx_native_fixture.json"
    destination.parent.mkdir(parents=True, exist_ok=True)
    captab = destination.parent / "rcx_nominal.captab"
    _write_captab(captab)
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

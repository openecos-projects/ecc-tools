# Antenna cross-check: iMJ vs. KLayout

Finds antenna violations that iMJ's checker misses (false negatives) or invents
(false positives) by running the **same** test cases through two independent
implementations and diffing the reports:

* **iMJ** — `AntennaChecker` driven through `ecc_bin` + Tcl.
* **Reference** — a KLayout-based checker (`reference_check.py`) built on
  KLayout's `LayoutToNetlist` netter engine (the engine KLayout's own
  `antenna_check` DRC command is built on), implementing the LEF 5.8 antenna
  ratio rules on top of the extracted connectivity.

The LEF/DEF files in `data/` are the single source of truth: the GDS that the
reference consumes is generated from them by `make_gds.py` using KLayout's own
LEF/DEF reader, so both tools see identical geometry.

## Running

```bash
# from the repository root (ecc_bin must be built first)
python3 src/operation/iMJ/test/test_antenna_cross/run_cross_check.py \
    --ecc-bin $PWD/bin/ecc_bin \
    --src $PWD/src/operation/iMJ/test/test_antenna_cross \
    --data $PWD/src/operation/iMJ/test/test_antenna_cross/data \
    --work /tmp/antenna_cross_work
```

or, when the build is configured with `BUILD_TESTING=ON` and `klayout` is on
`PATH`:

```bash
ctest --test-dir build -R '^test_imj_antenna_cross$' --output-on-failure
```

Exit code is non-zero on any difference, so the script doubles as a regression
test. Requirements: `python3`, `klayout` (>= 0.30, only its bundled
`klayout.db` module and LEF/DEF reader are used).

## What is compared

Both sides emit rows of `{net, layer, type, ratio, threshold, ...}` covering
`PAR/CAR/PSR/CSR`, `CutPAR/CutCAR` and their diffusion-qualified `Diff*`
variants. The diff keys on `(net, layer, type)` and classifies:

| kind | meaning |
|------|---------|
| `FN`    | the reference reports it, iMJ does not (iMJ missed the violation) |
| `FP`    | iMJ reports it, the reference does not |
| `VALUE` | both report it but ratio/threshold disagree |

Ratios are compared with a 1e-6 relative tolerance (both sides compute from
integer DBU areas, so equal geometry yields equal doubles); thresholds with
1e-9 absolute.

## Cases (`data/`)

| case | net | purpose |
|------|-----|---------|
| C1 | `c1_clean`      | clean net: no violation may be reported |
| C2 | `c2_par`        | M1 PAR/CAR/PSR/CSR above threshold |
| C3 | `c3_equal`      | ratio exactly at the threshold: equality is **not** a violation |
| C4 | `c4_cum`        | cumulative CAR/CSR across M1→V1→M2, cut ratios, layer-qualified gate areas |
| C5 | `c5_ruleless`   | M2/V2 declare **no antenna rules**: their area must still feed M3's cumulative ratios (the false negative this harness was built to catch, see below) |
| C6 | `c6_cut`        | cut-only violations while area ratios sit exactly at their thresholds |
| C7 | `c7_side`       | fractional side-wall (perimeter x thickness) ratios |
| C8 | `c8_pwl`        | PWL diffusion thresholds (DiffPAR at equality must not fire; plain rules are replaced) |
| C9 | `c9_minusdiff`  | `ANTENNAAREAMINUSDIFF`: pins the LEF 5.8 Appendix C semantics — subtraction inside each layer's PAR, cumulative chain truncated at every step |
| C10 | `c10_equality` | Fractional areas (0.6/0.3) exactly at the threshold — equality must not fire, and both tools' arithmetic must agree bit-for-bit |

`cases_main.def.in` carries C1–C4/C6–C8 against `tech.lef`; `cases_ruleless.def.in`
carries C5 against `tech_ruleless_m2.lef` (same layers, M2/V2 without antenna
rules); `cases_minusdiff.def.in` carries C9 against `tech_minusdiff.lef` (M1/M2
with `ANTENNAAREAMINUSDIFF 5`); `cases_equality.def.in` carries C10 against
`tech.lef` (a pin-to-pin net with no routed segments at all). The fixtures use
the repository's `*.def.in` naming (`*.def` is gitignored); `make_gds.py` hands
KLayout a `.def` copy because the reader picks the stream format by extension.

## Found and fixed: ruleless layers were invisible to cumulative ratios

Before the fix, C5 produced:

```
[ruleless] iMJ=4 reference=5 differences=1
   FN  c5_ruleless/M3/CAR: ref_ratio=5.75 ref_threshold=5.0
```

`AntennaChecker` dropped the physical area of any layer that declares no
antenna rules of its own from the cumulative numerators, so M3's CAR was
computed as (M1+M3)/gate = 2.5 instead of (M1+M2+M3)/gate = 5.75 and the
violation went unnoticed. LEF 5.8 cumulative ratios sum every metal layer
below the checked layer regardless of whether the intermediate layer carries a
rule (the foundry Calibre deck chains metal and via accumulations separately,
never conditioned on per-layer rules).

The fix (in `AntennaChecker.cpp`) lets ruleless layer events flow through the
normal accumulation path (physical union area + declared LEF partial areas,
with side-wall thickness now recorded for every routing layer) while still
emitting no violations at layers without rules. The native regression is
`testRulelessLayerAreaAccumulates` in `test_antenna_checker`; it fails on the
pre-fix code.

## ANTENNAAREAMINUSDIFF: pinned to the LEF 5.8 Appendix C semantics

LEF 5.8 Appendix C ("Process Antenna Model Example") fixes both where the
subtraction lives and how the chain clamps:

```
The CAR is equal to the sum of the PARs of all nodes ...

CAR(V2,G1) = PAR(V2,G1) + CAR(M2,G1) = -16.0 + 0 = -16.0
CAR(M3,G1) = PAR(M3,G1) + CAR(V2,G1) = -11.67 + 0 = -11.67, truncate to 0
```

So `minusDiffFactor x diff` is subtracted **inside each layer's PAR term**
(PAR terms may go negative), the running cumulative is carried forward
truncated to zero at every step, and a negative cumulative truncates to zero
before the threshold comparison. Both iMJ and the reference implement exactly
this model — an earlier attempt in this branch to move the subtraction to the
cumulative evaluation was reverted after review because the official example
settles it the other way.

Case C9 pins the semantics: M1 = 4 um2, M2 = 5 um2, diff = 1, minusDiff = 5
gives per-layer terms `-1` and `0`, so `M2 CAR = 0` and **no** cumulative
violation fires; only `V1 CutPAR` and `V1 CutCAR` (0.04) are reported — 2 vs 2
across the two tools, 0 differences.

Open question for follow-up work (see the PR): whether the CAR denominator
must be the gate area of the checked layer (iMJ's current model) or a
per-PAR gate sum when the connected gate area grows between layers. The
Appendix C examples with growing gate area (Figs. C-8/C-10, already cited by
the native tests) are the authority for settling it.

## Notes / quirks worth knowing

* KLayout's LEF/DEF reader extends wire ends by half the wire width. Every
  fixture therefore terminates wires inside a pin or via enclosure so both
  tools compute the identical union area; free wire ends would differ by
  design.
* Gate area reaches the GDS as geometry: `make_gds.py` copies the port
  rectangles of pins carrying `ANTENNAGATEAREA` onto per-layer "gate" layers
  (60/0, 61/0, 62/0) — unqualified declarations from their port layer up,
  `LAYER`-qualified ones from the annotated layer up — one copy per
  declaration, so summing the gate layers at or below a checked layer counts
  every declaration exactly once. Fixtures keep the declared value equal to
  the port rectangle area (enforced at generation time).
* `ANTENNADIFFAREA > 0` reaches the GDS as a rectangle of exactly the
  declared area on layer 65/0, so the reference can read a net's diffusion
  area the same way iMJ reads the LEF annotation.
* Net names reach the GDS as texts on layer 100/0 for net naming during
  extraction: the midpoint of the net's first routed segment, or — for nets
  without any routed geometry (pin-to-pin connections) — the centre of the
  first connected instance pin port.
* The iMJ side passes `-step_json` to `check_antenna`: the detailed
  `antenna_violations.json` is only written when a step JSON path is given.

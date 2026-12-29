# Cross-checking iMJ antenna results with KLayout

The native fixture loads the technology LEF, cell LEF and DEF into ECCDB and
runs the iMJ antenna kernel. KLayout reads the same files to produce a GDS
layout. An independent checker uses KLayout's `LayoutToNetlist` to extract
connectivity and compute the antenna ratios.

## Running the tests

With `BUILD_TESTING=ON`, the ruleless test runs on every build. The cross-check
also requires Python 3 and KLayout 0.30 or newer on PATH at configure time.

```bash
cmake --build build --target imj_antenna_fixture_test
ctest --test-dir build -R '^test_imj_antenna_(ruleless|cross)$' --output-on-failure
```

For a standalone comparison, run the driver from the repository root.

```bash
src="$PWD/src/operation/iMJ/test/test_antenna_cross"
python3 "$src/run_cross_check.py" --fixture "$PWD/bin/imj_antenna_fixture_test" \
    --src "$src" --data "$src/data" --work /tmp/antenna_cross_work
```

The driver matches violations by net, layer and type. It compares ratios with
a relative tolerance of 1e-6 and thresholds with an absolute tolerance of 1e-9.
It exits with an error on any difference. The work directory contains the
individual reports, logs and `cross_check_report.json`. In that report, `FN`
means iMJ missed a violation, `FP` means only iMJ reported it, and `VALUE`
indicates a difference in ratio or threshold.

## Fixture coverage

| DEF case | Check |
|---|---|
| `c1_clean` | A clean net passes |
| `c2_par` | M1 exceeds PAR, CAR, PSR and CSR limits |
| `c3_equal` | A ratio equal to the threshold passes |
| `c4_cum` | Cumulative ratios across M1, V1 and M2 with layer-qualified gate areas |
| `c5_ruleless` | M2 and V2 have no local rules and still contribute to cumulative ratios |
| `c6_cut` | Only cut ratios exceed the limits |
| `c7_side` | Fractional sidewall area from perimeter times thickness |
| `c8_pwl` | Diffusion thresholds replace plain thresholds |
| `c9_minusdiff` | The running cumulative numerator is clamped after each layer |
| `c10_equality` | Fractional gate and metal areas at equality on a pin-only net |

In the ruleless case, M1 contributes 4 square microns, M2 contributes 6.5 and
M3 contributes 1. With two square microns of gate area, the M3 CAR is 5.75,
above the limit of 5. The native regression checks this value independently
of KLayout.

The minus-diffusion case follows the LEF 5.8 Appendix C example. The checker
subtracts the diffusion term inside each layer's PAR and clamps the cumulative
numerator to zero after each step. The M1 and M2 contributions are -1 and 0,
so M2 CAR is zero. Only the two V1 cut violations remain.

## Geometry conventions

KLayout extends wire ends by half the wire width. The fixtures end wires inside
pins or via enclosures to keep union areas identical. The GDS generator copies
gate pin rectangles to layers 60/0 through 62/0, using the qualified layer or
the port layer for each declaration. It checks that the geometry matches the
declared gate area. Layer 65/0 represents diffusion area. Text on layer 100/0
identifies each net at the midpoint of its first routed segment or the center
of its first pin when the net has no wires.

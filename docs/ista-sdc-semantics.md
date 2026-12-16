# iSTA SDC semantics

iSTA enforces the SDC surface that ECC generates (ECC PR
[354](https://github.com/openecos-projects/ecc/pull/354)). Commands that were
once read-but-ignored now have real semantics: derates change calculated
delays, electrical limits are checked and reported, and `output_sdc` writes the
effective constraints back out. This document records what each command does
and what remains out of scope.

## Enforced commands

| Command | Semantics |
| --- | --- |
| `set_timing_derate` | OCV derates applied to calculated delays: `-early`/`-late` (exactly one), `-clock`/`-data`, `-rise`/`-fall`, `-cell_delay`/`-net_delay`/`-cell_check`, `-increment`, `-min_period`/`-min_pulse_width`, and object targets (design, cells, library cells, nets; a hierarchical cell target needs an explicit delay or check kind). Cell and net delay arcs, clock and data paths, and min/max analyses are derated separately (`TimingStateQuery::deratedDelay`). The whole command is validated before any factor changes. |
| `set_max_transition`, `set_max_capacitance` | Electrical limits stored per design, port, pin, clock or library pin (`Sdc::electricalLimits()`). Clock targets accept `-clock_path`/`-data_path`/`-rise`/`-fall`; `-force` applies to port, pin and library-pin targets. Limits are checked and reported by `ElectricalReportWriter` — the `max_transition`/`max_capacitance` violation counts ECC reads. |
| `all_delay_corners` | Returns the single default delay corner as a one-element Tcl collection, so generated `set_timing_derate ... -delay_corner [all_delay_corners]` resolves. `-delay_corner` selectors accept only that corner name; anything else is an error. |

Required arguments, numeric parsing and object resolution are checked per
command; an unknown command is still an error.

## Effective-constraint export

`output_sdc` writes the stored electrical limits (`set_max_transition`,
`set_max_capacitance`) and derates (`set_timing_derate`) back out
(`SdcWriter`), so an exported effective-constraint snapshot preserves them
rather than dropping them.

## Remaining limitation: named delay corners

iSTA evaluates one library/parasitic context with min and max analyses. Those
analyses are **not** separate delay corners: named or multiple delay corners do
not exist, `-delay_corner` accepts only the default corner, and
`all_delay_corners` returns that one name. Multi-corner analysis therefore
means the min and max analyses of the single evaluated context.

The power-analysis interpreter (iPW) has its own boundary: it accepts these
commands without applying derates or electrical limits, and its
`all_delay_corners` returns an empty collection. See
[ipw-sdc-syntax-compatibility.md](ipw-sdc-syntax-compatibility.md).

## Regression coverage

The semantics are covered by the iSTA suite: `test_ista_timing_derate`
(derate factors across arcs, paths, edges and analyses),
`test_ista_sdc_limits` and `test_ista_sparse_electrical_export` (electrical
limits and their reporting), `test_ista_sdc_output` and
`test_ista_sdc_semantics` (round-trip through `output_sdc` and the parser),
plus the `test_ista_sdc_compatibility` command-surface cases. Passing these is
evidence of the semantics above, not of a successful full harden flow.

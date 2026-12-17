# iEMIR static and windowed IR/EM inputs

iEMIR reads the loaded LEF/DEF database into its own power network, imports
instance power, builds and solves the network, and writes IR/EM reports. It does
not run iSTA or write its solved network back into the shared design database.

## Tcl interface

Load technology LEF, cell LEF and the design DEF before `init_emir`. The current
comparison driver also loads Liberty. The resistor network is extracted
internally from DEF power geometry, LEF via geometry, and the process technology
file:

```tcl
init_emir \
  -temp_directory_path ./emir_output \
  -power ./power.tsv \
  -pad_files {./design.ploc} \
  -technology_file_path ./process.tech \
  -temperature_c 25.0 \
  -em_violation_threshold_percent 100.0 \
  -thread_number 4
run_emir
destroy_emir
```

| Input | Contract |
| --- | --- |
| `-power` | Required. The dataset returned by `run_pw` or a saved [power dataset](#power-input). |
| `-pad_files` | List of pre-generated absolute PLOC files. Mutually exclusive with `-ploc_file_path` and enabled `-add_ploc_from_top_def`. |
| `-ploc_file_path` | Legacy single PLOC input. Mutually exclusive with `-pad_files` and enabled `-add_ploc_from_top_def`. |
| `-add_ploc_from_top_def` | Optional `0` or `1`, default `0`. Set to `1` to use top-level DEF P/G IO pins as sources. Mutually exclusive with either supply-file option. Connected physical pin geometry is required. |
| `-technology_file_path` | Required. Metal sheet resistance and temperature coefficients, via resistance-per-cut, and EM rules. |
| `-temperature_c` | Extraction temperature in Celsius; defaults to 25. Metal resistance uses `R(T)=R(Tnom)*(1+Coeff_RT1*dT+Coeff_RT2*dT^2)`. |
| `-em_limit_file_path` | Optional rule overrides. EM assessment needs applicable rules; missing rules are not evidence of passing EM. |
| `-em_violation_threshold_percent` | Report threshold; defaults to 100.0. |
| `-temp_directory_path` | Per-run output directory, recreated during initialization. Use a separate directory for each run. |
| `-thread_number` | OpenMP thread count. |

## Power input

Both modes use the [same dataset format](../../../docs/emir-supply-power.md#dataset-format).
The first line gives the mode (`# mode=average` or `# mode=windowed`).
The second line contains the following tab-separated names.

```text
window_index	begin_time_ns	end_time_ns	instance_name	power_pin	ground_pin	voltage_v	internal_power_w	switching_power_w	leakage_power_w
```

Each row describes one instance and power pin. Without PG metadata both
pin fields are empty. iEMIR derives current from the sum of the three power
components divided by voltage. A nonzero load with an ambiguous return
needs an explicit `supply_ground_pins` entry in Python.

The default `run_pw` mode is `average`. It produces a single interval and
iEMIR performs one static solve. Use `run_pw -mode average` in Tcl or
`ecc_py.run_pw(mode="average")` in Python to select this mode explicitly.
Without a waveform both time fields are empty. The previous power tables
must be regenerated before use.

## Synchronized window analysis

Load the design, Liberty, SDC and VCD first. Keep inputs outside the iEMIR
output directory. This Tcl example selects top-level DEF supply pins.

```tcl
init_pw -temp_directory_path ./pw -thread_number 4
set power [run_pw -mode windowed -window_ns 10]
destroy_pw
init_emir -power $power -temp_directory_path ./emir \
  -technology_file_path ./process.tech -add_ploc_from_top_def 1
run_emir
destroy_emir
```

Python accepts the returned `PowerDataset` directly. Its `path` attribute
can also be saved for a later run.

```python
ecc_py.init_pw(config_dict={"-temp_directory_path": "./pw", "-thread_number": "4"})
power = ecc_py.run_pw(mode="windowed", window_ns=10.0)
ecc_py.destroy_pw()
ecc_py.init_emir(
    power=power,
    temp_directory_path="./emir",
    technology_file_path="./process.tech",
    add_ploc_from_top_def=True,
)
ecc_py.run_emir()
ecc_py.destroy_emir()
```

Use a positive window length spanning a whole number of VCD ticks. Each
complete window supplies simultaneous average currents. The final partial
interval is skipped. iEMIR reuses the prepared resistive network across
windows, including idle intervals. Independent rail peaks in `power_peaks.tsv`
are [statistics only](../../../docs/emir-supply-power.md#reading-the-peaks).

| Output | Interpretation |
| --- | --- |
| `emir_reporter/ir_windows.tsv` | One row per window and net. `load_current_a` is the magnitude of injected current. `max_drop_v` is the largest absolute deviation from that net's ideal voltage, including ground bounce. |
| `ir_analyzer/windows/<index>/` | Solver diagnostics and supply coverage for that window. |
| `emir_reporter/ir.rpt`, `em.rpt`, maps and top-level diagnostics | One snapshot at the largest `max_drop_v` across selected nets. Equal maxima keep the earliest window. EM describes the IR-selected interval only. |

The result measures resistive drop at the window resolution. It cannot
resolve shorter current pulses, capacitive discharge or inductive effects.
EM limits evaluated at this snapshot cannot establish time-averaged or RMS
EM over the trace.

## Supply file inputs

Engineers provide technology/cell LEF, routed DEF, process resistance data,
instance power, and absolute supply locations in pre-generated PLOC files:

```tcl
tech_lef_init -path ./tech.lef
lef_init -path ./pads.lef
def_init -path ./design.def
init_emir -temp_directory_path ./emir_output \
  -power ./power.tsv \
  -technology_file_path ./process.tech \
  -pad_files {./power.ploc ./ground.ploc}
run_emir
destroy_emir
```

`-pad_files` is a Tcl list of absolute-coordinate PLOC files (use `[list $path1
$path2]` for paths stored in variables). It is mutually exclusive with the
single-file `-ploc_file_path` option. Keep inputs outside
`-temp_directory_path`, which is recreated during initialization.
PLOC files may contain blank lines, `#` comments and standalone `*PLOC` markers.
Source names must be unique across the entire input list.

The `.pad`/`.pcell` definition parser, automatic coordinate conversion and
`generate_ploc` command have been removed. Convert local pad/master definitions
in an external tool before analysis. iEMIR rejects `.pad`, `.pcell`, `*PAD` and
`*PCELL` inputs; it no longer writes `resolved_sources.ploc` or a generation
provenance CSV.

For block analysis using top-level DEF P/G IO pins, explicitly select them
instead of passing supply files:

```tcl
init_emir -temp_directory_path ./emir_output \
  -power ./power.tsv \
  -technology_file_path ./process.tech \
  -add_ploc_from_top_def 1
run_emir
destroy_emir
```

Python uses `add_ploc_from_top_def=True`. The default is off in both interfaces.
Existing scripts that relied on automatic DEF IO sources must add this option.
Without supply files or explicit DEF enablement, initialization fails before
clearing its output directory. File-selected runs do not acquire additional
ideal sources from DEF IO pins. Enabling DEF sources still requires connected
P/G IO pin shapes; it never makes arbitrary grid nodes ideal sources.

Python accepts the same absolute PLOC list after loading the physical database:

```python
ecc_py.init_emir(temp_directory_path="./emir_output",
                 power="./power.tsv",
                 technology_file_path="./process.tech",
                 pad_files=["./power.ploc", "./ground.ploc"])
ecc_py.run_emir()
ecc_py.destroy_emir()
```

The supported electrical model is an ideal DC source. Per-source voltage,
R/L/C fields and package-subcircuit sections are rejected.

### Exploratory runs with missing PG contacts

Python `init_emir(..., allow_unmapped_pg_pins=True)` permits a nonzero-current
PG pin without a graph contact to be reported and omitted on that graph. The
default is `False` (fatal). This option does not repair connectivity or move
current to another pin, and does not relax missing DEF PG connections, input
power conservation, voltage consistency, source validation or solver checks.

`emir_reporter/supply_coverage.tsv` lists each explicit supply's power/ground
contact status and current; `supply_coverage.rpt` totals the power with either
contact absent and the omitted power-side/ground-side currents separately.
These totals cover explicit per-supply records, not legacy single-supply rows.
A valid contact still receives its current even if the other side is absent.
IR/EM report headers flag this mode as exploratory: successful execution is
not full-chip EMIR signoff. The analysis copies remain in `ir_analyzer/`.

## Supply contact input and validation

PLOC coordinates are absolute design coordinates in microns. The recommended
five-column input names the PG net explicitly:

```text
# name x_um y_um routing_layer net
bump17 10.0 9.8 MET1 VDD_A
bump18 10.0 11.2 MET1 VSS
```

An explicitly typed record can instead use `POWER` or `GROUND` in column five
and `net=NAME` in column six, for example `bump17 10.0 9.8 MET1 POWER net=VDD_A`.
Explicit net fields are independent of the source name. The net must exist in
the loaded PG design, and any stated type must agree with its design type.

Existing five-column `POWER`/`GROUND` records remain supported. Names of the
form `<net>_POWER_<id>` or `<net>_GROUND_<id>` retain their legacy net binding
when using `-ploc_file_path`. With `-pad_files`, source names are opaque and
never used to infer a voltage domain.
Otherwise, a type-only record is accepted only if exactly one design PG net
has that type. Multiple candidates require an explicit net, even if one net
appears geometrically closer. Every configured source is validated before
selecting nets to build, so unknown names cannot be silently skipped.

Source names must be unique. Coordinates must be finite and fit signed 32-bit
design units after rounding. Unsupported extra fields, including RLC values,
are rejected: this input currently models ideal supply contacts.

The existing graph contact rules are retained: a source must contact its net
on the specified layer, and a point contact must not turn nearby segment ends
into additional ideal sources. Connectivity is checked before solving.
Unselected PG nets retain the existing explicit-source selection behavior.

`graph_builder/source_connections.csv` records each accepted configured-source
contact: source name, net, layer, requested DBU coordinates, graph node ID,
attached DBU coordinates, displacement in DBU, contact kind (`wire`, `via_bottom`
or `via_top`) and the zero-based geometry index within that net's wire/via list.
Multiple rows may share a graph node when wires meet there; these rows do not
create extra electrical sources. The file is replaced on every build. A failed
build can leave partial diagnostic rows; only a successful build confirms all
configured contacts connected. Explicitly enabled DEF PG IO sources are outside
this PLOC audit; `ir_analyzer/solver_diagnostics.csv` reports their source count.

These checks implement the input contract and circuit boundary requirements
using the project's existing geometry operations. Contact validation tests use
synthetic circuits with hand-checked coordinates and resistances.

## Module boundary

The public interface imports DEF SPECIALNET geometry. Graph construction splits
wires at crossings, vias, sources, and pin contacts, then calculates each wire
as `Rsheet(T) * length / width` and each via as `Rpercut / cut_count`. The solve
path uses the internally extracted resistance network.

`-power` supplies the instance loads and `-technology_file_path` supplies
the resistance data. Grid extraction uses the loaded design directly and
requires no power SPEF.

## Reusable IR solver

The default `-ir_solver auto` uses recursive geometric separator ordering and
sparse LDLT. Subnet interiors precede interface nodes, so elimination performs
the corresponding Schur-complement reduction without building dense inverse or
port matrices. Small subnets and unsuitable geometry use AMD ordering. This is
an adaptation of 解敏, *嵌套式层次化 P/G 网 IR-drop 分析方法的研究*, physical
pp. 39–41 (printed pp. 33–35), not a reproduction of every thesis algorithm.
The source and original page images are indexed in `../skill-books/` relative to
the repository root.

| Option | Default | Behavior |
| --- | --- | --- |
| `-ir_solver` | `auto` | `auto` currently selects `hierarchical`; `hierarchical` forces separator/LDLT, `iccg` selects incomplete-Cholesky CG, `sparse_lu` selects the reference solver. |
| `-ir_solver_tolerance` | `1e-10` | Relative true-residual tolerance; positive and at most `1e-8`, leaving margin for the existing IR/current-balance validation. |
| `-ir_solver_max_iterations` | `2000` | Positive ICCG iteration limit. Failure or inaccurate convergence falls back to hierarchical LDLT. |

ICCG follows the preconditioning approach discussed on thesis physical p. 51
(printed p. 45). It is explicit because local mesh measurements favored LDLT;
node count alone did not reliably predict a faster iterative solve. ICCG uses
the previous solution as an initial guess. Its operator receives a sufficient
grounded-conductance check; general SPD operators or uncertain rounding require
an LDLT positive-pivot check first, which can add preparation time and memory.
Fallback remains active for subsequent
right-hand sides until the operator or options change.

All backends solve `G * delta_v = I`, then recover
`V = V_source + delta_v`. This assumes the graph's existing common ideal-source
voltage contract and preserves source-node local loads. Diagnostics now measure
residual against load current, avoiding nominal supply terms that hide small
load errors. Original CSV columns remain in order; appended columns report the
backend, prepare/solve times, iterations, reuse, fallback, partition depth/count
and cumulative symbolic/numeric preparation and solve counts. Times exclude
network construction and matrix stamping.

`IRLinearSolver` owns its sparse matrix and separates `prepare(A, points, options)`
from `solve(rhs, optional_guess)`. The operator must be a fully stored, symmetric
positive-definite matrix. Nonfinite/asymmetric input and detected factorization
or residual failures are rejected. Acceptance uses the true residual:
`||A*x-b||_2 <= absolute_tolerance + relative_tolerance * ||b||_2`, with default
absolute tolerance `1e-14 A` for the static conductance equation.

An unchanged matrix reuses factors; changed values with the same pattern reuse
symbolic analysis. Changed pattern, geometry or options rebuild preparation.
Each net retains its solver across `run_emir` calls; `init_emir` and `destroy_emir`
clear the cache, and removed nets are pruned. Static analysis still stamps and
checks the matrix on each call. Window analysis prepares the operator once
per net at the first window and calls `solve` for each new current vector.
One solver instance must not be called
concurrently; independent instances have separate state.

For later backward-Euler RC analysis, a caller can prepare `A = G + C/dt` and
supply `I(t) + (C/dt)*V_previous`, with consistent boundary/offset terms. Fixed
`dt` and components permit factor reuse; changing `dt` requires preparation
again. A numerical test exercises this effective-operator interface. Windowed
IR currently uses only the resistive operator and has no inter-window storage
of charge. General RLC/MNA operators can be indefinite or
nonsymmetric and are outside this SPD solver's contract.

Build and verify using the normal project configuration:

```sh
cmake --build build --target iemir_ir_solver_test iemir_ir_em_test iemir_ir_solver_benchmark
ctest --test-dir build -R '^iemir_ir_(solver|em)_test$' --output-on-failure
bin/iemir_ir_solver_benchmark 100 10
bin/iemir_ir_solver_benchmark 200 10
```

The benchmark compares a fresh SparseLU factorization for every RHS with each
prepared backend, including a reusable SparseLU control. It checks voltages and
residuals, and reports setup separately from solve time. These are solver-only
measurements; they do not predict full-flow or dynamic-analysis speedup.
Recorded local results and limitations: [validation report](../../../docs/ir-acceleration-validation.md).

## Static EM evaluation and diagnostics

EM uses solved DC branch currents (`abs(V1-V2)/R`) and scalar wire/via rules.
When a via has a physical cut-layer name, that layer selects its EM rule; a
missing layer rule is reported as `NO_RULE`. Via-master name fallback is used
only when cut-layer metadata is unavailable. For `PowerNet` API inputs marked
with `has_explicit_parasitics`, supplied via resistance is preserved; internally
extracted vias use technology resistance per cut divided by the cut count.
Finite positive resistance and current limits are accepted even below `1e-6`;
invalid node references, electrical values, geometry and limits have distinct
error statuses. A via requires a positive cut count. Nonphysical connectors
are excluded from EM coverage. The violation comparison is strictly greater
than `-em_violation_threshold_percent`; equality is not a violation.

Missing rules and invalid evaluations display `N/A` in EM and resistance-network
reports. They must not be interpreted as passing EM. `emir_reporter/` also contains:

- `em_evaluation.csv`: per-edge status, PASS/FAIL/NOT_EVALUATED/ERROR, rule name,
  exact/normalized/alias/fallback match, resistance, signed voltage difference,
  current, valid limit/percentage, effective wire width and cut count.
- `em_summary.csv`: applicable/evaluated/no-rule/invalid/excluded counts,
  violations and evaluated/applicable coverage (N/A for an empty denominator).

Rule names are resolved once per unique wire-layer, cut-layer or legacy via name on each analysis;
repeated analyses rebuild bindings so rule replacement is reflected. The three
text EM outputs share one constructed row list. Logs expose rule-resolution,
edge-evaluation, report-build and report-write/sort times; no full-flow speedup
is assumed without a design benchmark.

This remains static AVG analysis: it does not infer RMS/PEAK from average power,
apply guessed temperature/lifetime factors, or establish individual-cut safety
from an aggregate via capacity.

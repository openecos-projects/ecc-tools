# iEMIR

Static and synchronized windowed IR-drop and electromigration (EM) analysis for power/ground (PG) networks.

## Architecture

- **`iemir_data_manager`** (`source/power/`): standalone `PowerDataset` (`power.tsv` / `power.tsv.gz`) indexer and sequential window stream reader (also reused by iPW tests).
- **`iemir_core`** (`source/input/`, `source/grid/`, `source/analysis/`): IDB-free domain types (`Design`, `Technology`, `PowerGrid`), grid construction, unified supply/generic current loading, reusable hierarchical LDLT / ICCG solver (`IRLinearSolver`), synchronized window evaluation, and EM evaluation.
- **`iemir_interface`** (`interface/`, `source/input/IdbAdapter.*`, `source/report/`): owning `iemir::Session` lifecycle, IDB extraction, canonical text/tabular reports, native `.gdisplay` binary publication, and diagnostics.

## Inputs and Commands

| Input | Contract |
| --- | --- |
| `-instance_power_file_path` | Required. TSV with the seven columns below; `#` comment lines are ignored. |
| `-pad_files` | List of pre-generated absolute PLOC files. Mutually exclusive with `-ploc_file_path` and enabled `-add_ploc_from_top_def`. |
| `-ploc_file_path` | Legacy single PLOC input. Mutually exclusive with `-pad_files` and enabled `-add_ploc_from_top_def`. |
| `-add_ploc_from_top_def` | Optional `0` or `1`, default `0`. Set to `1` to use top-level DEF P/G IO pins as sources. Mutually exclusive with either supply-file option. Connected physical pin geometry is required. |
| `-technology_file_path` | Required. Metal sheet resistance and temperature coefficients, via resistance-per-cut, and EM rules. |
| `-temperature_c` | Extraction temperature in Celsius; defaults to 25. Metal resistance uses `R(T)=R(Tnom)*(1+Coeff_RT1*dT+Coeff_RT2*dT^2)`. |
| `-em_limit_file_path` | Optional rule overrides. EM assessment needs applicable rules; missing rules are not evidence of passing EM. |
| `-em_violation_threshold_percent` | Report threshold; defaults to 100.0. |
| `-temp_directory_path` | Per-run output directory, recreated during initialization. Use a separate directory for each run. |
| `-thread_number` | OpenMP thread count. |

The `# iEMIR_INSTANCE_POWER_V1` line emitted by iPW is an optional comment,
not a required format marker (V2 marks averaged per-supply export and V3 marks
peak-window per-supply export; all are ignored). Blank lines and lines whose
first non-whitespace character is `#` are ignored. The seven-column TSV header
is required:

```text
instance_name	voltage_v	internal_power_w	switching_power_w	leakage_power_w	total_power_w	average_current_a
```

Fields use volts, watts and amperes. The reader checks component sums and
`voltage_v * average_current_a == total_power_w` within its numerical tolerance;
instance names are mapped to DEF instances. The file is a producer-independent
instance-power table; iPW writes this format as `instance_power.tsv`.

Reference `.ir.full` and `.em.worst` files belong to the external comparison step;
iEMIR does not read them to solve voltages or currents. Its own reports are
written under `emir_reporter/`, with solver diagnostics under `ir_analyzer/`.

## Supply file inputs

Engineers provide technology/cell LEF, routed DEF, process resistance data,
instance power, and absolute supply locations in pre-generated PLOC files:

```tcl
tech_lef_init -path ./tech.lef
lef_init -path ./pads.lef
def_init -path ./design.def
init_emir -temp_directory_path ./emir_output \
  -instance_power_file_path ./instance_power.tsv \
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
  -instance_power_file_path ./instance_power.tsv \
  -technology_file_path ./process.tech \
  -add_ploc_from_top_def 1
run_emir
destroy_emir
```

`-add_ploc_from_top_def` is a Tcl list of absolute-coordinate PLOC files (use `[list $path1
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

Python uses `add_ploc_from_top_def=True`. The default is off in both interfaces.
Existing scripts that relied on automatic DEF IO sources must add this option.
Without supply files or explicit DEF enablement, initialization fails before
clearing its output directory. File-selected runs do not acquire additional
ideal sources from DEF IO pins. Enabling DEF sources still requires connected
P/G IO pin shapes; it never makes arbitrary grid nodes ideal sources.

### Python (`ecc_py`)
>>> power = ecc_py.run_pw(mode="windowed", window_ns=10.0)
>>> ecc_py.destroy_pw()
>>>
>>> ecc_py.init_emir(
>>>     power=power,
>>>     temp_directory_path="./emir",
>>>     technology_file_path="./ICsprout55_Cbest.tech",
>>>     ploc_files=["./power.ploc"],
>>>     supply_ground_nets={"VDD": "VSS"},
>>>     allow_unmapped_pg_pins=False,
>>>     thread_number=8,
>>> )
>>> ecc_py.run_emir()
>>> ecc_py.destroy_emir()

### Tcl (`ecc_bin`)

```tcl
set power [run_pw -mode windowed -window_ns 10]
destroy_pw

init_emir \
    -power $power \
    -temp_directory_path ./emir \
    -technology_file_path ./ICsprout55_Cbest.tech \
    -ploc_files [list ./power.ploc] \
    -thread_number 8
run_emir
destroy_emir
```

### Key Options

| Option | Description |
|---|---|
| `-power` / `power` | Required `PowerDataset` TSV or `.tsv.gz` from iPW (`# mode=average` or `# mode=windowed`). |
| `-technology_file_path` / `technology_file_path` | Required `.tech` file providing metal/via resistance and EM rules. Layer matching is exact (case-sensitive); no implicit PDK aliases. |
| `-ploc_files` / `ploc_files` | Required list of one or more absolute PLOC files using strict 5-column records: `name x_um y_um layer net` (plus `#` comments and optional `*PLOC` header). |
| `supply_ground_nets` | Optional DEF power-net to ground-net return map (`{"VDD": "VSS", "VDDIO": "VSSIO"}` in Python; `POWER=GROUND` pairs in Tcl) for cells whose Liberty omits return-ground metadata. |
| `-allow_unmapped_pg_pins` / `allow_unmapped_pg_pins` | Exploratory mode allowing unmapped PG pins (omitted without reassigning current). |
| `-temperature_c` / `temperature_c` | Analysis temperature in °C (default `25.0`). |
| `-em_violation_threshold_percent` | EM violation threshold in percent (default `100.0`). |
| `-ir_solver` | `hierarchical` (default) or `iccg` (with automatic direct fallback). |
| `-ir_solver_tolerance` | Relative residual tolerance (`<= 1e-8`, default `1e-10`). |
| `-ir_solver_max_iterations` | ICCG iteration cap (default `2000`). |
| `-thread_number` / `thread_number` | OpenMP thread count (restored on exit). |

## Outputs

```text
<temp_directory_path>/
├── emir.log
├── emir_reporter/
│   ├── ir.rpt                  # Worst IR nodes (top 1,000 per net)
│   ├── em.rpt                  # Worst EM edges (top 1,000 globally)
│   ├── em_summary.csv          # Complete EM applicability, coverage, and violation counts
│   ├── supply_coverage.rpt     # Explicit supply power coverage summary
│   ├── ir_windows.tsv          # Synchronized per-window summary (windowed mode only)
│   ├── ir-*.gdisplay           # Native binary IR spatial grids & raw node records
│   └── em-*.gdisplay           # Native binary EM edge records
└── diagnostics/
    ├── source_connections.csv  # Accepted PLOC-to-grid contact audit
    ├── solver_diagnostics.csv  # Per-window, per-net residual/reuse diagnostics
    └── supply_gaps.tsv         # Sparse incomplete supply contacts (emitted only when gaps exist)
```
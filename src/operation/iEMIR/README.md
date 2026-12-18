# iEMIR

Static and synchronized windowed IR-drop and electromigration (EM) analysis for power/ground (PG) networks.

## Architecture

- **`iemir_data_manager`** (`source/power/`): standalone `PowerDataset` (`power.tsv` / `power.tsv.gz`) indexer and sequential window stream reader (also reused by iPW tests).
- **`iemir_core`** (`source/input/`, `source/grid/`, `source/analysis/`): IDB-free domain types (`Design`, `Technology`, `PowerGrid`), grid construction, unified supply/generic current loading, reusable hierarchical LDLT / ICCG solver (`IRLinearSolver`), synchronized window evaluation, and EM evaluation.
- **`iemir_interface`** (`interface/`, `source/report/`) owns the `iemir::Session` lifecycle, canonical text/tabular reports, native `.gdisplay` binary publication, and diagnostics.

## Inputs and Commands

### ECCDB Python

Run the analysis on the open routed ECCDB database with an existing iPW dataset.
The session owns a read-only projection of the power network for the duration of the call.

```python
database.run_emir(options={
    "power": "./pw/power_reporter/power.tsv",
    "temp_directory_path": "./emir",
    "technology_file_path": "./ICsprout55_Cbest.tech",
    "ploc_files": ["./power.ploc"],
    "supply_ground_pins": {"VDD": "VSS"},
    "allow_unmapped_pg_pins": False,
    "thread_number": 8,
})
```

### Key Options

| Option | Description |
| --- | --- |
| `-power` / `power` | Required `PowerDataset` TSV or `.tsv.gz` from iPW (`# mode=average` or `# mode=windowed`). |
| `-technology_file_path` / `technology_file_path` | Required `.tech` file providing metal/via resistance and EM rules. Layer matching is exact (ASCII case-insensitive); no implicit PDK aliases. |
| `-ploc_files` / `ploc_files` | One or more absolute PLOC files using strict 5-column records: `name x_um y_um layer net` (plus `#` comments and optional `*PLOC` header). Mutually exclusive with `add_ploc_from_top_def`. |
| `-add_ploc_from_top_def` / `add_ploc_from_top_def` | Explicit opt-in (`1` / `True`) to use top-level DEF IO PG pins as ideal sources. Mutually exclusive with `ploc_files`. |
| `-supply_ground_pins` / `supply_ground_pins` | Optional power-pin to ground-pin return map for cells missing Liberty return-ground metadata. |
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

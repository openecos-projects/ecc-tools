# iRCX Pattern Capacitance Library Builder (`IRCX_CAP_TABLE_V2`)

This directory contains the standalone C++ FDM2D field-solver tools and single-command driver for generating a unified single-file `IRCX_CAP_TABLE_V2` pattern capacitance library directly from an ITF process file.

The resulting `.captab` file bundles all 5 model components into one file (base pattern table + `SECTION FINITE` + `SECTION GRID` + `SECTION XLAYER` + `SECTION RETENTION`) and is consumed directly by `iRCX`'s 2.5D pattern capacitance engine via `cap_table_file`.

## Build

For production library generation, configure CMake with `-DCMAKE_BUILD_TYPE=Release` before building:

```bash
cmake --build build --target ircx_pattern_lib_tools -j
```

This builds the 6 helper executables:
- `ircx_process_dump`
- `ircx_pattern_grid_solver`
- `ircx_pattern_base_solver`
- `ircx_pattern_finite_solver`
- `ircx_xlayer_retention_solver`
- `ircx_pack_captab`

## Usage

```bash
python3 src/operation/iRCX/tools/pattern_lib_builder/build_captab_v2.py \
  --itf /path/to/process.itf \
  --map /path/to/layer_map.txt \
  --widths /path/to/widths.txt \
  --out /path/to/output.captab \
  --threads 32
```

### Key Options

| Option | Default | Description |
| --- | --- | --- |
| `--itf` | *(required)* | Input ITF process technology file |
| `--out` | *(required)* | Output unified `IRCX_CAP_TABLE_V2` `.captab` file |
| `--map` | *(optional)* | `<design_layer> <process_layer>` mapping file for `SECTION XLAYER` |
| `--widths` | *(optional)* | `<process_layer> <drawn_width_um>` nominal widths; defaults to ITF `wmin` |
| `--window` | `8.0` | Lateral sampling window in µm (use e.g. `10.0` for `>=110nm` nodes) |
| `--samples-per-family` | `192` | Pattern samples per `(master, lower, upper, nl, nr)` family |
| `--max-rank` | `1` | Maximum lateral neighbor rank per side (`0..3`) |
| `--threads` | `min(nproc, 32)` | OpenMP threads for the FDM2D solvers |
| `--etch` / `--no-etch` | `--etch` | Enable/disable ITF scalar and VWS capacitive etch modeling |
| `--work-dir` | *(temp dir)* | Keep intermediate sub-tables and `.quality.json` reports |
| `--bin-dir` | *(auto)* | Directory containing the compiled `ircx_*` builder binaries |

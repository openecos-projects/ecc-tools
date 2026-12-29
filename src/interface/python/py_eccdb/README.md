# `ecc_py.eccdb`

The Python extension exposes one native `eccdb::Database` and runs
EccDB operation adapters against that same in-memory design.

```python
import ecc_py

db = ecc_py.eccdb.open_lef_def(
    ["tech.lef", "cells.lef"],
    "placed.def",
)

# Every stage borrows db.context() only for the call.  The resulting edits are
# committed to the same db and can be consumed by the following stage.
ecc_py.eccdb.run_fp(db, "floorplan.json")
ecc_py.eccdb.run_cts(
    db,
    "cts.json",
    {"liberty_files": ["cells.lib"], "sdc_file": "constraints.sdc"},
)
ecc_py.eccdb.run_rt(db, "rt.json", {"thread_number": 32})
ecc_py.eccdb.run_drc(db, "drc.json")

print(db.info_json())
db.write_def("routed.def")
db.write_binary("chip.edb")
```

The v3 writer stores the authoritative design and attached reports.
ChipViewer computes display projections from the design.

`db.library.pin_geometry(term_id)` and `db.library.obs_geometry(master_id)`
return layer-tagged rectangle and polygon coordinates. The term and master
remain the identifiers for these queries. Individual outline rows have no
separate geometry ID.

`db.model().describe("bpin", pin_id).source_geometry` returns a detached dictionary
with `rectangles`, `polygons`, and `vias` in the BlockPin's source order. Each
entry includes its layer or via reference and source attributes; coordinates
remain local to the pin. The descriptor's `bounds` includes pin placement.
These values have no separate shape IDs, so listing `"shape"` children of a
`"bpin"` returns an empty page. `source_geometry` is `None` on list records and
other object kinds; describe a pin to obtain its geometry snapshot.

SPECIALNET `"shape"` references pair `id` with their Net's `owner` ID. Pass
both to `db.model().describe("shape", ref.id, owner=ref.owner)`. The serial
stays stable when earlier records are removed and is not reused after clear.
Wire shape references keep their existing handles and have `owner=None`.
Listing shapes under a Net returns its SPECIALNET source records.

`supports_lef_def()` reports whether this build includes the native LEF/DEF
reader before a script attempts text import. `Database.info()` returns the
same compact diagnostic summary as a Python dictionary; `info_json()` returns
the raw JSON payload for Tcl/Python log parity.

`run_tool(db, tool, config=None, options=None)` is the generic entry point.
Supported tools are reported by `supported_tools()`.  `options` must be a
regular JSON-compatible Python dictionary; paths inside it are strings.
`run_fp`, `run_ifp`, `run_cts`, `run_rt`, `run_drc`, `run_sta`, `run_pw`,
`run_emir`, `run_mj`, and `run_lvs` are convenience aliases. Native RCX is deliberately
outside this boundary; pass an external SPEF to STA or power analysis instead.

LVS compares the physical database with an **independent, post-synthesis
Verilog reference**:

```python
ecc_py.eccdb.run_lvs(db, options={
    "reference_verilog": "reference.v",
    "top_module": "top",  # optional; otherwise infer the Verilog top
    "temp_directory_path": "out/lvs",
    "thread_number": 8,
})
# Reports: out/lvs/lvs_reporter/ilvs.rpt and ilvs.json
# Equivalent: db.run_tool("lvs", options={...})
```

The physical database can come from LEF/DEF or an EccDB binary snapshot.
The reference is imported into a separate temporary DesignStore sharing the
already-loaded technology and library. It never replaces the physical design
or obtains its connections from that design. Unknown masters, invalid Verilog,
and a reference top differing from the physical design raise an exception.
As with the legacy LVS API, returning normally means that checking completed;
read the report to determine whether LVS passed. A detected discrepancy does
not itself raise an exception. The tool recreates its temporary directory;
use a dedicated output directory, keeping input files elsewhere.

The reference importer supports structural Verilog with LEF-resolved cell
masters; Liberty/behavioral RTL is not a substitute for the mapped netlist.
No reference import or physical wrapping falls back to iDB. Legacy top-level
`lvs_verilog_init`, `init_lvs`, `run_lvs`, and `destroy_lvs` remain separate.

iMJ selects its operation through options and writes edits to the same database:

```python
ecc_py.eccdb.run_mj(db, options={
    "operation": "antenna",
    "temp_directory_path": "out/mj-antenna",
    "antenna_report_file": "out/antenna.report",
})
ecc_py.eccdb.run_mj(db, options={
    "operation": "filler",
    "filler": "FILL2 FILL1",
    "temp_directory_path": "out/mj-filler",
})
ecc_py.eccdb.run_mj(db, options={
    "operation": "metal",
    "min_fill_layer": "M1",
    "max_fill_layer": "M1",
    "temp_directory_path": "out/mj-metal",
})
db.write_def("out/edited.def")
```

The MJ temporary directory is recreated by the tool. Give each stage its own
output directory. PW returns the path of the published power dataset. It
defaults to `mode="average"`. For windowed analysis, pass `mode="windowed"`,
a positive `window_ns` and a `vcd_file`. The legacy `peak=True` option uses the
shortest positive SDC clock period if no window duration is supplied.

Binary v3 supports a single bundle or separate technology, library, and design
archives. The three-file format requires matching Tech, Library, and Design schema revisions. Liberty, SDC, and SPEF files are explicit tool
inputs.

Use `load_mask="native_design"` for a mutable design session with Tech, Library,
and analysis packs. This mode skips archived Render and Overview chunks. Use
`load_mask="global_only"` with `info()` for a bundle's name, units, and counts.

ECC owns stage publication. It passes the staged design directly to
`chip-viewer-native --eccdb <bundle> --write-thumbnail <png>` when a preview
is requested and a viewer is available. The database only writes the bundle.

Use the same database for tooling, inspection, placement, and geometry:

```python
from ecc_py import eccdb

db = eccdb.Database.open_binary("chip.edb")
instance_ids = db.query_instances_in_rect(eccdb.Rect(0, 0, 100000, 100000))
routing_counts = db.routing.compact_wire_counts()

placement = db.export_placement_arrays()
with db.transaction():
    db.apply_placement_arrays(placement["instance_ids"], placement["x"] + 20, placement["y"])
```

Placement columns are read-only snapshots. NumPy and Arrow share the same
buffers when exported from one `PlacementArrays` object. NumPy provides the
DLPack protocol for consumers that support read-only DLPack 1.0 exports.
Transactions restore the design on exception. View objects resolve the current
database state on each call.

### Buffer edits

Create a placement session with `{"liberty_paths": ["cells.lib"]}` for buffer
insertion or removal. Its timing table pairs each `flat_libcell_names` entry
with `buffer_master_pins`, either an input/output tuple or `None`. Both edits
accept an optional pair of `buffer_input_pin_name` and `buffer_output_pin_name`.
The compact insert format also accepts `input_pin` and `output_pin`.
`remove_buffer_actions` accepts instance names or action dictionaries.

Use `db.validate_buffer_insert(action, instance_name, input_net, output_net,
liberty_files=["cells.lib"])` to check a proposed net split without editing
the design. The same method on a placement session reuses its Liberty inputs.
The result contains `ok`, `code` and `reason`. The ECO action specifies
`action_kind="buffer_insert"`, `net_name`, `driver_pin_name`,
`downstream_pin_names`, `buffer_master_name`, `candidate_location_x_dbu` and
`candidate_location_y_dbu`.

`db.net_pin_names(net)` returns instance and pin pairs with an empty instance
for ports. Use `formatted=True` for the ECO wrapper's `inst/pin` and `PIN/port`
strings. `connect_pin_to_net` moves an endpoint and accepts either an empty
instance or `PIN` for ports. The create and delete methods for instances and
nets return booleans. `create_inst` defaults to an unplaced instance.

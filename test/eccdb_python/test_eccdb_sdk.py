# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

import ctypes
import gc
import gzip
import importlib
import json
import math
import os
import struct
from pathlib import Path

import numpy as np
import pytest
from ecc_py import eccdb

FIXTURE = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
GCD_FIXTURE = Path(__file__).resolve().parents[1] / "fixtures" / "gcd" / "v2"
PLACEMENT_DTYPES = {
    "instance_ids": "uint64",
    "x": "int32",
    "y": "int32",
    "width": "int32",
    "height": "int32",
    "orient": "uint8",
    "status": "uint8",
}


@pytest.fixture
def lefs():
    return [FIXTURE / "tech.lef", FIXTURE / "cells.lef"]


@pytest.fixture
def db(lefs, tmp_path):
    definition = tmp_path / "placed.def"
    source = (FIXTURE / "design.def").read_text()
    source = source.replace(
        "COMPONENTS 2", "ROW CORE_0 CORE 0 0 N DO 4 BY 1 STEP 1000 0 ;\nCOMPONENTS 2"
    )
    definition.write_text(
        source.replace(
            "END DESIGN",
            """REGIONS 1 ;
- place_here ( 0 0 ) ( 1000 1000 ) + TYPE FENCE ;
END REGIONS
BLOCKAGES 1 ;
- PLACEMENT + SOFT RECT ( 0 0 ) ( 100 100 ) ;
END BLOCKAGES
END DESIGN""",
        )
    )
    return eccdb.Database.open_lef_def(lefs, definition)


def xy(point):
    return point.x, point.y


def rect(value):
    return value.ll_x, value.ll_y, value.ur_x, value.ur_y


def test_eval_map_reports_overflow_and_utilization(tmp_path):
    tech = tmp_path / "tech.lef"
    tech.write_text(
        (FIXTURE / "tech.lef")
        .read_text()
        .replace(
            "END LIBRARY",
            """
LAYER V1
  TYPE CUT ;
  SPACING 0.100 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
END M2
VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.050 -0.050 0.050 0.050 ;
  LAYER V1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M2 ;
    RECT -0.050 -0.050 0.050 0.050 ;
END V12
END LIBRARY
""",
        )
    )
    definition = tmp_path / "placed.def"
    source = (FIXTURE / "design.def").read_text()
    source = source.replace("+ FIXED ( 0 0 )", "+ FIXED ( 400 0 )").replace(
        "+ FIXED ( 3900 0 )", "+ FIXED ( 3500 0 )"
    )
    definition.write_text(
        source.replace(
            "COMPONENTS 2",
            """
ROW ROW0 CORE 0 0 N DO 4 BY 1 STEP 1000 0 ;
TRACKS Y 100 DO 5 STEP 200 LAYER M1 ;
TRACKS X 100 DO 20 STEP 200 LAYER M2 ;
COMPONENTS 2
""".rstrip(),
        )
    )
    db = eccdb.Database.open_lef_def([tech, FIXTURE / "cells.lef"], definition)
    destination = tmp_path / "placement.map.json"
    result = db.eval_map(json_path=destination, work_dir=tmp_path)
    assert json.loads(destination.read_text()) == result
    congestion = result["Congestion"]
    assert set(congestion["overflow"]) == {"max", "top_average", "total"}
    assert set(congestion["utilization"]) == {"rudy", "lutrudy"}
    for model in congestion["utilization"].values():
        assert set(model) == {"max", "top_average"}
        for stats in model.values():
            assert set(stats) == {"horizontal", "vertical", "union"}
            assert all(
                isinstance(value, float) and math.isfinite(value) and value >= 0 for value in stats.values()
            )
        assert model["max"]["union"] > 0


def test_unified_types_and_legacy_entry_points(db, lefs):
    assert eccdb.GDS_TRANSITIVE_LIBRARY_MERGE is True
    assert importlib.import_module("ecc_py.eccdb").Database is type(db)
    assert type(eccdb.open_lef_def(lefs, FIXTURE / "design.def")) is type(db)
    assert eccdb.GeometryQueryService(db).geometry_epoch == db.geometry_query().geometry_epoch
    assert eccdb.DesignModelService(db).list("instance").records
    assert importlib.util.find_spec("eccdb_viewer") is None
    assert eccdb.Database.create_empty().netlist.instance_count() == 0
    assert json.loads(db.info_json()) == db.info()
    assert all(isinstance(item, eccdb.ImportDiagnostic) for item in db.diagnostics())
    assert "drc" in eccdb.supported_tools()
    with pytest.raises(ValueError, match="unsupported EccDB tool"):
        eccdb.run_tool(db, "invalid")
    with pytest.raises(ValueError, match="RCX is not supported"):
        db.run_rcx()


@pytest.mark.parametrize("codec", ["none", eccdb.BinaryCodec.kZstd], ids=["none", "zstd"])
def test_binary_load_masks_and_exports(db, lefs, tmp_path, codec):
    archive = tmp_path / "bundle.edb"
    db.write_binary(archive, codec=codec)
    bundle = archive.read_bytes()
    toc_offset, chunk_count = struct.unpack_from("<QI", bundle, 48)
    expected_codec = 0 if codec == "none" else int(eccdb.available_binary_codec(codec))
    assert chunk_count > 0
    assert {bundle[toc_offset + i * 40 + 8] for i in range(chunk_count)} == {expected_codec}
    for mask in ("global_only", eccdb.BinaryLoadMask.kNetlistOnly, "viewer_first_frame", "full"):
        reopened = eccdb.Database.open_binary(archive, load_mask=mask)
        assert type(reopened) is type(db)
        assert reopened.info()["name"] == "top"
        assert rect(reopened.floorplan.die_bounds) == (0, 0, 4000, 1000)
        assert reopened.netlist.instance_count() == 2
        if mask == eccdb.BinaryLoadMask.kNetlistOnly:
            assert reopened.netlist.find_instance_id("U1") == db.netlist.find_instance_id("U1")
            assert reopened.netlist.find_net_id("MID") == db.netlist.find_net_id("MID")
        if mask == "viewer_first_frame":
            layer = reopened.tech.find_layer("M1")
            assert layer["name"] == "M1"
            assert reopened.overview_tiles(0, layer["id"], reopened.floorplan.die_bounds).tiles
        assert reopened.netlist.find_instance("U1")["id"] == db.netlist.find_instance("U1")["id"]

    if codec == "none":
        technology, library, design = (
            tmp_path / f"{name}.edb" for name in ("tech", "library", "design")
        )
        db.write_binary(technology, "tech", "none")
        db.write_binary(library, "library", "none")
        db.write_binary(design, "design", "none")
        separate = eccdb.Database.open_binary(design, tech_dep=technology, lib_dep=library)
        assert separate.netlist.net_count() == db.netlist.net_count()

    outputs = {
        "write_def": "design.def",
        "write_verilog": "design.v",
        "write_gds": "design.gds",
        "write_abstract_lef": "abstract.lef",
        "write_macro_tcl": "macros.tcl",
        "render_thumbnail_png": "thumbnail.png",
    }
    for method, name in outputs.items():
        target = tmp_path / name
        getattr(reopened, method)(target)
        assert target.is_file()
        if method != "write_macro_tcl":  # No macros qualify in this fixture.
            assert target.stat().st_size > 0
    assert (tmp_path / "design.gds").read_bytes()[2:4] == b"\x00\x02"
    png = (tmp_path / "thumbnail.png").read_bytes()
    assert png[:8] == b"\x89PNG\r\n\x1a\n"
    assert struct.unpack(">II", png[16:24]) == (1024, 1024)
    assert eccdb.Database.open_lef_def(lefs, tmp_path / "design.def").netlist.net_count() == 3
    assert (
        eccdb.Database.open_lef_verilog(lefs, tmp_path / "design.v", "top").netlist.instance_count()
        == 2
    )


@pytest.mark.parametrize("extension", [".def.gz", ".def.GZ"])
def test_write_def_gzip_matches_plain_output(db, lefs, tmp_path, extension):
    assert eccdb.NATIVE_DEF_GZIP is True
    plain = tmp_path / "design.def"
    compressed = plain.with_suffix(extension)
    db.write_def(plain)
    db.write_def(compressed)
    assert gzip.decompress(compressed.read_bytes()) == plain.read_bytes()

    reopened = eccdb.Database.open_lef_def(lefs, compressed)
    assert reopened.info() == db.info()
    # DEF records can be reordered on import. Compare two reopened designs.
    plain_round_trip = tmp_path / "plain_round_trip.def"
    eccdb.Database.open_lef_def(lefs, plain).write_def(plain_round_trip)
    round_trip = tmp_path / "round_trip.def"
    reopened.write_def(round_trip)
    assert round_trip.read_bytes() == plain_round_trip.read_bytes()


def test_write_gds_reports_partial_library_coverage(lefs, tmp_path):
    assert eccdb.GDS_EXPORT_REPORT is True
    cells = tmp_path / "cells.lef"
    cell_text = lefs[1].read_text()
    extra_masters = "".join(
        f"MACRO {name}\n  CLASS CORE ;\n  SIZE 1 BY 1 ;\nEND {name}\n" for name in ("ZZ", "AA")
    )
    cells.write_text(cell_text.replace("END LIBRARY", extra_masters + "END LIBRARY"))
    definition = tmp_path / "gds_input.def"
    definition.write_text(
        (FIXTURE / "design.def")
        .read_text()
        .replace("COMPONENTS 2", "COMPONENTS 5")
        .replace(
            "END COMPONENTS",
            "- z ZZ + PLACED ( 0 0 ) N ;\n"
            "- a1 AA + PLACED ( 0 0 ) N ;\n"
            "- a2 AA + PLACED ( 0 0 ) N ;\nEND COMPONENTS",
        )
    )
    db = eccdb.Database.open_lef_def([lefs[0], cells], definition)

    libraries = []
    for name in ("BUF", "ZZ", "AA"):
        cell_def = tmp_path / f"{name}.def"
        cell_def.write_text(
            f"VERSION 5.8 ;\nDESIGN {name} ;\nUNITS DISTANCE MICRONS 1000 ;\n"
            "DIEAREA ( 0 0 ) ( 1000 1000 ) ;\nEND DESIGN\n"
        )
        library = cell_def.with_suffix(".gds")
        assert eccdb.Database.open_lef_def(lefs, cell_def).write_gds(library) is None
        libraries.append(library)

    output = tmp_path / "design.gds"
    assert db.write_gds(output, lib_gds_paths=libraries[:1], return_report=True) == {
        "abstract_masters": ["AA", "ZZ"],
    }
    assert db.write_gds(output, lib_gds_paths=libraries, return_report=True) == {
        "abstract_masters": [],
    }


def test_write_binary_compression_threads(db, tmp_path):
    automatic = tmp_path / "automatic.edb"
    single_threaded = tmp_path / "single_threaded.edb"
    db.write_binary(automatic)
    db.write_binary(single_threaded, compression_threads=1)
    assert single_threaded.read_bytes() == automatic.read_bytes()
    assert eccdb.Database.open_binary(single_threaded).info()["name"] == db.info()["name"]

    invalid = tmp_path / "invalid.edb"
    with pytest.raises(ValueError, match="compression_threads must be non-negative"):
        db.write_binary(invalid, compression_threads=-1)
    assert not invalid.exists()


def test_legacy_binary_directory(db, tmp_path):
    files = [tmp_path / f"{name}.eccdb" for name in ("technology", "library", "design")]
    db.write_binary(*files)
    for reopened in (eccdb.Database.open_binary(tmp_path), eccdb.open_binary(*files)):
        assert reopened.netlist.find_instance("U0")["id"] == db.netlist.find_instance("U0")["id"]
        assert reopened.routing.compact_wire_counts() == db.routing.compact_wire_counts()


def test_verilog_import_modes(db, lefs):
    path = FIXTURE / "reference.v"
    parsed = db.import_verilog(path, top_module="top", flatten_hierarchy=False)
    assert parsed["top_module"] == "top"
    assert db.netlist.instance_count() == 2
    logical = eccdb.Database.open_lef_verilog(lefs, path)
    assert logical.netlist.instance_count() == 2
    assert logical.netlist.find_instance("U0")["status"] == eccdb.PlacementStatus.UNPLACED


def test_object_crud_and_transactions(db):
    netlist = db.netlist
    library = db.library
    master = library.find_cell_master("BUF")["id"]
    assert library.sites()[0]["name"] == "CORE"
    terms = library.master_terms(master)
    assert {term["name"] for term in terms} == {"A", "Y"}
    assert library.pin_geometry(terms[0]["id"])
    assert library.obs_geometry(master) == []
    assert db.tech.rules_count() >= 0
    assert db.tech.via_masters() == []
    assert db.floorplan.rows()[0]["name"] == "CORE_0"
    assert db.floorplan.core_bounds is None  # The fixture has no explicit core area.
    assert db.routing.compact_wire_counts()["segments"] == 3
    assert len(db.routing.wires()) == 3
    assert db.constraints.regions()[0]["name"] == "place_here"
    assert len(db.constraints.blockages()) == 1
    assert {term["name"] for term in netlist.block_terms()} == {"IN", "OUT"}

    start_revision = db.revision
    with db.transaction() as current:
        assert current is db
        inst = netlist.create_instance("U2", master)
        net = netlist.create_net("NEW")
        netlist.place_instance(inst, eccdb.Point(3000, 0), eccdb.Orientation.FN)
        netlist.connect_pin(inst, "A", net)
        assert netlist.find_net("NEW")["instance_terms"]
    assert db.revision > start_revision
    assert xy(netlist.find_instance("U2")["origin"]) == (3000, 0)

    model = db.model()
    with pytest.raises(RuntimeError, match="undo placement"), db.transaction():
        assert netlist.destroy_instance(inst)
        assert netlist.destroy_net(net)
        netlist.create_net("DISCARD")
        db.packs.add_drc_violation(eccdb.Rect(0, 0, 10, 10), "spacing", "M1")
        raise RuntimeError("undo placement")
    assert model.find("instance", "U2") is not None
    assert netlist.find_instance("U2")["id"] == inst
    assert netlist.find_net("DISCARD") is None
    assert db.packs.drc_violations() == []
    assert db.packs.clock_tree_summary() is None
    netlist.disconnect_pin(inst, "A", net)
    assert netlist.find_net("NEW")["instance_terms"] == []
    assert netlist.destroy_instance(inst)
    assert netlist.destroy_net(net)


def test_drc_pack_crud_and_archive(db, tmp_path):
    box = eccdb.Rect(0, 0, 20, 10)
    packs = db.packs
    index = packs.add_drc_violation(box, "spacing", "M1", [0, 1], 50)
    packs.update_drc_violation(index, box, "width", "M1")
    path = tmp_path / "pack.edb"
    db.write_binary(path)
    (violation,) = eccdb.Database.open_binary(path).packs.drc_violations()
    assert violation["type"] == "width"
    assert rect(violation["bounds"]) == rect(box)
    packs.delete_drc_violation(index)
    assert packs.drc_violations() == []


def test_live_geometry_services_and_structured_arrays(db):
    box = db.floorplan.die_bounds
    layer_id = db.tech.find_layer("M1")["id"]
    query = db.geometry_query()
    assert not query.index_ready
    sample = db.query_layer_sample(layer_id, box, 2)
    assert 0 < len(sample) <= 2
    prefix = db.query_layer_prefix(layer_id, box, 1)
    assert len(prefix.handles) == 1 and prefix.truncated and not prefix.cancelled
    cancel = eccdb.CancelFlag()
    cancel.cancel()
    assert db.query_layer_prefix(layer_id, box, 10, cancel).cancelled

    instance = db.netlist.find_instance("U0")
    assert instance["id"] in db.query_instances_in_rect(box)
    assert db.model().find("instance", "U0") is not None
    assert db.occurrences().fetch_instance_pins([instance["id"]]).occurrence_count == 2
    tiles = db.overview_tiles(0, layer_id, box).tiles
    assert tiles and all([layer.layer for layer in tile.layers] == [layer_id] for tile in tiles)
    refs = query.query_refs(box).records
    batch = db.geometry_payload().query_geometry(box)
    headers = batch.headers_array()
    segments = batch.segments_array()
    assert headers.dtype.names == (
        "id",
        "kind",
        "owner_domain",
        "owner",
        "net",
        "wire",
        "layer",
        "ll_x",
        "ll_y",
        "ur_x",
        "ur_y",
        "flags",
        "source_path",
    )
    assert segments.dtype["width"] == np.dtype("int32")
    assert segments.dtype["begin_cap"] == np.dtype("float64")
    assert not headers.flags.writeable and not segments.flags.writeable
    assert set(headers["id"]) == {row.id for row in refs}
    assert np.all(segments["header_index"] < len(headers))
    for plane in ("rectangles", "polygons", "polygon_points", "points", "vias"):
        array = getattr(batch, f"{plane}_array")()
        assert not array.flags.writeable

    routed = next(row for row in refs if row.wire != (1 << 64) - 1)
    edit = db.geometry_edit()
    edit.move_shape(routed.id, 1, 0)
    changed = next(row for row in query.query_refs(box).records if row.id == routed.id)
    assert changed.bounds.ll_x == routed.bounds.ll_x + 1
    assert edit.remove_shape(routed.id) and not query.contains(routed.id)
    assert edit.restore_shape(routed.id) and query.contains(routed.id)
    db.prepare_read_views()
    assert query.index_ready


def test_place_session_exports_read_only_numpy_columns(db):
    columns = [
        value for value in vars(eccdb.PlaceSession(db).physical_table()).values()
        if isinstance(value, np.ndarray)
    ]
    assert columns
    assert any(column.size == 0 for column in columns)
    assert any(column.size > 0 for column in columns)
    assert all(not column.flags.writeable for column in columns)
    assert all(type(column.base).__name__ == "PyCapsule" for column in columns)


def test_placement_numpy_and_atomic_apply(db):
    arrays = db.export_placement_arrays()
    assert tuple(arrays.keys()) == tuple(PLACEMENT_DTYPES)
    for name, dtype in PLACEMENT_DTYPES.items():
        column = arrays[name]
        assert column.shape == (2,) and column.dtype == np.dtype(dtype)
        assert not column.flags.writeable and type(column.base).__name__ == "PyCapsule"
        assert column.flags.c_contiguous
    ids, x, y = (arrays[name] for name in ("instance_ids", "x", "y"))
    old_placement = {int(i): (int(xi), int(yi)) for i, xi, yi in zip(ids, x, y, strict=True)}
    with pytest.raises(ValueError, match="invalid orientation"):
        db.apply_placement_arrays(ids, x + 50, y + 100, np.array([0, 255], dtype=np.uint8))
    np.testing.assert_array_equal(db.export_placement_arrays()["x"], x)
    db.apply_placement_arrays(
        ids, x + 50, y + 100, np.full(2, int(eccdb.Orientation.S), dtype=np.uint8)
    )
    assert {row["id"]: xy(row["origin"]) for row in db.netlist.instances()} == {
        i: (xi + 50, yi + 100) for i, (xi, yi) in old_placement.items()
    }
    db.apply_placement_arrays(ids, x, y)
    assert all(row["orient"] == eccdb.Orientation.S for row in db.netlist.instances())
    del arrays, db
    gc.collect()
    assert (
        dict(zip(ids.tolist(), zip(x.tolist(), y.tolist(), strict=True), strict=True))
        == old_placement
    )
    empty = eccdb.Database.create_empty().export_placement_arrays()["x"]
    assert (
        empty.size == 0 and not empty.flags.writeable and type(empty.base).__name__ == "PyCapsule"
    )


def test_torch_and_dlpack_reuse_numpy_pointer(db):
    x = db.export_placement_arrays()["x"]
    torch = pytest.importorskip("torch")
    tensor = torch.from_numpy(x)
    assert tensor.data_ptr() == x.ctypes.data
    dlpack_view = np.from_dlpack(x)
    assert dlpack_view.ctypes.data == x.ctypes.data and not dlpack_view.flags.writeable


class ArrowArray(ctypes.Structure):
    pass


ArrowArray._fields_ = [
    ("length", ctypes.c_int64),
    ("null_count", ctypes.c_int64),
    ("offset", ctypes.c_int64),
    ("n_buffers", ctypes.c_int64),
    ("n_children", ctypes.c_int64),
    ("buffers", ctypes.POINTER(ctypes.c_void_p)),
    ("children", ctypes.POINTER(ctypes.POINTER(ArrowArray))),
    ("dictionary", ctypes.c_void_p),
    ("release", ctypes.c_void_p),
    ("private_data", ctypes.c_void_p),
]


def test_arrow_capsules_share_numpy_buffers(db):
    arrays = db.export_placement_arrays()
    schema, array = arrays.__arrow_c_array__()
    valid = ctypes.pythonapi.PyCapsule_IsValid
    valid.argtypes = [ctypes.py_object, ctypes.c_char_p]
    valid.restype = ctypes.c_int
    assert valid(schema, b"arrow_schema") and valid(array, b"arrow_array")
    pointer = ctypes.pythonapi.PyCapsule_GetPointer
    pointer.argtypes = [ctypes.py_object, ctypes.c_char_p]
    pointer.restype = ctypes.c_void_p
    header = ctypes.cast(pointer(array, b"arrow_array"), ctypes.POINTER(ArrowArray)).contents
    assert (header.length, header.n_children) == (2, 7)
    assert header.release
    for index, name in enumerate(PLACEMENT_DTYPES):
        assert header.children[index].contents.buffers[1] == arrays[name].ctypes.data


def test_pyarrow_import_and_lifetime(db):
    pa = pytest.importorskip("pyarrow")
    arrays = db.export_placement_arrays()
    placement = pa.array(arrays)
    assert placement.field("x").buffers()[1].address == arrays["x"].ctypes.data
    want = {name: arrays[name].tolist() for name in arrays}
    requested = placement.type.__arrow_c_schema__()
    assert arrays.__arrow_c_array__(requested)
    assert pa.array(db).equals(placement)
    del db, arrays
    gc.collect()
    assert {name: placement.field(name).to_pylist() for name in want} == want


def test_ics55_v2_gcd(tmp_path):
    pdk = os.environ.get("ECC_PDK_ROOT")
    if not pdk:
        pytest.skip("set ECC_PDK_ROOT to the ICS55 v2 PDK")
    inputs = json.loads((GCD_FIXTURE / "config/db_ecc.json").read_text())["INPUT"]
    lefs = [Path(pdk) / Path(name).relative_to("icsprout55-pdk")
            for name in [inputs["tech_lef_path"], *inputs["lef_paths"]]]
    if not all(path.is_file() for path in lefs):
        pytest.skip("ECC_PDK_ROOT does not contain the required ICS55 v2 LEFs")
    definition = tmp_path / "gcd.def"
    definition.write_bytes(gzip.decompress((GCD_FIXTURE / "input/harden_in.def.gz").read_bytes()))
    db = eccdb.Database.open_lef_def(lefs, definition)
    assert db.info()["name"] == "gcd"
    assert db.tech.find_layer("MET1") is not None
    assert db.library.cell_masters()
    arrays = db.export_placement_arrays()
    assert arrays["instance_ids"].size == db.netlist.instance_count() > 900
    archive = tmp_path / "gcd.edb"
    db.write_binary(archive)
    restored = eccdb.Database.open_binary(archive)
    np.testing.assert_array_equal(restored.export_placement_arrays()["x"], arrays["x"])
    drc = tmp_path / "drc"
    restored.run_drc(options={"temp_directory_path": str(drc), "thread_number": 2})
    assert (drc / "violation_map.json").is_file()
    png = tmp_path / "gcd.png"
    restored.render_thumbnail_png(png, width=320, height=240)
    assert png.read_bytes()[:8] == b"\x89PNG\r\n\x1a\n"


def test_report_summary_excludes_fillers_and_counts_regular_routing(db, lefs, tmp_path):
    tech, cells = lefs
    layers = """
LAYER CUT12
  TYPE CUT ;
  SPACING 0.1 ;
END CUT12
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  SPACING 0.1 ;
END M2
VIA V12 DEFAULT
  LAYER M1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER CUT12 ;
    RECT -0.02 -0.02 0.02 0.02 ;
  LAYER M2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END V12
"""
    spacers = """
MACRO FILL
  CLASS CORE SPACER ;
  SIZE 1 BY 1 ;
  SITE CORE ;
END FILL
"""
    tech_path = tmp_path / "routing.lef"
    tech_path.write_text(tech.read_text().replace("END LIBRARY", layers + "END LIBRARY"))
    cells_path = tmp_path / "spacer.lef"
    cells_path.write_text(cells.read_text().replace("END LIBRARY", spacers + "END LIBRARY"))
    filled_def = tmp_path / "filled.def"
    filled_def.write_text(
        (tmp_path / "placed.def").read_text()
        .replace("COMPONENTS 2", "COMPONENTS 4")
        .replace(
            "END COMPONENTS",
            "- F0 FILL + PLACED ( 0 0 ) N ;\n"
            "- F1 BUF + SOURCE DIST + PLACED ( 3000 0 ) N ;\nEND COMPONENTS",
        )
        .replace("( U1 A ) + USE SIGNAL", "( U1 A ) + USE CLOCK")
        .replace("( 1950 500 ) ( 2050 500 )", "( 1950 500 ) ( 2050 500 ) V12 RECT ( -20 -20 20 20 )")
    )

    baseline = db.report_summary()
    filled = eccdb.Database.open_lef_def([tech_path, cells_path], filled_def).report_summary()
    assert filled["Design Layout"] == baseline["Design Layout"]
    assert filled["Design Layout"]["core_usage"] == filled["Design Layout"]["die_usage"] == 0.5
    assert filled["Instances"]["logic"]["num"] == filled["Instances"]["logic"]["area"] == 2
    assert filled["Instances"]["total"]["num"] == filled["Design Statis"]["num_instances"] == 4
    assert filled["Nets"] == {
        "num_total": 3, "num_signal": 2, "num_clock": 1, "num_pins": 6,
        "num_segment": 5, "num_via": 1, "num_wire": 3, "num_patch": 1,
        "wire_len": 2.1, "wire_len_signal": 2.0, "ratio_signal": 2.0 / 2.1,
        "wire_len_clock": 0.1, "ratio_clock": 0.1 / 2.1,
    }
    assert filled["Layers"] == {
        "num_layers": 3,
        "num_layers_routing": 2,
        "num_layers_cut": 1,
        "routing_layers": [
            {"layer_name": "M1", "layer_order": 0, "wire_len": 2.1, "wire_ratio": 1.0, "wire_num": 3, "patch_num": 0},
            {"layer_name": "M2", "layer_order": 2, "wire_len": 0.0, "wire_ratio": 0.0, "wire_num": 0, "patch_num": 1},
        ],
        "cut_layers": [
            {"layer_name": "CUT12", "layer_order": 1, "via_num": 1, "via_ratio": 1.0},
        ],
    }


def test_unrouted_summary_has_zero_ratios():
    summary = eccdb.Database.create_empty().report_summary()
    assert summary["Nets"]["wire_len"] == summary["Nets"]["ratio_signal"] == summary["Nets"]["ratio_clock"] == 0.0


def binary_chunk_types(path):
    bundle = path.read_bytes()
    toc_offset, chunk_count = struct.unpack_from("<QI", bundle, 48)
    return {struct.unpack_from("<I", bundle, toc_offset + i * 40)[0] for i in range(chunk_count)}


def test_clear_drc_detaches_archive_chunk_and_rolls_back(db, tmp_path):
    packs = db.packs
    packs.add_drc_violation(eccdb.Rect(10, 20, 40, 50), "spacing", "M1", [-1, 0])
    path = tmp_path / "drc.edb"
    db.write_binary(path)
    assert 0x000E in binary_chunk_types(path)  # PackDrcPod

    revision = db.revision
    with pytest.raises(ValueError, match="roll back DRC clear"):
        with db.transaction():
            packs.clear_drc_violations()
            assert packs.drc_violations() == []
            raise ValueError("roll back DRC clear")
    assert db.revision > revision
    assert [row["type"] for row in packs.drc_violations()] == ["spacing"]

    packs.clear_drc_violations()
    packs.clear_drc_violations()
    assert packs.drc_violations() == []
    db.write_binary(path)
    assert 0x000E not in binary_chunk_types(path)
    assert eccdb.Database.open_binary(path).packs.drc_violations() == []


@pytest.mark.parametrize("initially_attached", [False, True])
def test_clear_drc_keeps_empty_pack_in_archive(db, tmp_path, initially_attached):
    packs = db.packs
    if initially_attached:
        packs.add_drc_violation(eccdb.Rect(10, 20, 40, 50), "spacing", "M1")
    packs.clear_drc_violations(detach=False)
    revision = db.revision
    packs.clear_drc_violations(detach=False)
    assert db.revision == revision

    path = tmp_path / "empty_drc.edb"
    db.write_binary(path)
    assert 0x000E in binary_chunk_types(path)  # PackDrcPod
    restored = eccdb.Database.open_binary(path)
    assert len(restored.packs.drc_violations()) == 0
    restored_path = tmp_path / "restored_empty_drc.edb"
    restored.write_binary(restored_path)
    assert 0x000E in binary_chunk_types(restored_path)


def test_write_binary_can_omit_render_and_overview(db, tmp_path):
    path = tmp_path / "checkpoint.edb"
    render_chunks = {0x000C, 0x000D}  # RenderLayerShapesPod, OverviewTilesPod
    db.write_binary(path)
    assert render_chunks <= binary_chunk_types(path)

    db.write_binary(path, include_render=False, include_overview=False)
    assert binary_chunk_types(path).isdisjoint(render_chunks)
    restored = eccdb.Database.open_binary(path)
    expected_def, restored_def = tmp_path / "expected.def", tmp_path / "restored.def"
    db.write_def(expected_def)
    restored.write_def(restored_def)
    assert restored_def.read_bytes() == expected_def.read_bytes()
    viewer = eccdb.Database.open_binary(path, load_mask="viewer_first_frame")
    assert viewer.netlist.instance_count() == db.netlist.instance_count()

# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2026 Peng Cheng Laboratory

from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest
from ecc_py import eccdb


def _summary(lef, design):
    db = eccdb.Database.open_lef_def([lef], design)
    summary = db.report_summary()
    db.write_def(design.with_name("export.def"))
    return summary


@pytest.mark.parametrize("pad_source", ["", "+ SOURCE NETLIST", "+ SOURCE DIST"])
def test_utilization_keeps_logic_and_macro_area_independent_of_io_source(
    tmp_path, pad_source
):
    lef = tmp_path / "cells.lef"
    cells = {
        "HARD_IP": ("BLOCK", 200, 120),
        "IO_CELL": ("PAD", 30, 119.5),
        "TIE_CELL": ("CORE TIEHIGH", 0.4, 1.8),
        "SPARE_SPACE": ("CORE SPACER", 1, 1.8),
        "TAP_CELL": ("CORE WELLTAP", 1, 1.8),
        "ANTENNA_CELL": ("CORE ANTENNACELL", 1, 1.8),
        "ROW_END": ("ENDCAP PRE", 1, 1.8),
    }
    lef.write_text(
        "VERSION 5.8 ;\nUNITS DATABASE MICRONS 1000 ; END UNITS\n"
        + "".join(
            f"MACRO {name}\n CLASS {kind} ;\n SIZE {w} BY {h} ;\n END {name}\n"
            for name, (kind, w, h) in cells.items()
        )
        + "END LIBRARY\n"
    )
    # Counterclockwise, open L shape with a nonzero origin and no rows.
    design = tmp_path / "area.def"
    design.write_text(
        f"""VERSION 5.8 ;
DESIGN area ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 1000 1000 ) ( 601000 1000 ) ( 601000 501000 )
        ( 301000 501000 ) ( 301000 601000 ) ( 1000 601000 ) ;
COMPONENTS 9 ;
- u_ip HARD_IP + SOURCE USER + FIXED ( 101000 101000 ) N ;
- u_pad IO_CELL {pad_source} + FIXED ( 1000 1000 ) N ;
- u_tie TIE_CELL + UNPLACED ;
- u_timing TIE_CELL + SOURCE TIMING + UNPLACED ;
- u_physical TIE_CELL + SOURCE DIST + UNPLACED ;
- u_fill SPARE_SPACE + UNPLACED ;
- u_tap TAP_CELL + UNPLACED ;
- u_diode ANTENNA_CELL + UNPLACED ;
- u_end ROW_END + UNPLACED ;
END COMPONENTS
NETS 0 ;
END NETS
END DESIGN
"""
    )
    report = _summary(lef, design)
    layout = report["Design Layout"]
    assert layout["core_area"] == layout["die_area"] == 330000
    assert (
        layout["core_usage"]
        == layout["die_usage"]
        == pytest.approx((24000 + 2 * 0.72) / 330000, abs=1e-12)
    )
    assert report["Instances"]["macros"]["area"] == 24000
    assert report["Instances"]["total"]["area"] == pytest.approx(24000 + 3585 + 3 * 0.72 + 4 * 1.8)
    assert layout["unplaced_std_cells"] == 2
    assert layout["placed_macros"] == 1
    assert layout["row_area"] is None
    assert layout["filler_count"] == 0
    assert layout["std_cell_utilization"] is None
    assert layout["core_physical_occupancy"] == pytest.approx((24000 + 3585) / 330000)
    assert layout["die_physical_occupancy"] == layout["core_physical_occupancy"]


def test_capacity_and_occupancy_use_clipped_unions(tmp_path):
    lef = tmp_path / "cells.lef"
    lef.write_text("""VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
SITE unitSite
  CLASS CORE ;
  SIZE 1 BY 1 ;
END unitSite
MACRO IP_CELL
  CLASS BLOCK ;
  SIZE 1 BY 10 ;
END IP_CELL
MACRO SPACE_CELL
  CLASS CORE SPACER ;
  SIZE 1 BY 1 ;
END SPACE_CELL
MACRO UNIT_CELL
  CLASS CORE ;
  SIZE 1 BY 1 ;
END UNIT_CELL
END LIBRARY
""")
    design = tmp_path / "capacity.def"
    design.write_text("""VERSION 5.8 ;
DESIGN area ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 100000 10000 ) ;
ROW R0 unitSite 0 0 N DO 100 BY 1 STEP 1000 0 ;
ROW R1 unitSite 0 1000 FS DO 100 BY 1 STEP 1000 0 ;
ROW R3 unitSite 0 3000 FS DO 100 BY 1 STEP 1000 0 ;
ROW R4 unitSite 0 4000 N DO 50 BY 1 STEP 2000 0 ;
COMPONENTS 8 ;
- space1 SPACE_CELL + FIXED ( 20000 0 ) N ;
- space2 SPACE_CELL + PLACED ( 20000 0 ) N ;
- ip IP_CELL + FIXED ( 0 0 ) W + HALO 0 0 2000 0 ;
- tap UNIT_CELL + SOURCE DIST + FIXED ( 14000 0 ) N ;
- a UNIT_CELL + PLACED ( 15000 0 ) N ;
- b UNIT_CELL + PLACED ( 15000 0 ) N ;
- c UNIT_CELL + UNPLACED ;
- outside UNIT_CELL + SOURCE DIST + FIXED ( 99500 6000 ) N ;
END COMPONENTS
BLOCKAGES 3 ;
- PLACEMENT RECT ( 8000 0 ) ( 14000 1000 ) ;
- PLACEMENT + SOFT RECT ( 0 1000 ) ( 100000 2000 ) ;
- PLACEMENT + PARTIAL 50 RECT ( 0 3000 ) ( 100000 4000 ) ;
END BLOCKAGES
NETS 0 ;
END NETS
END DESIGN
""")
    for _ in range(2):
        layout = _summary(lef, design)["Design Layout"]
        # Rows supply 350 sites. Macro + halo + overlapping blockage consume
        # 14 sites once, plus one fixed physical cell. Unplaced c adds demand.
        assert layout["row_area"] == 350
        assert layout["usable_row_area"] == 335
        assert layout["uncovered_row_area"] == 333
        assert layout["filler_count"] == 2
        assert layout["filler_area"] == 1
        assert layout["overlap_excess_area"] == 2
        assert layout["outside_die_area"] == 0.5
        assert layout["unplaced_std_cells"] == 1
        assert layout["std_cell_utilization"] == pytest.approx(3 / (350 - 14 - 1))
        assert layout["core_usage"] == pytest.approx(13 / 500)
        assert layout["core_physical_occupancy"] == pytest.approx(13 / 500)
        assert layout["die_physical_occupancy"] == pytest.approx(13.5 / 1000)
        design = tmp_path / "export.def"


@pytest.mark.parametrize(
    ("row", "core_area", "capacity"),
    [("W DO 1 BY 3 STEP 0 2000", 10, 6), ("N", 2, 2), ("N DO 4 BY 1", 8, 8)],
)
def test_row_site_extents_survive_round_trip(tmp_path, row, core_area, capacity):
    lef = tmp_path / "sites.lef"
    lef.write_text("""VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
SITE rowSite
 CLASS CORE ;
 SIZE 1 BY 2 ;
END rowSite
MACRO ROW_CELL
 CLASS CORE ;
 SIZE 1 BY 2 ;
END ROW_CELL
END LIBRARY
""")
    design = tmp_path / "sites.def"
    design.write_text(f"""VERSION 5.8 ;
DESIGN area ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW R rowSite 0 0 {row} ;
COMPONENTS 1 ;
- a ROW_CELL + UNPLACED ;
END COMPONENTS
NETS 0 ;
END NETS
END DESIGN
""")
    for _ in range(2):
        layout = _summary(lef, design)["Design Layout"]
        assert layout["core_area"] == core_area
        assert layout["std_cell_utilization"] == pytest.approx(2 / capacity)
        assert layout["core_physical_occupancy"] == 0
        design = tmp_path / "export.def"


def test_invalid_macro_footprint_is_not_free_space(tmp_path):
    lef = tmp_path / "cells.lef"
    lef.write_text("""VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
SITE rowSite
 CLASS CORE ;
 SIZE 1 BY 1 ;
END rowSite
MACRO INCOMPLETE_IP
 CLASS BLOCK ;
END INCOMPLETE_IP
END LIBRARY
""")
    design = tmp_path / "incomplete.def"
    design.write_text("""VERSION 5.8 ;
DESIGN area ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW R rowSite 0 0 N DO 10 BY 1 STEP 1000 0 ;
COMPONENTS 1 ;
- ip INCOMPLETE_IP + FIXED ( 0 0 ) N ;
END COMPONENTS
NETS 0 ;
END NETS
END DESIGN
""")
    layout = _summary(lef, design)["Design Layout"]
    assert layout["std_cell_utilization"] is None
    assert layout["core_physical_occupancy"] is None
    assert layout["die_physical_occupancy"] is None


def test_macro_body_and_hard_halo_conflicts_are_disjoint(tmp_path):
    lef = tmp_path / "macro.lef"
    lef.write_text("""VERSION 5.8 ;
UNITS DATABASE MICRONS 1000 ; END UNITS
SITE rowSite
 CLASS CORE ;
 SIZE 1 BY 1 ;
END rowSite
MACRO STD
 CLASS CORE ;
 SIZE 1 BY 1 ;
END STD
MACRO IP
 CLASS BLOCK ;
 SIZE 2 BY 1 ;
END IP
END LIBRARY
""")
    design = tmp_path / "macro.def"
    design.write_text("""VERSION 5.8 ;
DESIGN area ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW R rowSite 0 0 N DO 10 BY 1 STEP 1000 0 ;
COMPONENTS 8 ;
- in_halo STD + PLACED ( 2000 0 ) N ;
- in_blockage STD + PLACED ( 8000 0 ) N ;
- beyond_core STD + PLACED ( 9000 2000 ) N ;
- a IP + FIXED ( 0 0 ) N + HALO 0 0 1000 0 ;
- b IP + PLACED ( 2000 0 ) N ;
- c IP + FIXED ( 3000 0 ) N ;
- d IP + PLACED ( 5000 0 ) N ;
- other IP + UNPLACED ;
END COMPONENTS
BLOCKAGES 1 ;
- PLACEMENT RECT ( 8000 0 ) ( 9000 1000 ) ;
END BLOCKAGES
NETS 0 ;
END NETS
END DESIGN
""")
    layout = _summary(lef, design)["Design Layout"]
    assert layout["std_cell_outside_core_area"] == 1
    assert layout["std_cell_blocked_area"] == 2
    assert layout["std_cell_off_row_area"] == 0
    assert layout["placed_macros"] == 4
    assert layout["unplaced_macros"] == 1
    assert layout["macro_overlap_pairs"] == 1
    assert layout["macro_halo_conflicts"] == 1
    assert layout["std_cell_utilization"] is None


def _evaluate_wirelength(tmp_path, points):
    # BUF.A and BUF.Y are centered at (50, 500) and (950, 500) DBU.
    # Shift the sinks to make the relative pin locations equal to points.
    components = [
        f"- n{i} BUF + PLACED ( {x + (900 if i else 0)} {y} ) N ;"
        for i, (x, y) in enumerate(points)
    ]
    sinks = " ".join(f"( n{i} A )" for i in range(1, len(points)))
    width = max(x for x, _ in points) + 2000
    height = max(y for _, y in points) + 1000
    rows = "\n".join(components)
    definition = tmp_path / "placement.def"
    definition.write_text(f"""VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( {width} {height} ) ;
COMPONENTS {len(points) + 1} ;
{rows}
- pending BUF + UNPLACED ;
END COMPONENTS
NETS 2 ;
- test ( n0 Y ) {sinks} ;
- short ( n1 Y ) ( pending A ) ;
END NETS
END DESIGN
""")
    fixture = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
    db = eccdb.Database.open_lef_def([fixture / "tech.lef", fixture / "cells.lef"], definition)
    return db.placement_eval()


def test_steiner_length_uses_distinct_placed_pin_centers_in_dbu(tmp_path):
    # A rectangular tree needs two short edges and one long edge.
    points = [(0, 0), (2000, 0), (0, 1000), (2000, 1000), (0, 1000)]
    assert _evaluate_wirelength(tmp_path, points)["Wirelength"] == {"HPWL": 3000, "FLUTE": 4000}


@pytest.mark.parametrize("descending", [False, True])
def test_large_diagonal_net_has_bounded_recursion(tmp_path, descending):
    # Removing just one endpoint per split used to exhaust an 8 MiB stack.
    n = 4096
    points = [(i * 1000, (n - 1 - i if descending else i) * 1000) for i in range(n)]
    length = 2000 * (n - 1)
    assert _evaluate_wirelength(tmp_path, points)["Wirelength"] == {"HPWL": length, "FLUTE": length}


def test_unsupported_tree_span_does_not_publish_a_partial_flute_total(tmp_path):
    side = 1_100_000_000
    report = _evaluate_wirelength(tmp_path, [(0, 0), (side, 0), (0, side), (side, side)])
    assert report["Wirelength"] == {"HPWL": 2 * side}
    assert "limits" in report["flute_unavailable_reason"]


def test_placement_dbu_precision_and_atomic_rejection(tmp_path):
    fixture = (
        Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
    )
    tech = tmp_path / "tech.lef"
    tech.write_text(
        (fixture / "tech.lef")
        .read_text()
        .replace("SIZE 1.000 BY 1.000", "SIZE 0.200 BY 1.800")
    )
    cells = tmp_path / "cells.lef"
    cells.write_text(
        (fixture / "cells.lef")
        .read_text()
        .replace("SIZE 1.000 BY 1.000", "SIZE 1.000 BY 1.800")
    )
    design = tmp_path / "precision.def"
    design.write_text("""VERSION 5.8 ;
DESIGN precision ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 34321510 34450254 ) ( 34361510 34453854 ) ;
ROW bottom CORE 34321510 34450254 N DO 200 BY 1 STEP 200 0 ;
ROW top CORE 34321510 34452054 FS DO 200 BY 1 STEP 200 0 ;
COMPONENTS 3 ;
- first BUF + UNPLACED ;
- anchor BUF + FIXED ( 34341510 34450254 ) N ;
- second BUF + UNPLACED ;
END COMPONENTS
PINS 0 ; END PINS
NETS 0 ; END NETS
END DESIGN
""")
    database = eccdb.Database.open_lef_def([tech, cells], design)
    session = eccdb.PlaceSession(database)
    xy = np.array([[34321510, 34450254], [34331510, 34452054]], dtype=np.int64)

    def positions():
        return {
            inst["name"]: (
                inst["origin"].x,
                inst["origin"].y,
                inst["orient"],
                inst["status"],
            )
            for inst in database.netlist.instances()
        }

    bottom = (34321510, 34450254, eccdb.Orientation.N, eccdb.PlacementStatus.PLACED)
    top = (34331510, 34452054, eccdb.Orientation.FS, eccdb.PlacementStatus.PLACED)
    anchor = (34341510, 34450254, eccdb.Orientation.N, eccdb.PlacementStatus.FIXED)
    x, y = xy.T
    assert session.apply_placement(x, y, orient_mode="global") == 2
    assert positions() == {"first": bottom, "anchor": anchor, "second": top}
    x, y = (xy[::-1] + 0.75).T
    assert session.apply_placement(x, y, orient_mode="global") == 2
    expected = {"first": top, "anchor": anchor, "second": bottom}
    assert positions() == expected
    for invalid in (np.nan, np.inf, 2**31, -(2**31) - 1):
        with pytest.raises(ValueError, match="int32 DBU"):
            session.apply_placement(xy[:, 0], np.array([xy[0, 1], invalid]), orient_mode="global")
        assert positions() == expected


def _buffer_design(
    tmp_path, *, component="BUF + PLACED", extra_pin="", extra_driver="", direction="OUTPUT"
):
    fixture = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
    cells = tmp_path / "cells.lef"
    cells.write_text(
        "VERSION 5.8 ;\n"
        + "LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; SPACING 0.1 ; END M2\n"
        + "".join(
            f"""MACRO {name}
  CLASS {kind} ;
  SIZE {width} BY 1 ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; END Y
  {extra_pin if name == "OTHER" else ""}
END {name}
"""
            for name, kind, width in [
                ("BUF", "CORE", 1),
                ("BUF_X2", "CORE", 2),
                ("OTHER", "CORE", 1),
                ("IO", "PAD", 1),
                ("MAC", "BLOCK", 1),
            ]
        )
        + "END LIBRARY\n"
    )
    design = tmp_path / "buffer.def"
    design.write_text(f"""VERSION 5.8 ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 16000 1000 ) ;
ROW r CORE 0 0 N DO 16 BY 1 STEP 1000 0 ;
COMPONENTS 4 ;
- driver BUF + PLACED ( 1000 0 ) N ;
- sink {component} ( 8000 0 ) N ;
- fixed BUF_X2 + FIXED ( 12000 0 ) N ;
- spare BUF + PLACED ( 11000 0 ) N ;
END COMPONENTS
PINS 2 ;
- IN + NET in + DIRECTION INPUT + FIXED ( 0 0 ) N ;
- OUT + NET out + DIRECTION {direction} + FIXED ( 16000 0 ) N ;
END PINS
BLOCKAGES 1 ;
- PLACEMENT RECT ( 5000 0 ) ( 6000 1000 ) ;
END BLOCKAGES
SPECIALNETS 1 ;
- VDD + USE POWER + ROUTED M2 100 ( 7000 100 ) ( * 900 ) ;
END SPECIALNETS
NETS 3 ;
- in ( PIN IN ) ( driver A ) ;
- mid ( driver Y ) ( sink A ) ( fixed A ) ( spare A ) ;
- out ( sink Y ) ( PIN OUT ) {extra_driver} ;
END NETS
END DESIGN
""")
    return eccdb.Database.open_lef_def([fixture / "tech.lef", cells], design)


def _insert_buffers(session, depth, net="mid", sinks=("sink:A",)):
    actions = [
        dict(
            action_id=f"b{i}",
            instance_name=f"b{i}",
            parent_action_id=f"b{i - 1}" if i else "",
            source_net=net,
            net_name=f"branch{i}",
            master="BUF",
            input_pin="A",
            output_pin="Y",
            sink_pins=sinks,
            x=2000 + i * 1000,
            y=0,
        )
        for i in range(depth)
    ]
    assert session.apply_buffer_actions(actions, session.buffer_action_digest(actions)) == depth
    return [action["instance_name"] for action in actions]


def _pin_net(table, pin):
    return table.net_names[table.pin2net_map[table.pin_names.index(pin)]]


def _assert_same_table(before, after):
    assert vars(before).keys() == vars(after).keys()
    for name, value in vars(before).items():
        np.testing.assert_equal(getattr(after, name), value, err_msg=name)


def _export_def(db, tmp_path):
    path = tmp_path / "export.def"
    db.write_def(path)
    return path.read_bytes()


def _masters(session, blockage_count=1):
    table = session.physical_table()
    assert len(table.node_master_names) == len(table.node_names) == table.num_nodes
    _assert_same_table(table, session.physical_table(fresh=True))
    masters = dict(zip(table.node_names, table.node_master_names, strict=True))
    # Synthetic blockage names incorporate the current node count.
    blockages = [name for name in masters if name.startswith("blockage")]
    assert len(blockages) == table.num_place_blockages == blockage_count
    for name in blockages:
        assert masters.pop(name) == ""
    return masters


@pytest.mark.parametrize(
    "depth,reverse", [(1, False), (2, False), (2, True), (3, False), (3, True)]
)
def test_buffer_tree_removal_and_master_names(tmp_path, depth, reverse):
    db = _buffer_design(tmp_path)
    session = eccdb.PlaceSession(db)
    before = session.physical_table()
    expected = {
        "driver": "BUF",
        "sink": "BUF",
        "fixed": "BUF_X2",
        "spare": "BUF",
        "IN": "",
        "OUT": "",
    }
    assert _masters(session) == expected
    rails = eccdb.PlaceSession(db, {"include_m2_pg_rail_blockage": True})
    assert rails.physical_table().m2_pg_rail_blockage_rects == 1
    assert _masters(rails, blockage_count=2) == expected
    original = _export_def(db, tmp_path)
    names = _insert_buffers(session, depth)
    assert _masters(session) == expected | dict.fromkeys(names, "BUF")
    assert _pin_net(session.physical_table(), "sink:A") == f"branch{depth - 1}"
    revision = db.revision
    assert session.remove_buffer_actions(instance_names=names[::-1] if reverse else names) == depth
    assert db.revision == revision + 1
    assert _masters(session) == expected
    _assert_same_table(before, session.physical_table())
    assert _export_def(db, tmp_path) == original


def test_partial_buffer_removal_keeps_live_branch_and_pin_order(tmp_path):
    db = _buffer_design(tmp_path)
    session = eccdb.PlaceSession(db, {"rebuild_timing_carrier": True, "publish_pin_order": True})
    original = session.physical_table()
    _insert_buffers(session, 3)
    assert session.remove_buffer_actions(["b0", "b2"]) == 2
    partial = session.physical_table()
    assert _pin_net(partial, "b1:A") == "mid"
    assert _pin_net(partial, "sink:A") == _pin_net(partial, "b1:Y") == "branch1"
    assert session.remove_buffer_actions(["b1"]) == 1
    _assert_same_table(original, session.physical_table())


def test_buffer_removal_reattaches_primary_output_from_another_session(tmp_path):
    db = _buffer_design(tmp_path)
    original = _export_def(db, tmp_path)
    session = eccdb.PlaceSession(db)
    names = _insert_buffers(session, 2, "out", ["OUT"])
    assert _pin_net(session.physical_table(), "OUT") == "branch1"
    assert eccdb.PlaceSession(db).remove_buffer_actions(names) == 2
    _assert_same_table(session.physical_table(), session.physical_table(fresh=True))
    assert _export_def(db, tmp_path) == original


@pytest.mark.parametrize("model_only", [True, False])
def test_sizing_and_buffer_rollback_restores_pins_and_timing(tmp_path, model_only):
    db = _buffer_design(tmp_path)
    liberty = tmp_path / "buffers.lib"
    liberty.write_text(
        """library (buffers) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  nom_voltage : 1;
"""
        + "".join(
            f"""  cell ({name}) {{
    pin (A) {{ direction : input; capacitance : 0.02; }}
    pin (Y) {{
      direction : output;
      function : "A";
      timing () {{
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (scalar) {{ values ("0.1"); }}
        cell_fall (scalar) {{ values ("0.1"); }}
        rise_transition (scalar) {{ values ("0.04"); }}
        fall_transition (scalar) {{ values ("0.04"); }}
      }}
    }}
  }}
"""
            for name in ("BUF", "BUF_X2")
        )
        + "}\n"
    )
    session = eccdb.PlaceSession(
        db,
        dict(
            liberty_paths=[str(liberty)],
            work_dir=str(tmp_path),
            timing_model_only=model_only,
            rebuild_timing_carrier=True,
            publish_pin_order=True,
        ),
    )

    def refresh(mode="incremental_sizing"):
        timing = session.refresh_timing(mode)
        assert isinstance(timing, SimpleNamespace)
        return timing

    def physical(view=session):
        table = view.physical_table()
        assert isinstance(table, SimpleNamespace)
        return table

    refresh("full_rebuild")
    driver = physical().node_names.index("driver")
    assert session.apply_sizing([driver], ["BUF_X2"]) == 1
    assert _masters(session)["driver"] == "BUF_X2"
    original = _export_def(db, tmp_path)
    before = physical()
    timing = refresh("full_rebuild")
    names = _insert_buffers(session, 3, sinks=["sink:A", "fixed:A"])
    inserted = refresh()
    assert inserted.timing_refresh_mode == "full_rebuild"
    assert inserted.timing_preparation_mode == ("model_only" if model_only else "complete")
    assert len(inserted.net2driver_pin_map) == len(timing.net2driver_pin_map) + 3
    # Leave an incremental sizing update pending on an instance about to disappear.
    session.apply_sizing([physical().node_names.index("b1")], ["BUF_X2"])
    assert _masters(session)["b1"] == "BUF_X2"
    assert session.remove_buffer_actions(names) == 3
    _assert_same_table(before, physical())
    _assert_same_table(timing, refresh())
    assert _export_def(db, tmp_path) == original
    session.apply_placement(before.node_x, before.node_y, orient_mode="global")
    assert physical(eccdb.PlaceSession(db)).pin_names == before.pin_names
    assert refresh().timing_refresh_mode == "full_rebuild"
    session.apply_sizing([driver], ["BUF"])
    assert refresh().timing_refresh_mode == "incremental_sizing"
    assert _masters(session)["driver"] == "BUF"


@pytest.mark.parametrize(
    "invalid,options",
    [
        ("", {}),
        ("missing", {}),
        ("b0", {}),
        ("spare", {}),
        ("fixed", {}),
        ("sink", {"component": "BUF + FIXED"}),
        ("sink", {"component": "BUF + COVER"}),
        ("sink", {"component": "IO + PLACED"}),
        ("sink", {"component": "MAC + PLACED"}),
        ("sink", {"component": "OTHER + PLACED", "extra_pin": "PIN B DIRECTION INPUT ; END B"}),
        ("sink", {"extra_driver": "( spare Y )"}),
        ("sink", {"direction": "INPUT"}),
        ("sink", {"direction": "INOUT"}),
        ("sink", {"direction": "FEEDTHRU"}),
    ],
)
def test_invalid_buffer_batch_is_atomic(tmp_path, invalid, options):
    db = _buffer_design(tmp_path, **options)
    session = eccdb.PlaceSession(db, {"rebuild_timing_carrier": True})
    names = _insert_buffers(session, 1)
    revision = db.revision
    before = session.physical_table()
    original = _export_def(db, tmp_path)
    assert session.remove_buffer_actions([]) == 0
    with pytest.raises(ValueError):
        session.remove_buffer_actions([*names, invalid])
    assert db.revision == revision
    _assert_same_table(before, session.physical_table(fresh=True))
    assert _export_def(db, tmp_path) == original
    assert session.remove_buffer_actions(names) == 1


def test_connected_two_input_cell_is_not_a_buffer(tmp_path):
    db = _buffer_design(
        tmp_path, component="OTHER + PLACED", extra_pin="PIN B DIRECTION INPUT ; END B"
    )
    db.netlist.connect_pin(db.netlist.find_instance_id("sink"), "B", db.netlist.find_net_id("in"))
    session = eccdb.PlaceSession(db)
    revision = db.revision
    with pytest.raises(ValueError, match="expected one signal input and one signal output"):
        session.remove_buffer_actions(["sink"])
    assert db.revision == revision


@pytest.mark.parametrize("depth", [1, 2, 3])
def test_buffer_cycle_rejected_before_removing_independent_buffer(tmp_path, depth):
    db = _buffer_design(tmp_path)
    session = eccdb.PlaceSession(db)
    names = _insert_buffers(session, depth)
    db.netlist.connect_pin(
        db.netlist.find_instance_id("b0"), "A", db.netlist.find_net_id(f"branch{depth - 1}")
    )
    before = session.physical_table()
    revision = db.revision
    original = _export_def(db, tmp_path)
    with pytest.raises(ValueError, match="distinct|cycle"):
        session.remove_buffer_actions(["sink", *names])
    assert db.revision == revision
    _assert_same_table(before, session.physical_table(fresh=True))
    assert _export_def(db, tmp_path) == original

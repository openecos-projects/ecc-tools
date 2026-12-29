# SPDX-License-Identifier: MulanPSL-2.0
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest
from ecc_py import eccdb


def _buffer_design(
    tmp_path, *, component="BUF + PLACED", extra_pin="", extra_driver="", direction="OUTPUT"
):
    fixture = Path(__file__).resolve().parents[1] / "native" / "fixtures" / "ilvs-ecc-py"
    cells = tmp_path / "cells.lef"
    cells.write_text(
        "VERSION 5.8 ;\n" + "LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.2 ; WIDTH 0.1 ; "
        "SPACING 0.1 ; END M2\n"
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


def _buffer_lib(tmp_path):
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
    return liberty


def _buffer_session(db, tmp_path, **options):
    return eccdb.PlaceSession(db, dict(liberty_paths=[str(_buffer_lib(tmp_path))], **options))


@pytest.mark.parametrize(
    "depth,reverse", [(1, False), (2, False), (2, True), (3, False), (3, True)]
)
def test_buffer_tree_removal_and_master_names(tmp_path, depth, reverse):
    db = _buffer_design(tmp_path)
    session = _buffer_session(db, tmp_path)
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
    session = _buffer_session(db, tmp_path, rebuild_timing_carrier=True, publish_pin_order=True)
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
    session = _buffer_session(db, tmp_path)
    names = _insert_buffers(session, 2, "out", ["OUT"])
    assert _pin_net(session.physical_table(), "OUT") == "branch1"
    assert _buffer_session(db, tmp_path).remove_buffer_actions(names) == 2
    _assert_same_table(session.physical_table(), session.physical_table(fresh=True))
    assert _export_def(db, tmp_path) == original


@pytest.mark.parametrize("model_only", [True, False])
def test_sizing_and_buffer_rollback_restores_pins_and_timing(tmp_path, model_only):
    db = _buffer_design(tmp_path)
    liberty = _buffer_lib(tmp_path)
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
    assert physical(_buffer_session(db, tmp_path)).pin_names == before.pin_names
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
    session = _buffer_session(db, tmp_path, rebuild_timing_carrier=True)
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
    session = _buffer_session(db, tmp_path)
    revision = db.revision
    with pytest.raises(ValueError, match="expected one signal input and one signal output"):
        session.remove_buffer_actions(["sink"])
    assert db.revision == revision


@pytest.mark.parametrize("depth", [1, 2, 3])
def test_buffer_cycle_rejected_before_removing_independent_buffer(tmp_path, depth):
    db = _buffer_design(tmp_path)
    session = _buffer_session(db, tmp_path)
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


def _eco_action(**options):
    return {
        "action_kind": "buffer_insert",
        "net_name": "mid",
        "driver_pin_name": "driver/Y",
        "downstream_pin_names": ["sink/A"],
        "buffer_master_name": "BUF",
        "candidate_location_x_dbu": 2100,
        "candidate_location_y_dbu": 0,
        **options,
    }


def test_buffer_preflight_and_eco_roundtrip(tmp_path):
    db = _buffer_design(tmp_path)
    lib = _buffer_lib(tmp_path)
    assert db.create_net("empty")
    before = db.revision, _export_def(db, tmp_path), db.net_pin_names("mid")
    action = _eco_action(buffer_input_pin_name="A", buffer_output_pin_name="Y")
    assert db.validate_buffer_insert(action, "eco", "i", "o")["code"] == "LIBERTY_NOT_INITIALIZED"
    for changes, instance, upstream, downstream, code in [
        ({}, "eco", "i", "o", "OK"),
        ({}, "sink", "i", "o", "INSTANCE_EXISTS"),
        ({}, "eco", "empty", "o", "INPUT_NET_EXISTS"),
        ({}, "eco", "i", "empty", "OUTPUT_NET_EXISTS"),
        ({}, "eco", "i", "VDD", "OUTPUT_NET_EXISTS"),
        (dict(driver_pin_name="sink/A"), "eco", "i", "o", "INVALID_SOURCE_DRIVER"),
        (dict(downstream_pin_names=["sink/A", "sink:A"]), "eco", "i", "o", "INVALID_LOAD_PIN"),
        (dict(buffer_output_pin_name="Z"), "eco", "i", "o", "BUFFER_OUTPUT_PIN_MISMATCH"),
        (dict(candidate_location_x_dbu=True), "eco", "i", "o", "INVALID_COORDINATE"),
        (dict(segment_tree_depth=1.5), "eco", "i", "o", "INVALID_SEGMENT_FIELD"),
        (dict(segment_split_ratio=False), "eco", "i", "o", "INVALID_SEGMENT_FIELD"),
        (dict(metadata=object()), "eco", "i", "o", "INVALID_ACTION"),
    ]:
        result = db.validate_buffer_insert(
            action | changes, instance, upstream, downstream, liberty_files=[lib]
        )
        assert (result["ok"], result["code"], bool(result["reason"])) == (
            code == "OK",
            code,
            code != "OK",
        )
        assert before == (db.revision, _export_def(db, tmp_path), db.net_pin_names("mid"))

    assert db.net_pin_names("in") == [("driver", "A"), ("", "IN")]
    assert db.net_pin_names("in", formatted=True) == ["driver/A", "PIN/IN"]
    assert db.create_net("o", "SIGNAL") and not db.create_net("o")
    assert db.create_inst("eco", "BUF", 120, 0, "N", status="PLACED")
    assert not db.create_inst("eco", "BUF")
    for inst, pin, net in [
        ("", "IN", "empty"),
        ("eco", "A", "empty"),
        ("eco", "Y", "o"),
        ("driver", "A", "o"),
    ]:
        assert db.connect_pin_to_net(inst, pin, net)
    assert db.net_pin_names("empty") == [("eco", "A"), ("", "IN")]
    assert db.net_pin_names("o") == [("eco", "Y"), ("driver", "A")]
    assert not db.net_pin_names("in")
    assert db.connect_pin_to_net("PIN", "IN", "in")
    assert db.connect_pin_to_net("driver", "A", "in")
    assert db.delete_inst("eco") and not db.delete_inst("eco")
    assert not db.net_pin_names("empty") and not db.net_pin_names("o")
    assert db.delete_net("o") and not db.delete_net("o")
    assert _export_def(db, tmp_path) == before[1]


def test_buffer_master_pins_and_batch_atomicity(tmp_path):
    db = _buffer_design(tmp_path)
    session = _buffer_session(db, tmp_path, timing_model_only=True, work_dir=str(tmp_path))
    timing = session.refresh_timing()
    assert dict(zip(timing.flat_libcell_names, timing.buffer_master_pins, strict=True)) == {
        "BUF": ("A", "Y"),
        "BUF_X2": ("A", "Y"),
    }
    assert session.validate_buffer_insert(_eco_action(), "eco", "i", "o") == {
        "ok": True,
        "code": "OK",
        "reason": "",
    }
    first = dict(
        action_id="a",
        source_net="mid",
        instance_name="a",
        net_name="a_out",
        master="BUF",
        sink_pins=["sink:A"],
        x=0,
        y=0,
        buffer_input_pin_name=None,
        buffer_output_pin_name=None,
    )
    second = dict(first, action_id="b", instance_name="b", net_name="b_out", sink_pins=["fixed:A"])
    valid = dict(buffer_input_pin_name="A", buffer_output_pin_name="Y")
    rejected = [
        dict(buffer_input_pin_name=i, buffer_output_pin_name=o)
        for i, o in [
            ("A", None),
            (None, "Y"),
            (" ", "Y"),
            ("A", 1),
            ("Y", "A"),
            ("A", "A"),
            ("A", "Z"),
        ]
    ]

    def apply(actions):
        return session.apply_buffer_actions(actions, session.buffer_action_digest(actions))

    before = db.revision, _export_def(db, tmp_path)
    for fields in [*rejected, {"x": True}, {"segment_parent_node_id": "x"}, {"bad": object()}]:
        with pytest.raises(ValueError):
            apply([first, second | fields])
        assert (db.revision, _export_def(db, tmp_path)) == before
    assert apply([first, second | valid]) == 2
    before = db.revision, _export_def(db, tmp_path)
    removal = dict(action_kind="buffer_remove", instance_name="b")
    for fields in rejected:
        with pytest.raises(ValueError):
            session.remove_buffer_actions(["a", removal | fields])
        assert (db.revision, _export_def(db, tmp_path)) == before
    assert session.remove_buffer_actions(["a", removal | valid]) == 2


@pytest.mark.parametrize("options", [{"extra_driver": "( spare Y )"}, {"direction": "INOUT"}])
def test_ambiguous_net_rejected_before_insertion(tmp_path, options):
    db = _buffer_design(tmp_path, **options)
    session = _buffer_session(db, tmp_path)
    before = db.revision
    action = _eco_action(net_name="out", driver_pin_name="sink/Y", downstream_pin_names=["OUT"])
    assert session.validate_buffer_insert(action, "b", "i", "o")["code"] == "INVALID_SOURCE_DRIVER"
    with pytest.raises(ValueError):
        _insert_buffers(session, 1, net="out", sinks=["OUT"])
    assert db.revision == before


def test_nonbuffer_pin_export_is_none(tmp_path):
    db = _buffer_design(tmp_path)
    liberty = _buffer_lib(tmp_path)
    liberty.write_text(liberty.read_text().replace('function : "A"', 'function : "!A"', 1))
    session = eccdb.PlaceSession(
        db, dict(liberty_paths=[str(liberty)], work_dir=str(tmp_path), timing_model_only=True)
    )
    table = session.refresh_timing()
    assert dict(zip(table.flat_libcell_names, table.buffer_master_pins, strict=True)) == {
        "BUF": None,
        "BUF_X2": ("A", "Y"),
    }
    verdict = session.validate_buffer_insert(_eco_action(), "b", "i", "o")
    assert verdict["code"] == "BUFFER_MASTER_NOT_NONINVERTING_BUFFER"


@pytest.mark.parametrize(
    ("original", "replacement", "code"),
    [
        ("cell (BUF)", "cell (ABSENT)", "BUFFER_MASTER_MISSING_LIBERTY"),
        ("pin (Y)", "pin (Z)", "BUFFER_MASTER_PIN_MISMATCH"),
        ("direction : output;", "direction : inout;", "BUFFER_MASTER_UNSUPPORTED_PORT"),
        ("direction : output;", 'direction : output; three_state : "A";', "BUFFER_MASTER_TRISTATE"),
        ('function : "A"', 'function : "1"', "BUFFER_MASTER_NOT_NONINVERTING_BUFFER"),
    ],
)
def test_buffer_liberty_rejection(tmp_path, original, replacement, code):
    db = _buffer_design(tmp_path)
    lib = _buffer_lib(tmp_path)
    lib.write_text(lib.read_text().replace(original, replacement, 1))
    verdict = db.validate_buffer_insert(_eco_action(), "eco", "i", "o", [lib])
    assert verdict["code"] == code

# SPDX-License-Identifier: MulanPSL-2.0
"""Exercise native worker patches against LEF, DEF and a reopened EDB."""

from pathlib import Path
from tempfile import TemporaryDirectory

from ecc_py import eccdb

LEF = """VERSION 5.8 ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
  MINWIDTH 0.08 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.05 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M2
LAYER V2
  TYPE CUT ;
  SPACING 0.05 ;
END V2
LAYER M3
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M3
VIA VIA12 DEFAULT
  LAYER M1 ;
    RECT -0.05 -0.05 0.05 0.05 ;
  LAYER V1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
  LAYER M2 ;
    RECT -0.05 -0.05 0.05 0.05 ;
END VIA12
VIARULE GEN12 GENERATE
  LAYER M1 ;
    ENCLOSURE 0.025 0.025 ;
  LAYER M2 ;
    ENCLOSURE 0.025 0.025 ;
  LAYER V1 ;
    RECT -0.025 -0.025 0.025 0.025 ;
    SPACING 0.1 BY 0.1 ;
END GEN12
MACRO CELL
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 1 ;
  PIN VDD
    DIRECTION INOUT ;
    USE POWER ;
    PORT
      LAYER M1 ;
      RECT 0.1 0.1 0.5 0.3 ;
    END
  END VDD
END CELL
END LIBRARY
"""

DEF = """VERSION 5.8 ;
DESIGN route ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
VIAS 1 ;
- LOCAL23 + RECT M2 ( -50 -50 ) ( 50 50 ) + RECT V2 ( -25 -25 ) ( 25 25 )
  + RECT M3 ( -50 -50 ) ( 50 50 ) ;
END VIAS
COMPONENTS 1 ;
- U CELL + PLACED ( 500 2800 ) N ;
END COMPONENTS
NETS 2 ;
- A + ROUTED M1 ( 1000 1000 ) ( 2000 1000 ) ( 2000 2000 ) ;
- B + FIXED M1 ( 5000 5000 ) ( 6000 5000 ) ;
END NETS
SPECIALNETS 3 ;
- STATIC + USE POWER
  + FIXED + VIA VIA12 N ( 6500 6500 )
  + ROUTED M1 100 ( 6000 6500 ) ( 7000 6500 )
  NEW M2 100 ( 6000 6500 ) ( 7000 6500 )
  NEW M1 0 ( 6200 6500 ) VIA12 ;
- ARRAY + USE POWER
  + ROUTED M1 0 ( 7000 8000 ) VIA12 N DO 2 BY 1 STEP 1000 0
  NEW M1 100 ( 7000 8000 ) ( 8000 8000 )
  NEW M2 100 ( 7000 8000 ) ( 7000 8500 )
  NEW M2 100 ( 8000 8000 ) ( 8000 8500 ) ;
- VDD ( * VDD ) + USE POWER + ROUTED M1 200 + SHAPE STRIPE ( 500 3000 ) ( 1500 3000 ) ;
END SPECIALNETS
END DESIGN
"""


def run(root: Path):
    lef, definition = root / "tech.lef", root / "source.def"
    lef.write_text(LEF)
    definition.write_text(DEF)
    db = eccdb.Database.open_lef_def([lef], definition)
    a, sibling = db.route_shapes("net", "A")
    assert a["bbox"] == [950, 950, 2050, 1050]
    assert a["points"] == [[1000, 1000], [2000, 1000]]
    assert a["width"] == 100 and a["status"] == "routed"
    assert db.info()["dbu_per_micron"] == 1000
    assert db.route_shapes("net", "B")[0]["protected"]
    original = root / "original.edb"
    db.write_binary(original)
    db = eccdb.Database.open_binary(original)
    assert db.route_shapes("net", "A") == [a, sibling]
    target = {"shape_id": a["shape_id"]}
    status = dict(domain="net", op="set_status", target=target, status="fixed")
    db.apply_route_patch([status])
    assert sibling in db.route_shapes("net", "A")
    (fixed,) = [s for s in db.route_shapes("net", "A") if s["protected"]]
    assert fixed["bbox"] == a["bbox"] and fixed["status"] == "fixed"
    ops = [
        dict(op="add_wire", domain="net", net="SIG", layer="M1", points=[[500, 7000], [1500, 7000]]),
        dict(op="move_wire", domain="net", target={"net": "SIG"}, dx=50, dy=-50),
        dict(op="resize_wire", domain="net", target={"net": "SIG"}, new_bbox=[500, 6900, 1700, 7000]),
        dict(op="resize_wire", domain="pdn", target={"net": "VDD"}, new_width=300),
        dict(op="add_via", domain="pdn", net="VDD", at=[800, 3500], from_layer="M1", to_layer="M2", rows=2, cols=3),
        dict(op="add_via", domain="net", net="SIG", at=[950, 8000], via_master="VIA12"),
        dict(op="move_via", domain="net", target={"net": "SIG"}, at=[950, 8500]),
    ]
    result = db.apply_route_patch(ops)
    assert result["applied_count"] == len(ops)
    assert result["modified_nets"] == ["SIG"] and result["modified_special_nets"] == ["VDD"]
    sig = db.route_shapes("net", "SIG")
    pdn = db.route_shapes("pdn", "VDD")
    assert sig[0]["bbox"] == [500, 6900, 1700, 7000] and sig[1]["at"] == [950, 8500]
    assert pdn[0]["shape"] == "stripe"
    assert pdn[0]["width"] == 300 and pdn[1]["rows"] == 2 and pdn[1]["cols"] == 3
    assert pdn[1]["bbox"] == [650, 3400, 950, 3600]
    saved = root / "edited.edb"
    db.write_binary(saved)
    reopened = eccdb.Database.open_binary(saved)
    for domain, name, shapes in (("net", "A", db.route_shapes("net", "A")), ("net", "SIG", sig), ("pdn", "VDD", pdn)):
        assert reopened.route_shapes(domain, name) == shapes
    exported = root / "edited.def"
    reopened.write_def(exported)
    imported = eccdb.Database.open_lef_def([lef], exported)
    for domain, name, shapes in (("net", "SIG", sig), ("pdn", "VDD", pdn)):
        assert [s["bbox"] for s in imported.route_shapes(domain, name)] == [s["bbox"] for s in shapes]
    reopened.apply_route_patch([
        dict(op="remove_via", domain="pdn", target={"net": "VDD", "layer": "M2"}),
        dict(op="remove_wire", domain="net", target={"net": "SIG"}),
    ])
    assert reopened.route_shapes("pdn", "VDD") == [pdn[0]]
    assert reopened.route_shapes("net", "SIG") == [sig[1]]

    def reject(op, message, snapshot=original):
        # An unsuccessful worker never publishes its private database.
        try:
            eccdb.Database.open_binary(snapshot).apply_route_patch(op if isinstance(op, list) else [op])
        except ValueError as exc:
            assert message in str(exc), str(exc)
        else:
            raise AssertionError(op)

    reject(dict(op="remove_wire", domain="net", target={"net": "B"}), "protected")
    reject(dict(op="move_wire", domain="net", target=target, dx=0, dy=0, new_points=a["points"]), "Conflicting")
    reject(dict(op="remove_wire", domain="net", target={"net": "A"}), "ambiguous")
    reject(dict(op="remove_wire", domain="pdn", target=target), "not_found")
    reject(dict(op="move_wire", domain="net", target=target, dx=0, dy=-400), "disconnect")
    reject(dict(op="move_wire", domain="pdn", target={"net": "VDD"}, dx=-600, dy=0), "DIEAREA")
    reject(dict(op="add_via", domain="pdn", net="VDD", at=[1000, 1000], via_master="VIA12"), "short")
    reject(dict(op="resize_wire", domain="net", target=target, new_width=150), "unsupported")

    reject(dict(op="remove_wire", domain="net", target={**target, "net": "B"}), "not_found")
    reject(dict(op="remove_wire", domain="net", target={**target, "bbox": sibling["bbox"]}), "not_found")
    reject(dict(op="remove_wire", domain="net", target={"net": "A", "shape_id": 0}), "not_found")
    reject(dict(op="resize_wire", domain="net", target=target, new_bbox=[950, 900, 2050, 1100]), "unsupported")
    reject(dict(op="resize_wire", domain="pdn", target={"net": "VDD"}, new_width=70), "width")
    reject(dict(op="move_wire", domain="net", target=target, dx=2**31, dy=0), "range")
    reject(dict(op="move_wire", domain="net", target=target, dx=False, dy=0), "integer")
    reject(dict(op="add_wire", domain="net", net="SIG", layer="M1", points=[[600, 3000], [1000, 3000]]), "short")
    reject(dict(op="add_via", domain="net", net="SIG", at=[950, 8500], via_master="MISSING"), "not_found")
    reject(dict(op="add_wire", domain="net", net="SIG", layer="M1", points=[[500, 7000], [500, 7000]]), "nonzero")

    db = eccdb.Database.open_binary(original)
    # A wildcard pin VDD is electrically on the special net even when no
    # per-instance special_net has been materialized. Preserve this contact.
    reject(dict(op="move_wire", domain="pdn", target={"net": "VDD"}, dx=0, dy=500), "disconnect")
    db.apply_route_patch([
        status,
        {**status, "status": "cover"},
        {**status, "status": "routed"},
        dict(op="move_wire", domain="net", target=target, new_points=[[1050, 1000], [2000, 1000]]),
    ])
    assert sibling in db.route_shapes("net", "A")
    (moved,) = [s for s in db.route_shapes("net", "A") if s != sibling]
    assert moved["shape_id"] != a["shape_id"] and moved["points"][0] == [1050, 1000]

    # Two independent wire endpoints rely on a via. Removal alone must
    # fail, but replacing the via within the same batch preserves the path.
    sig = dict(domain="net", net="LINK")
    bottom = dict(**sig, op="add_wire", layer="M1", points=[[4000, 7000], [4500, 7000], [4500, 7500]])
    top = dict(**sig, op="add_wire", layer="M2", points=[[4500, 7500], [5000, 7500]])
    via = dict(**sig, op="add_via", at=[4500, 7500], from_layer="M2", to_layer="M1")
    reject([bottom, {**top, "net": "OTHER", "layer": "M1"}], "short")
    db.apply_route_patch([bottom, top, via])
    bridge = root / "bridge.edb"
    db.write_binary(bridge)
    remove = dict(domain="net", op="remove_via", target={"net": "LINK", "layer": "V1"})
    reject(remove, "disconnect", bridge)
    db.apply_route_patch([remove, {**via, "rows": 2, "cols": 3}])
    assert db.route_shapes("net", "LINK")[-1]["rows"] == 2

    # DO/BY instances do not electrically join one another. A cut array
    # inside one generated via has a continuous enclosure and is distinct.
    (placed,) = [s for s in db.route_shapes("pdn", "ARRAY") if s["kind"] == "via"]
    assert (placed["placement_rows"], placed["placement_cols"], placed["placement_step"]) == (1, 2, [1000, 0])
    assert (placed["rows"], placed["cols"]) == (1, 1)
    remove_bridge = dict(op="remove_wire", domain="pdn", target={"net": "ARRAY", "layer": "M1"})
    reject(remove_bridge, "disconnect")
    replacement = dict(
        op="add_wire", domain="pdn", net="ARRAY", layer="M1", points=[[7000, 8000], [7500, 8000], [8000, 8000]]
    )
    db.apply_route_patch([remove_bridge, replacement])

    # An adjacent layer pair may only have a DEF-local fixed definition.
    stack = dict(domain="net", net="STACK", op="add_via", at=[3000, 6000], from_layer="M3", to_layer="M1")
    db.apply_route_patch([stack])
    assert [v["via_master"] for v in db.route_shapes("net", "STACK")] == ["LOCAL23", "VIA12"]

    # A separate SPECIALNETS + VIA still connects the two faces after
    # removal of a redundant routed via on the same metal.
    db.apply_route_patch([dict(op="remove_via", domain="pdn", target={"net": "STATIC"})])

    # A diagonal on another layer cannot short newly added M1 metal.
    definition.write_text(DEF.replace("NETS 2 ;", "NETS 3 ;\n- DIAG + ROUTED M3 ( 3100 3200 ) ( 3500 3600 ) ;"))
    db = eccdb.Database.open_lef_def([lef], definition)
    db.apply_route_patch([dict(op="add_wire", domain="net", net="CROSS", layer="M1", points=[[3000, 3400], [3600, 3400]])])


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        run(Path(tmp))

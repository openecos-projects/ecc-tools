# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory
# Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

"""Exercise Python layout queries and native file round trips."""

from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch
from zlib import crc32

from ecc_py import eccdb as native

LEF = """VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.2 ;
  WIDTH 0.1 ;
END M1
MACRO INV
  CLASS CORE ;
  ORIGIN 0 0 ;
  SIZE 1 BY 2 ;
  PIN A
    DIRECTION INPUT ;
    USE SIGNAL ;
    PORT
      LAYER M1 ;
      RECT 0.1 0.1 0.4 0.3 ;
    END
  END A
END INV
END LIBRARY
"""

DEF = """VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN smoke ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 20000 20000 ) ;
COMPONENTS 1 ;
- U1 INV + PLACED ( 1000 2000 ) N ;
END COMPONENTS
PINS 1 ;
- IN + NET N + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -50 -50 ) ( 50 50 ) + PLACED ( 0 2000 ) N ;
END PINS
NETS 1 ;
- N ( PIN IN ) ( U1 A )
  + ROUTED M1 ( 0 2000 ) ( 1200 2000 ) ( 1200 2200 ) ;
END NETS
SPECIALNETS 2 ;
- VDD + USE POWER + FIXED + RECT M1 ( 100 100 ) ( 200 200 ) ;
- VSS + USE GROUND + FIXED + RECT M1 ( 300 300 ) ( 400 400 ) ;
END SPECIALNETS
END DESIGN
"""


def run(directory: Path) -> None:
    lef, definition = directory / "smoke.lef", directory / "smoke.def"
    lef.write_text(LEF)
    definition.write_text(DEF)
    database = native.Database.open_lef_def([str(lef)], str(definition))
    viewport = native.Rect(-100, -100, 21000, 21000)

    def check_layout(db):
        model = db.model()
        instances = model.list("instance").records
        assert [instance.name for instance in instances] == ["U1"]
        assert db.query_instances_in_rect(viewport) == [instances[0].id]
        assert db.routing.compact_wire_counts()["segments"] == 2
        supply, ground = model.find("net", "VDD"), model.find("net", "VSS")
        assert supply is not None and ground is not None
        supply_shape = model.list("shape", parent=supply).records[0]
        ground_shape = model.list("shape", parent=ground).records[0]
        assert supply_shape.id == ground_shape.id
        assert supply_shape.owner == supply.id
        assert ground_shape.owner == ground.id
        assert model.describe("shape", supply_shape.id) is None
        for shape, owner, expected in (
            (supply_shape, supply, (100, 100, 200, 200)),
            (ground_shape, ground, (300, 300, 400, 400)),
        ):
            reference = native.ModelObjectRef("shape", shape.id, owner=shape.owner)
            descriptor = model.describe(reference.kind, reference.id, owner=reference.owner)
            assert descriptor.parent.id == owner.id
            bounds = descriptor.bounds
            assert (bounds.ll_x, bounds.ll_y, bounds.ur_x, bounds.ur_y) == expected
        wire_shapes = [shape for shape in model.list_ids("shape") if shape.owner is None]
        assert len(wire_shapes) == 2
        assert model.describe(wire_shapes[0].kind, wire_shapes[0].id, owner=wire_shapes[0].owner) is not None

    check_layout(database)
    bundle = directory / "stage bundle.edb"
    thumbnail = directory / "stage thumbnail.png"
    database.write_binary(bundle, codec="none")
    with bundle.open("rb") as stream:
        header = stream.read(64)
    assert int.from_bytes(header[60:], "little") == crc32(header[:60])

    def render(args, *, env, check):
        assert args == ("viewer path", "--eccdb", bundle, "--write-thumbnail", thumbnail)
        assert env["ECOS_CHIP_VIEWER_CACHE_DIR"] == "" and "LD_LIBRARY_PATH" not in env
        assert check
        thumbnail.write_bytes(b"preview")

    with patch.dict("os.environ", ECOS_CHIP_VIEWER_BIN="viewer path"), patch("subprocess.run", side_effect=render) as viewer:
        database.render_thumbnail_png(thumbnail, 1024, 1024)
        assert thumbnail.read_bytes() == b"preview"
        thumbnail.unlink()
        bundle.unlink()
        try:
            database.render_thumbnail_png(thumbnail)
        except RuntimeError as error:
            assert "current v3 bundle" in str(error)
        else:
            raise AssertionError("missing staged bundle was accepted")
        viewer.assert_called_once()

    exported = directory / "roundtrip.def"
    database.write_def(str(exported))
    check_layout(native.Database.open_lef_def([str(lef)], str(exported)))
    binary = [str(directory / f"{kind}.bin") for kind in ("technology", "library", "design")]
    database.write_binary(*binary)
    check_layout(native.Database.open_binary(*binary))
    print("PASS: layout queries and DEF/binary round trips")



if __name__ == "__main__":
    with TemporaryDirectory(prefix="eccdb-service-bindings-") as path:
        run(Path(path))

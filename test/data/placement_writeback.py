from pathlib import Path

import numpy as np
from ecc_tools_bin import ecc_py


def write_placements(work_dir: Path, site: str, cell: str) -> dict[str, Path]:
    design = work_dir / "placement.def"
    # Both bottom coordinates round up by 2 DBU in float32. Rounding Y up
    # would also select the next row's orientation.
    design.write_text(f"""VERSION 5.8 ;
DESIGN placement ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 34321510 34450254 ) ( 34361510 34453854 ) ;
ROW bottom {site} 34321510 34450254 N DO 200 BY 1 STEP 200 0 ;
ROW top {site} 34321510 34452054 FS DO 200 BY 1 STEP 200 0 ;
COMPONENTS 3 ;
- first {cell} + UNPLACED ;
- anchor {cell} + FIXED ( 34341510 34450254 ) N ;
- second {cell} + UNPLACED ;
END COMPONENTS
PINS 0 ;
END PINS
NETS 0 ;
END NETS
END DESIGN
""")
    assert ecc_py.def_init(str(design))
    db = ecc_py.get_dmInst()
    ecc_py.pydb(db, 2, 2, False, False)
    xy = np.array([[34321510, 34450254], [34331510, 34452054]], dtype=np.int64)
    outputs = {}
    for label, coords in (("integer", xy), ("fractional", xy[::-1] + 0.75)):
        assert ecc_py.write_placement_back(db, coords[:, 0], coords[:, 1])
        outputs[label] = work_dir / f"{label}.def"
        assert ecc_py.def_save(str(outputs[label]))
    # An invalid second Y must leave the first instance untouched as well.
    for bad_y in (np.nan, np.inf, 2**31, -(2**31) - 1):
        with np.testing.assert_raises_regex(ValueError, "int32 DBU"):
            ecc_py.write_placement_back(db, xy[:, 0], [xy[0, 1], bad_y])
    outputs["rejected"] = work_dir / "rejected.def"
    assert ecc_py.def_save(str(outputs["rejected"]))
    return outputs

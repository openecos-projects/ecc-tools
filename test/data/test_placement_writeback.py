import re

from support import run_scenario


def test_write_placement_back_preserves_large_dbu_and_row_orientation(test_roots):
    result = run_scenario(test_roots, "placement_writeback", timeout=120)
    bottom = ("PLACED", "34321510", "34450254", "N")
    top = ("PLACED", "34331510", "34452054", "FS")
    for label, first, second in (
        ("integer", bottom, top),
        ("fractional", top, bottom),
        ("rejected", top, bottom),
    ):
        design = result.output_path(label).read_text()
        placements = re.findall(
            r"- (\w+) \S+ .*?\+ (PLACED|FIXED)\s*\(\s*(\d+)\s+(\d+)\s*\)\s+(\w+)",
            design,
        )
        assert sorted(placements) == [
            ("anchor", "FIXED", "34341510", "34450254", "N"),
            ("first", *first),
            ("second", *second),
        ]

#!/usr/bin/env python3
# SPDX-License-Identifier: MulanPSL-2.0
# Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

"""Load LEF/DEF through OpenDB and write OpenDB's normalized DEF."""

import argparse
from pathlib import Path

import odb


def write_master_geometry(master, path):
    def rectangle(owner, box):
        return f"{owner} {box.getTechLayer().getName()} {box.xMin()} {box.yMin()} {box.xMax()} {box.yMax()}"

    rows = [rectangle("OBS", box) for box in master.getObstructions()]
    for term in master.getMTerms():
        for index, port in enumerate(term.getMPins()):
            rows.extend(rectangle(f"PIN {term.getName()} {index}", box) for box in port.getGeometry())
    path.write_text("".join(f"{row}\n" for row in sorted(rows)), encoding="utf-8")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("input_def")
    parser.add_argument("output_def")
    parser.add_argument("lefs", nargs="+")
    parser.add_argument("--single-master-geometry", type=Path, help="Write the single-cell fixture's PORT and OBS rectangles in DBU")
    arguments = parser.parse_args()

    database = odb.dbDatabase.create()
    for lef in arguments.lefs:
        library = odb.read_lef(database, lef)
        if library is None:
            raise RuntimeError(f"OpenDB failed to import LEF: {lef}")

    technology = database.getTech()
    if technology is None:
        raise RuntimeError("OpenDB did not create a technology")

    chip = odb.read_def(technology, arguments.input_def)
    if chip is None or chip.getBlock() is None:
        raise RuntimeError("OpenDB did not create a design block")
    if not odb.write_def(chip.getBlock(), arguments.output_def):
        raise RuntimeError("OpenDB failed to write DEF")
    if arguments.single_master_geometry is not None:
        master, = library.getMasters()
        write_master_geometry(master, arguments.single_master_geometry)


if __name__ == "__main__":
    main()

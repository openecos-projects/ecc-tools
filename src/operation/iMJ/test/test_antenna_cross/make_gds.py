# ***************************************************************************************
# Copyright (c) 2023-2025 Peng Cheng Laboratory
# Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
# Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
#
# iEDA is licensed under Mulan PSL v2.
# You can use this software according to the terms and conditions of the Mulan PSL v2.
# You may obtain a copy of Mulan PSL v2 at:
# http://license.coscl.org.cn/MulanPSL2
#
# THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
# EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
# MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
#
# See the Mulan PSL v2 for more details.
# ***************************************************************************************
#
# make_gds.py -- build the cross-check GDS from the single LEF/DEF source of truth.
#
# Runs inside the KLayout binary (its bundled Python provides klayout.db and the
# LEF/DEF reader plugin):
#
#   klayout -b -r make_gds.py -rd tech=tech.lef -rd cells=cells.lef \
#           -rd def_file=case.def -rd map_file=lefdef.map -rd out=case.gds
#
# On top of the plain LEF/DEF import it injects two synthetic layers that the
# reference antenna deck needs and that LEF/GDS cannot carry natively:
#
#   * GATE layers 60/0, 61/0, 62/0: one per routing layer (M1..M3). For every pin
#     with an ANTENNAGATEAREA declaration the port rectangles are copied onto each
#     gate layer the declaration applies to (qualified LAYER -> that layer only,
#     unqualified -> every routing layer). The declared value therefore reaches the
#     deck as geometry with exactly the declared area (the fixtures keep declared
#     value == port rectangle area by construction).
#   * Label layer 100/0: one text per net carrying the DEF net name, placed at the
#     midpoint of the net's first routed segment, so the deck can name nets.

import os
import re
import shutil

import klayout.db as db

ROUTING_LAYERS = ["M1", "M2", "M3"]
GATE_LAYER_BASE = 60
LABEL_LAYER = (100, 0)
DBU_PER_UM = 1000


def parse_gate_pins(cells_path):
    """{macro: [(value, qualified_layer_or_None, [(x1,y1,x2,y2) in um]), ...]}"""
    with open(cells_path) as stream:
        text = stream.read()
    macros = {}
    for macro in re.finditer(r"MACRO\s+(\S+)\s+(.*?)\nEND\s+\1\b", text, re.S):
        name, body = macro.group(1), macro.group(2)
        pins = []
        for pin in re.finditer(r"PIN\s+(\S+)\s+(.*?)\n\s*END\s+\1\b", body, re.S):
            pin_body = pin.group(2)
            gate = re.search(r"ANTENNAGATEAREA\s+([0-9.]+)\s*(?:LAYER\s+(\S+))?\s*;", pin_body)
            if gate is None:
                continue
            value = float(gate.group(1))
            qualified = gate.group(2)
            port = re.search(r"PORT\s+LAYER\s+(\S+)\s*;", pin_body)
            port_layer = port.group(1) if port else None
            rects = [
                (float(a), float(b), float(c), float(d))
                for a, b, c, d in re.findall(
                    r"RECT\s+(-?[0-9.]+)\s+(-?[0-9.]+)\s+(-?[0-9.]+)\s+(-?[0-9.]+)\s*;",
                    pin_body,
                )
            ]
            pins.append((value, qualified, port_layer, rects))
        if pins:
            macros[name] = pins
    return macros


def parse_diff_areas(cells_path):
    """{macro: diff_area_um2} for pins carrying ANTENNADIFFAREA > 0."""
    with open(cells_path) as stream:
        text = stream.read()
    result = {}
    for macro in re.finditer(r"MACRO\s+(\S+)\s+(.*?)\nEND\s+\1\b", text, re.S):
        name, body = macro.group(1), macro.group(2)
        for diff in re.finditer(r"ANTENNADIFFAREA\s+([0-9.]+)\s*;", body):
            value = float(diff.group(1))
            if value > 0:
                result[name] = value
    return result


def parse_pin_rects(cells_path):
    """{macro: {pin: (layer, (x1, y1, x2, y2))}} for pins with a port rectangle."""
    with open(cells_path) as stream:
        text = stream.read()
    macros = {}
    for macro in re.finditer(r"MACRO\s+(\S+)\s+(.*?)\nEND\s+\1\b", text, re.S):
        name, body = macro.group(1), macro.group(2)
        pins = {}
        for pin in re.finditer(r"PIN\s+(\S+)\s+(.*?)\n\s*END\s+\1\b", body, re.S):
            pin_name, pin_body = pin.group(1), pin.group(2)
            port = re.search(
                r"PORT\s+LAYER\s+(\S+)\s*;\s*RECT\s+(-?[0-9.]+)\s+(-?[0-9.]+)"
                r"\s+(-?[0-9.]+)\s+(-?[0-9.]+)\s*;",
                pin_body,
            )
            if port:
                pins[pin_name] = (
                    port.group(1),
                    tuple(float(port.group(i)) for i in range(2, 6)),
                )
        if pins:
            macros[name] = pins
    return macros


def parse_def_components(def_path):
    """{instance: (macro, x_dbu, y_dbu)} for FIXED components (N orientation)."""
    with open(def_path) as stream:
        text = stream.read()
    section = re.search(r"COMPONENTS\s+\d+\s*;(.*?)\nEND COMPONENTS", text, re.S)
    if section is None:
        return {}
    components = {}
    for comp in re.finditer(
        r"^-\s+(\S+)\s+(\S+)\s+\+\s+FIXED\s+\(\s*(-?\d+)\s+(-?\d+)\s*\)\s+(\S+)\s*;",
        section.group(1),
        re.M,
    ):
        name, macro, x, y, orient = comp.groups()
        if orient != "N":
            raise RuntimeError(f"unsupported orientation {orient} for {name}")
        components[name] = (macro, int(x), int(y))
    return components


def parse_def_net_labels(def_path, cells_path):
    """[(net_name, layer_name, mx, my)] -- midpoint of each net's first segment.

    Nets without routed geometry (pin-to-pin connections) get a label at the
    centre of the first connected instance pin instead, so every net reaches the
    GDS with a name.
    """
    with open(def_path) as stream:
        text = stream.read()
    section = re.search(r"NETS\s+\d+\s*;(.*?)\nEND NETS", text, re.S)
    if section is None:
        return []
    pin_rects = parse_pin_rects(cells_path)
    components = parse_def_components(def_path)
    labels = []
    for net in re.finditer(r"^-\s+(\S+)\s+(.*?);", section.group(1), re.S | re.M):
        name, body = net.group(1), net.group(2)
        segment = re.search(
            r"(?:ROUTED|NEW)\s+(\S+)\s+\(\s*(-?\d+)\s+(-?\d+)\s*\)\s+\(\s*(-?\d+)\s+(-?\d+)\s*\)",
            body,
        )
        if segment is not None:
            x1, y1, x2, y2 = (int(segment.group(i)) for i in range(2, 6))
            labels.append((name, segment.group(1), (x1 + x2) // 2, (y1 + y2) // 2))
            continue
        connection = re.search(r"\(\s*(\S+)\s+(\S+)\s*\)", body)
        if connection is None:
            raise RuntimeError(f"net {name} has neither routing nor connections")
        instance, pin = connection.group(1), connection.group(2)
        if instance not in components:
            raise RuntimeError(f"net {name}: unknown instance {instance}")
        macro, px, py = components[instance]
        if macro not in pin_rects or pin not in pin_rects[macro]:
            raise RuntimeError(f"net {name}: no port rectangle for {instance}/{pin}")
        layer, (x1, y1, x2, y2) = pin_rects[macro][pin]
        labels.append(
            (name, layer, px + round((x1 + x2) * DBU_PER_UM / 2), py + round((y1 + y2) * DBU_PER_UM / 2))
        )
    return labels


def main():
    tech_path = os.path.abspath(str(tech))
    cells_path = os.path.abspath(str(cells))
    def_path = os.path.abspath(str(def_file))
    map_path = os.path.abspath(str(map_file))
    out_path = os.path.abspath(str(out))

    gate_pins = parse_gate_pins(cells_path)
    diff_areas = parse_diff_areas(cells_path)

    # The fixtures follow the repository's "*.def.in" naming (*.def is in
    # .gitignore), but KLayout identifies the DEF stream format by extension, so
    # feed the reader a ".def" copy next to the output GDS.
    if def_path.endswith(".def.in"):
        def_read_path = os.path.join(
            os.path.dirname(out_path), os.path.basename(def_path)[: -len(".in")]
        )
        shutil.copyfile(def_path, def_read_path)
    else:
        def_read_path = def_path
    net_labels = parse_def_net_labels(def_read_path, cells_path)

    layout = db.Layout()
    layout.dbu = 0.001

    options = db.LoadLayoutOptions()
    config = options.lefdef_config
    config.map_file = map_path
    config.lef_files = [tech_path, cells_path]
    layout.read(def_read_path, options)

    # Gate-area geometry: port rectangles of gate pins, one copy per gate layer the
    # declaration applies to. An unqualified declaration applies from the pin's port
    # layer upwards, a LAYER-qualified one from that layer upwards; injecting each
    # declaration exactly once keeps summing the gate layers <= L free of double
    # counting (reference_check.py relies on that).
    injected = 0
    for macro_name, pins in gate_pins.items():
        cell = layout.cell(macro_name)
        if cell is None:
            # The LEF/DEF reader imports only macros referenced by the DEF; unused
            # macros are never instantiated, so their gate geometry does not matter.
            continue
        for value, qualified, port_layer, rects in pins:
            target = qualified if qualified is not None else port_layer
            if target is None:
                raise RuntimeError(f"{macro_name}: gate pin without PORT LAYER")
            if target not in ROUTING_LAYERS:
                raise RuntimeError(f"unknown gate layer {target}")
            layer_indexes = [ROUTING_LAYERS.index(target)]
            for index in layer_indexes:
                layer = layout.layer(db.LayerInfo(GATE_LAYER_BASE + index, 0))
                for x1, y1, x2, y2 in rects:
                    box = db.Box(
                        round(x1 * DBU_PER_UM),
                        round(y1 * DBU_PER_UM),
                        round(x2 * DBU_PER_UM),
                        round(y2 * DBU_PER_UM),
                    )
                    # Scale the declared value onto the rectangle: fixtures keep
                    # declared value == rectangle area, so a mismatch is a fixture bug.
                    area_um2 = box.area() / (DBU_PER_UM * DBU_PER_UM)
                    if abs(area_um2 - value) > 1e-9:
                        raise RuntimeError(
                            f"{macro_name}: declared gate area {value} != port area {area_um2}"
                        )
                    cell.shapes(layer).insert(box)
                    injected += 1

    # Diffusion-area geometry: a rectangle of exactly the declared area inside the
    # driver pin, so the deck can read the net's diffusion area as `area(D)`.
    diff_layer = layout.layer(db.LayerInfo(65, 0))
    for macro_name, value in diff_areas.items():
        cell = layout.cell(macro_name)
        if cell is None:
            continue  # unused macro, not imported (see above)
        height = 1  # um; width scales with the declared area
        box = db.Box(0, 0, round(value * DBU_PER_UM), height * DBU_PER_UM)
        cell.shapes(diff_layer).insert(box)
        injected += 1

    # Keep exactly one top cell (the DEF design): unused LEF macros would
    # otherwise become additional tops and confuse the source selection. This runs
    # after the injections so every macro is still present while it is patched.
    macro_names = set()
    with open(cells_path) as stream:
        for macro in re.finditer(r"MACRO\s+(\S+)", stream.read()):
            macro_names.add(macro.group(1))
    for cell in list(layout.top_cells()):
        if cell.name in macro_names:
            layout.delete_cell(cell.cell_index())

    # Net-name labels on the label layer.
    top = layout.top_cell()
    if top is None:
        raise RuntimeError("no top cell after LEF/DEF import")
    label_layer = layout.layer(db.LayerInfo(*LABEL_LAYER))
    placed = 0
    for name, layer_name, mx, my in net_labels:
        if layer_name not in ROUTING_LAYERS:
            raise RuntimeError(f"net label on unexpected layer {layer_name}")
        top.shapes(label_layer).insert(db.Text(name, db.Trans(db.Vector(mx, my))))
        placed += 1

    layout.write(out_path)
    print(
        f"make_gds: {out_path} tops={top.name} gates={injected} labels={placed} "
        f"layers={[str(layout.get_info(i)) for i in layout.layer_indexes()]}"
    )


main()

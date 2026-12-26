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
# reference_check.py -- KLayout-based reference antenna checker for the iMJ cross-check.
#
# Runs inside the KLayout binary:
#
#   klayout -b -r reference_check.py -rd gds=case.gds -rd tech=tech.lef \
#           -rd map=lefdef.map -rd out=ref.json
#
# The connectivity engine is KLayout's LayoutToNetlist (the same netter engine the
# KLayout DRC `antenna_check` is built on). On top of it this script implements the
# LEF 5.8 antenna ratio rules exactly as the cross-check fixtures declare them:
#
#   PAR/CAR     metal area / cumulative metal area over gate area. The LEF default
#               accumulates with the previous METAL layer only -- cut area joins the
#               cumulative numerator only under ANTENNACUMROUTINGPLUSCUT (confirmed
#               by the foundry Calibre deck, which chains metal and via
#               accumulations separately).
#   PSR/CSR     (union perimeter x thickness) / cumulative side-wall area over gate.
#   CutPAR/CutCAR  cut area / cumulative cut area (cut layers only) over gate.
#   Diff*       when the net carries diffusion area (> 0) and the layer declares a
#               diffusion-qualified threshold (e.g. ANTENNADIFFAREARATIO PWL), that
#               threshold replaces the plain one and the violation type is the Diff
#               variant; otherwise the plain rule applies.
#   minusDiff   LEF 5.8 Appendix C ("Process Antenna Model Example"): the
#               minusDiffFactor is subtracted inside each layer's PAR term and the
#               running cumulative is truncated to zero at every step of the chain:
#                 CAR(V2,G1) = PAR(V2,G1) + CAR(M2,G1) = -16.0 + 0 = -16.0
#                 CAR(M3,G1) = PAR(M3,G1) + CAR(V2,G1) = -11.67 + 0, truncate to 0
#   gate(L)     sum of ANTENNAGATEAREA applying to routing layers <= L: unqualified
#               declarations apply to every routing layer, LAYER-qualified ones to
#               their layer and above. Nets with zero gate area are not checked.
#   diff(net)   sum of ANTENNADIFFAREA on the net (injected as geometry on 65/0 by
#               make_gds.py).
#
# Ratios are compared strictly greater-than: equality with the threshold is not a
# violation (LEF semantics). Rows use the iMJ antenna_violations.json schema so both
# outputs can be diffed row by row by run_cross_check.py.

import json
import os
import re

import klayout.db as db

GATE_LAYER_BASE = 60
DIFF_LAYER = (65, 0)
LABEL_LAYER = (100, 0)
DBU_PER_UM = 1000.0


# --------------------------------------------------------------------------
# LEF rule parsing
# --------------------------------------------------------------------------

def parse_pwl(text):
    """'PWL ( ( 0 3 ) ( 4 11 ) )' -> [(0.0, 3.0), (4.0, 11.0)]"""
    return [
        (float(x), float(y))
        for x, y in re.findall(r"\(\s*(-?[0-9.eE]+)\s+(-?[0-9.eE]+)\s*\)", text)
    ]


def pwl_value(points, x):
    if x <= points[0][0]:
        return points[0][1]
    if x >= points[-1][0]:
        return points[-1][1]
    for (x0, y0), (x1, y1) in zip(points, points[1:]):
        if x0 <= x <= x1:
            if x1 == x0:
                return y1
            return y0 + (x - x0) * (y1 - y0) / (x1 - x0)
    return points[-1][1]


def parse_tech(path):
    """Ordered layer antenna rules from a tech LEF (ROUTING and CUT layers only)."""
    with open(path) as stream:
        text = stream.read()
    layers = []
    keywords = [
        ("area_ratio", "ANTENNAAREARATIO"),
        ("cum_area_ratio", "ANTENNACUMAREARATIO"),
        ("side_area_ratio", "ANTENNASIDEAREARATIO"),
        ("cum_side_area_ratio", "ANTENNACUMSIDEAREARATIO"),
        ("diff_area_ratio", "ANTENNADIFFAREARATIO"),
        ("cum_diff_area_ratio", "ANTENNACUMDIFFAREARATIO"),
        ("diff_side_area_ratio", "ANTENNADIFFSIDEAREARATIO"),
        ("cum_diff_side_area_ratio", "ANTENNACUMDIFFSIDEAREARATIO"),
        ("minus_diff", "ANTENNAAREAMINUSDIFF"),
    ]
    for block in re.finditer(r"LAYER\s+(\S+)\s+(.*?)\nEND\s+\1\b", text, re.S):
        name, body = block.group(1), block.group(2)
        kind = re.search(r"TYPE\s+(\S+)\s*;", body)
        if kind is None or kind.group(1) not in ("ROUTING", "CUT"):
            continue
        rule = {key: None for key, _ in keywords}
        rule.update({"name": name, "type": kind.group(1), "thickness": 0.0})
        thickness = re.search(r"THICKNESS\s+([0-9.]+)\s*;", body)
        if thickness:
            rule["thickness"] = float(thickness.group(1))
        for key, keyword in keywords:
            match = re.search(keyword + r"\s+(PWL\s*\([^;]*\)|[0-9.]+)\s*;", body)
            if match:
                value = match.group(1)
                rule[key] = parse_pwl(value) if value.startswith("PWL") else float(value)
        rule["cum_routing_plus_cut"] = bool(
            re.search(r"ANTENNACUMROUTINGPLUSCUT\s+TRUE\s*;", body)
        )
        if rule["minus_diff"] is None:
            rule["minus_diff"] = 0.0  # absent ANTENNAAREAMINUSDIFF subtracts nothing
        layers.append(rule)
    return layers


def parse_gds_map(path):
    """lefdef.map -> {lef_layer_name: (gds_layer, gds_datatype)}"""
    mapping = {}
    with open(path) as stream:
        for line in stream:
            parts = line.split()
            if len(parts) >= 3 and parts[0] != "DIEAREA":
                mapping[parts[0]] = (int(parts[-2]), int(parts[-1]))
    return mapping


def threshold_value(rule_value, diff=None):
    """Rule value -> numeric threshold (PWL evaluated at the net's diffusion area)."""
    if rule_value is None:
        return None
    if isinstance(rule_value, list):
        if diff is None:
            return None
        return pwl_value(rule_value, diff)
    return rule_value


# --------------------------------------------------------------------------
# Net extraction (KLayout LayoutToNetlist / DRC netter engine)
# --------------------------------------------------------------------------

def build_netter(layout, layers, gds_map):
    top = layout.top_cell()
    if top is None:
        raise RuntimeError("no top cell")
    l2n = db.LayoutToNetlist(db.RecursiveShapeIterator(layout, top, []))

    regions = {}
    for rule in layers:
        gds_layer, datatype = gds_map[rule["name"]]
        region = l2n.make_layer(
            layout.layer(db.LayerInfo(gds_layer, datatype)), rule["name"]
        )
        regions[rule["name"]] = region
        l2n.connect(region)

    routing = [r["name"] for r in layers if r["type"] == "ROUTING"]
    gate_regions = []
    for index, name in enumerate(routing):
        region = l2n.make_layer(
            layout.layer(db.LayerInfo(GATE_LAYER_BASE + index, 0)), "GATE_" + name
        )
        gate_regions.append(region)
        l2n.connect(region)
        l2n.connect(region, regions[name])

    diff_region = l2n.make_layer(layout.layer(db.LayerInfo(*DIFF_LAYER)), "DIFF")
    l2n.connect(diff_region)
    l2n.connect(diff_region, regions[routing[0]])

    label_region = l2n.make_text_layer(
        layout.layer(db.LayerInfo(*LABEL_LAYER)), "NETLABEL"
    )
    for name in regions:
        l2n.connect(regions[name], label_region)

    previous = None
    for rule in layers:  # stack connectivity in tech-file order (M1, V1, M2, ...)
        current = regions[rule["name"]]
        if previous is not None:
            l2n.connect(previous, current)
        previous = current

    l2n.extract_netlist()
    circuit = l2n.netlist().circuit_by_name(top.name)
    if circuit is None:
        raise RuntimeError("no circuit extracted for " + top.name)
    return l2n, circuit, regions, gate_regions, diff_region


def collect_facts(l2n, circuit, layers, regions, gate_regions, diff_region):
    """{net_name: {metal: {layer: um2}, side: {layer: um2}, cut: {...},
                   gate: {routing_layer: um2}, diff: um2}}"""
    facts = {}
    for net in circuit.each_net():
        facts[net.name] = {
            "net": net.name,
            "metal": {},
            "side": {},
            "cut": {},
            "gate": {},
            "diff": 0.0,
        }
    for rule in layers:
        name = rule["name"]
        for net in circuit.each_net():
            region = l2n.shapes_of_net(net, regions[name])
            area_um2 = region.area() / (DBU_PER_UM * DBU_PER_UM)
            if rule["type"] == "ROUTING":
                facts[net.name]["metal"][name] = area_um2
                side_um2 = (region.perimeter() / DBU_PER_UM) * rule["thickness"]
                facts[net.name]["side"][name] = side_um2
            else:
                facts[net.name]["cut"][name] = area_um2
    routing = [r["name"] for r in layers if r["type"] == "ROUTING"]
    for index, region in enumerate(gate_regions):
        for net in circuit.each_net():
            area_um2 = l2n.shapes_of_net(net, region).area() / (DBU_PER_UM * DBU_PER_UM)
            facts[net.name]["gate"][routing[index]] = area_um2
    for net in circuit.each_net():
        facts[net.name]["diff"] = (
            l2n.shapes_of_net(net, diff_region).area() / (DBU_PER_UM * DBU_PER_UM)
        )
    return facts


# --------------------------------------------------------------------------
# Rule evaluation along the tech stack order
# --------------------------------------------------------------------------

def evaluate(layers, all_facts):
    violations = []
    routing = [r["name"] for r in layers if r["type"] == "ROUTING"]

    cum_metal = 0.0
    cum_side = 0.0
    cum_cut = 0.0
    routing_index = -1
    routing_seen_before_cut = 0

    def emit(facts, layer, kind, ratio, threshold, gate, metal, side, cut):
        if threshold is None or gate <= 0:
            return
        if ratio > threshold:  # equality with the threshold is not a violation
            violations.append(
                {
                    "net": facts["net"],
                    "layer": layer,
                    "type": kind,
                    "ratio": ratio,
                    "threshold": threshold,
                    "gate_area": gate,
                    "diffusion_area": facts["diff"],
                    "metal_area": metal,
                    "side_area": side,
                    "cut_area": cut,
                }
            )

    per_net_cum = {
        name: {"metal": 0.0, "side": 0.0, "cut": 0.0} for name in all_facts
    }

    for rule in layers:
        name = rule["name"]
        if rule["type"] == "ROUTING":
            routing_index += 1
            routing_seen_before_cut += 1
            for net_name, facts in all_facts.items():
                metal = facts["metal"][name]
                side = facts["side"][name]
                if metal <= 0.0:
                    # No metal on this layer -> no plasma exposure -> no checks at
                    # this layer (cumulative numerators still carry lower layers
                    # forward through per_net_cum for the layers above).
                    continue
                per_net_cum[net_name]["side"] += side
                gate = sum(
                    facts["gate"][layer]
                    for layer in routing[: routing_index + 1]
                )
                diff = facts["diff"]
                minus = rule["minus_diff"] * diff
                # LEF 5.8 Appendix C: minusDiff is subtracted inside this layer's
                # PAR term and the running cumulative is truncated to zero at
                # every step (see the header of this file).
                per_net_cum[net_name]["metal"] = max(0.0, per_net_cum[net_name]["metal"] + (metal - minus))
                checks = [
                    ("PAR", max(0.0, metal - minus), "area_ratio", "diff_area_ratio"),
                    ("CAR", per_net_cum[net_name]["metal"], "cum_area_ratio", "cum_diff_area_ratio"),
                    ("PSR", side, "side_area_ratio", "diff_side_area_ratio"),
                    ("CSR", per_net_cum[net_name]["side"], "cum_side_area_ratio", "cum_diff_side_area_ratio"),
                ]
                for kind, numerator, plain_key, diff_key in checks:
                    ratio = numerator / gate if gate else 0.0
                    diff_rule = rule[diff_key]
                    if diff > 0 and diff_rule is not None:
                        emit(facts, name, "Diff" + kind, ratio,
                             threshold_value(diff_rule, diff), gate, metal, side, 0.0)
                    else:
                        emit(facts, name, kind, ratio,
                             threshold_value(rule[plain_key]), gate, metal, side, 0.0)
        else:
            for net_name, facts in all_facts.items():
                cut = facts["cut"][name]
                if cut <= 0.0:
                    # No cut on this layer -> no checks at this layer.
                    continue
                gate = sum(
                    facts["gate"][layer]
                    for layer in routing[:routing_seen_before_cut]
                )
                diff = facts["diff"]
                minus = rule["minus_diff"] * diff
                # LEF 5.8 Appendix C: minusDiff inside each PAR term, cumulative
                # chain truncated at every step (see the file header).
                par_cut = cut - minus
                per_net_cum[net_name]["cut"] = max(0.0, per_net_cum[net_name]["cut"] + par_cut)
                for kind, numerator, key in [
                    ("CutPAR", max(0.0, par_cut), "area_ratio"),
                    ("CutCAR", per_net_cum[net_name]["cut"], "cum_area_ratio"),
                ]:
                    ratio = numerator / gate if gate else 0.0
                    emit(facts, name, kind, ratio,
                         threshold_value(rule[key]), gate, 0.0, 0.0, cut)
    return violations


# --------------------------------------------------------------------------
# Driver
# --------------------------------------------------------------------------

def main():
    gds_path = os.path.abspath(str(gds))
    tech_path = os.path.abspath(str(tech))
    map_path = os.path.abspath(str(map_file))
    out_path = os.path.abspath(str(out))

    layers = parse_tech(tech_path)
    gds_map = parse_gds_map(map_path)

    layout = db.Layout()
    layout.read(gds_path)
    l2n, circuit, regions, gate_regions, diff_region = build_netter(
        layout, layers, gds_map
    )
    facts = collect_facts(l2n, circuit, layers, regions, gate_regions, diff_region)
    violations = evaluate(layers, facts)

    with open(out_path, "w") as stream:
        json.dump({"schema_version": 1, "violations": violations}, stream, indent=1)
    print(
        f"reference_check: {out_path} nets={len(facts)} violations={len(violations)}"
    )


main()

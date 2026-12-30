#include "FieldStackAdapter.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <stdexcept>

#include "ircx/process/Evaluator.hpp"

namespace ircx::field_solver {

namespace {

constexpr double kEps = 1e-9;

std::string stripMapComments(const std::string& raw)
{
  const std::size_t first = raw.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) {
    return {};
  }
  if (raw[first] == '*') {
    return {};
  }
  std::size_t cut = raw.find('#');
  const std::size_t cut_slash = raw.find("//");
  if (cut_slash != std::string::npos && (cut == std::string::npos || cut_slash < cut)) {
    cut = cut_slash;
  }
  return (cut == std::string::npos) ? raw : raw.substr(0, cut);
}

std::vector<sfs::DielectricLayer> buildDisjointPlanarSlabs(const std::vector<FieldDielectric>& raw_diels,
                                                           double max_conductor_z1,
                                                           double background_er)
{
  std::vector<double> z_breaks;
  z_breaks.reserve(raw_diels.size() * 2 + 2);
  double max_diel_z1 = 0.0;
  for (const auto& d : raw_diels) {
    if (d.z1 > d.z0 + kEps) {
      z_breaks.push_back(d.z0);
      z_breaks.push_back(d.z1);
      max_diel_z1 = std::max(max_diel_z1, d.z1);
    }
  }

  // If uppermost metal (e.g. RDL) extends above top passivation into air/background_er,
  // append an explicit background slab so FRW SpatialIndex3D registers the top refraction interface.
  const double top_needed = std::max(max_diel_z1, max_conductor_z1 > max_diel_z1 + kEps ? max_conductor_z1 + 5.0 : max_diel_z1);
  if (top_needed > max_diel_z1 + kEps) {
    z_breaks.push_back(max_diel_z1);
    z_breaks.push_back(top_needed);
  }

  std::sort(z_breaks.begin(), z_breaks.end());
  std::vector<double> unique_z;
  unique_z.reserve(z_breaks.size());
  for (double z : z_breaks) {
    if (unique_z.empty() || z - unique_z.back() > kEps) {
      unique_z.push_back(z);
    }
  }

  std::vector<sfs::DielectricLayer> slabs;
  if (unique_z.size() < 2) {
    return slabs;
  }

  slabs.reserve(unique_z.size());
  for (std::size_t i = 0; i + 1 < unique_z.size(); ++i) {
    const double za = unique_z[i];
    const double zb = unique_z[i + 1];
    if (zb <= za + kEps) {
      continue;
    }
    const double zm = 0.5 * (za + zb);

    // When a thin liner (e.g. ILD1a [0.32, 0.355]) and a MEASURED_FROM bulk oxide (e.g. ILD1b1 [0.32, 0.63])
    // overlap, select the narrowest (most specific) enclosing dielectric layer; break ties by bottom-to-top order.
    double chosen_er = background_er;
    double best_span = std::numeric_limits<double>::infinity();
    for (const auto& d : raw_diels) {
      if (d.z1 <= d.z0 + kEps) {
        continue;
      }
      if (zm >= d.z0 - kEps && zm <= d.z1 + kEps) {
        const double span = d.z1 - d.z0;
        if (span < best_span - kEps) {
          best_span = span;
          chosen_er = d.er;
        }
      }
    }

    if (!slabs.empty() && std::abs(za - slabs.back().z1) <= kEps && std::abs(chosen_er - slabs.back().er) <= 1e-7) {
      slabs.back().z1 = zb;
    } else {
      slabs.emplace_back(za, zb, chosen_er);
    }
  }
  return slabs;
}

}  // namespace

StandaloneLayerMap FieldStackAdapter::readLayerMapFile(const std::string& map_file_path)
{
  std::ifstream in(map_file_path);
  if (!in) {
    throw std::runtime_error("FieldStackAdapter: cannot open layer map file: " + map_file_path);
  }

  static const std::set<std::string> kSections{"conducting_layers", "via_layers", "marker_layers", "remove_layers"};

  StandaloneLayerMap out;
  bool active = true;
  std::size_t line_no = 0;
  for (std::string raw; std::getline(in, raw);) {
    ++line_no;
    const std::string cleaned = stripMapComments(raw);
    std::istringstream iss(cleaned);
    std::string col1;
    std::string col2;
    std::string extra;
    if (!(iss >> col1)) {
      continue;
    }
    if (kSections.count(col1) != 0) {
      if (iss >> col2) {
        throw std::runtime_error(map_file_path + ":" + std::to_string(line_no) + ": unexpected token after section header");
      }
      active = (col1 == "conducting_layers" || col1 == "via_layers");
      continue;
    }
    if (!active) {
      continue;
    }
    if (!(iss >> col2) || (iss >> extra)) {
      throw std::runtime_error(map_file_path + ":" + std::to_string(line_no) + ": expected '<design_layer> <process_layer>'");
    }
    if (col1 == "SUBSTRATE" || col1 == "-") {
      throw std::runtime_error(map_file_path + ":" + std::to_string(line_no) + ": reserved design layer name: " + col1);
    }
    auto it_d = out.design_to_process.find(col1);
    if (it_d != out.design_to_process.end() && it_d->second != col2) {
      throw std::runtime_error(map_file_path + ":" + std::to_string(line_no) + ": conflicting mapping for design layer " + col1);
    }
    auto it_p = out.process_to_design.find(col2);
    if (it_p != out.process_to_design.end() && it_p->second != col1) {
      throw std::runtime_error(map_file_path + ":" + std::to_string(line_no) + ": ambiguous reverse mapping for process layer " + col2);
    }
    out.design_to_process[col1] = col2;
    out.process_to_design[col2] = col1;
  }
  return out;
}

std::string FieldStackAdapter::processFingerprint(const FieldStack& stack)
{
  // Length-prefix names and encode exact binary64 values in a locale-independent canonical order.
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out << std::hexfloat;
  const auto name = [&](const std::string& value) { out << value.size() << ':' << value << ' '; };
  name(stack.technology_name);
  out << stack.geometry_scale << ' ' << stack.background_er << ' ' << stack.gate_plane.has_value() << ' ';
  if (stack.gate_plane) {
    name(stack.gate_plane->process_name);
    out << stack.gate_plane->z0 << ' ' << stack.gate_plane->z1 << ' ';
  }
  out << stack.routing_layers.size() << ' ';
  for (const auto& layer : stack.routing_layers) {
    name(layer.process_name);
    out << layer.z0 << ' ' << layer.z1 << ' ' << layer.wmin << ' ' << layer.smin << ' '
        << layer.nominal_width << ' ' << layer.side_tangent << ' ' << layer.capacitive_etch << ' ';
  }
  out << stack.raw_dielectrics.size() << ' ';
  for (const auto& slab : stack.raw_dielectrics) {
    name(slab.name);
    out << slab.z0 << ' ' << slab.z1 << ' ' << slab.er << ' ';
  }
  out << stack.dielectric_layers.size() << ' ';
  for (const auto& slab : stack.dielectric_layers) out << slab.z0 << ' ' << slab.z1 << ' ' << slab.er << ' ';
  return out.str();
}

FieldStack FieldStackAdapter::buildFromLayerTable(const itf::Technology& tech, LayerTable& layer_table)
{
  StandaloneLayerMap map_adapter;
  map_adapter.design_to_process = layer_table.get_design_name_to_process_name_map();
  map_adapter.process_to_design = layer_table.get_process_name_to_design_name_map();

  FieldStack stack = build(tech, map_adapter.process_to_design.empty() ? nullptr : &map_adapter);
  const auto& design_to_idx = layer_table.get_design_name_to_idx_map();
  for (auto& rl : stack.routing_layers) {
    if (auto it = design_to_idx.find(rl.design_name); it != design_to_idx.end()) {
      rl.design_layer_idx = it->second;
    }
  }
  for (auto& vl : stack.via_layers) {
    if (auto it = design_to_idx.find(vl.design_name); it != design_to_idx.end()) {
      vl.design_layer_idx = it->second;
    }
  }
  return stack;
}

FieldStack FieldStackAdapter::build(const itf::Technology& tech, const StandaloneLayerMap* layer_map)
{
  using process::CapacitanceScope;
  const auto validateCapacitance = [&](CapacitanceScope scope, itf::EvaluationStage stage = itf::EvaluationStage::kExtraction) {
    return process::validateProcessEvaluation(tech, itf::EffectDomain::kCapacitance, stage, scope);
  };
  if (auto status = validateCapacitance(CapacitanceScope::kWiresOnly, itf::EvaluationStage::kNominalStack); !status)
    throw std::runtime_error("FieldStackAdapter: " + status.error);
  if (!tech.stack)
    throw std::runtime_error("FieldStackAdapter: no nominal stack in " + tech.source_name);

  FieldStack stack;
  if (auto status = validateCapacitance(CapacitanceScope::kWiresOnly); !status)
    stack.capacitance_issue = std::move(status.error);
  if (auto status = validateCapacitance(CapacitanceScope::kViasOnly); !status)
    stack.via_capacitance_issue = std::move(status.error);
  if (auto status = process::validateProcessEvaluation(tech, itf::EffectDomain::kResistance); !status)
    stack.resistance_issue = std::move(status.error);
  stack.technology_name = tech.globals.technology;
  stack.nominal_temperature_c = tech.globals.temperature_c;
  stack.geometry_scale = tech.globals.half_node_scale;
  stack.background_er = tech.globals.background_er;
  if (!std::isfinite(stack.geometry_scale) || stack.geometry_scale <= 0.0)
    throw std::runtime_error("FieldStackAdapter: invalid HALF_NODE_SCALE_FACTOR");

  const auto& nominal = *tech.stack;
  // The raw slab sequence determines both overlap priority and process identity.
  for (const auto slot : nominal.dielectric_deposition_order) {
    const auto& span = nominal.dielectrics.at(slot);
    const auto& film = tech.dielectrics.at(span.index);
    if (!film.is_conformal && film.thickness > kEps)
      stack.raw_dielectrics.push_back({film.name, span.z0, span.z1, film.er});
  }

  double max_routing_z1 = 0.0;
  for (const auto& span : nominal.conductors) {
    const auto& conductor = tech.conductors.at(span.index);
    if (conductor.layer_type != itf::LayerType::kRouting) {
      if (conductor.layer_type == itf::LayerType::kGate && !stack.gate_plane)
        stack.gate_plane = FieldReferencePlane{conductor.name, span.z0, span.z1};
      continue;
    }
    FieldLayer layer;
    layer.design_name = conductor.name;
    if (layer_map) {
      const auto it = layer_map->process_to_design.find(conductor.name);
      if (it == layer_map->process_to_design.end())
        throw std::runtime_error("FieldStackAdapter: layer map missing routing conductor '" + conductor.name + "'");
      layer.design_name = it->second;
    }
    layer.process_name = conductor.name;
    layer.wmin = conductor.wmin;
    layer.smin = conductor.smin;
    layer.nominal_width = conductor.wmin;
    layer.z0 = span.z0;
    layer.z1 = span.z1;
    layer.side_tangent = conductor.side_tangent;
    layer.capacitive_etch = conductor.etch + conductor.capacitive_only_etch;
    layer.resistive_etch = conductor.etch + conductor.resistive_only_etch;
    if (conductor.sheet_resistance > 0.0) {
      layer.r_sheet_ohm = conductor.sheet_resistance;
    } else if (conductor.resistivity > 0.0 && layer.thickness() > 0.0) {
      layer.r_sheet_ohm = conductor.resistivity / layer.thickness();
    } else if (layer.wmin > 0.0) {
      if (auto value = conductor.sheet_resistance_by_width.query(layer.wmin); value && *value > 0.0)
        layer.r_sheet_ohm = *value;
    }
    if (process::findEvaluationIssue(conductor.evaluation_issues, itf::EffectDomain::kResistance))
      layer.r_sheet_ohm.reset();
    process::queryConductorTmprCoeff(conductor, layer.wmin, layer.crt1, layer.crt2);
    max_routing_z1 = std::max(max_routing_z1, layer.z1);
    stack.routing_layers.push_back(std::move(layer));
  }
  if (stack.routing_layers.empty())
    throw std::runtime_error("FieldStackAdapter: no routing conductors found in process technology");

  for (const auto& span : nominal.vias) {
    const auto& via = tech.vias.at(span.index);
    FieldViaLayer layer;
    layer.process_name = via.name;
    layer.lower_process_name = span.lower_layer;
    layer.upper_process_name = span.upper_layer;
    layer.z0 = span.z0;
    layer.z1 = std::max(span.z1, span.z0 + 1e-4);
    layer.area_um2 = via.area;
    if (via.resistance > 0.0) {
      layer.r_via_ohm = via.resistance;
    } else if (via.area > 0.0) {
      if (auto value = via.resistance_by_area.queryReciprocal(via.area); value && *value > 0.0)
        layer.r_via_ohm = *value;
    }
    if (process::findEvaluationIssue(via.evaluation_issues, itf::EffectDomain::kResistance))
      layer.r_via_ohm.reset();
    process::queryViaTmprCoeff(via, via.area, layer.crt1, layer.crt2);
    layer.is_inter_routing = stack.findRoutingByProcessName(span.lower_layer) && stack.findRoutingByProcessName(span.upper_layer);
    layer.design_name = via.name;
    if (layer_map) {
      const auto it = layer_map->process_to_design.find(via.name);
      layer.mapped_in_design = it != layer_map->process_to_design.end();
      if (layer.mapped_in_design) layer.design_name = it->second;
    }
    if (layer.mapped_in_design || layer.is_inter_routing) stack.via_layers.push_back(std::move(layer));
  }

  stack.dielectric_layers = buildDisjointPlanarSlabs(stack.raw_dielectrics, max_routing_z1, stack.background_er);
  if (stack.dielectric_layers.empty()) {
    throw std::runtime_error("FieldStackAdapter: process file '" + tech.source_name +
                             "' contains no valid DIELECTRIC stack required for field solving");
  }

  return stack;
}

}  // namespace ircx::field_solver

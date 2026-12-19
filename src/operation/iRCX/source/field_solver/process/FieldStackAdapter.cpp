#include "FieldStackAdapter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

namespace ircx::field_solver {

namespace {

constexpr double kEps = 1e-9;

std::string toUpperAscii(std::string s)
{
  for (char& ch : s) {
    ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  }
  return s;
}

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

double convertLengthQuantityToUm(const ProcessQuantity& q, double default_length_scale_um)
{
  double factor = default_length_scale_um;
  if (!q.suffix.empty()) {
    static const std::map<std::string, double> kPrefixes{
        {"", 1.0},     {"t", 1e12},   {"g", 1e9},    {"M", 1e6},    {"me", 1e6},  {"k", 1e3},
        {"m", 1e-3},   {"u", 1e-6},   {"n", 1e-9},   {"p", 1e-12},  {"f", 1e-15}};
    std::string suffix = q.suffix;
    if (suffix == "micron") {
      factor = 1.0;
    } else if (suffix == "mil") {
      factor = 25.4;
    } else if (suffix == "inch") {
      factor = 25400.0;
    } else {
      if (!suffix.empty() && suffix.back() == 'm') {
        suffix.pop_back();
      }
      auto it = kPrefixes.find(suffix);
      if (it == kPrefixes.end()) {
        throw std::runtime_error("FieldStackAdapter: unsupported length unit suffix '" + q.suffix + "'");
      }
      factor = it->second * 1e6;
    }
  }
  const double out = q.value * factor;
  if (!std::isfinite(out)) {
    throw std::runtime_error("FieldStackAdapter: non-finite length quantity");
  }
  return out;
}

double resolveDefaultLengthScaleUm(const ProcessTechnology& tech)
{
  for (const auto& field : tech.properties) {
    if (toUpperAscii(field.key) != "UNITS") {
      continue;
    }
    for (const auto& child : field.children) {
      if (toUpperAscii(child.key) == "LENGTH" && !child.values.empty()) {
        const ProcessQuantity& q = child.values.front();
        if (q.suffix.empty()) {
          return q.value * 1e6;  // Unsuffixed UNITS LENGTH denotes meters
        }
        return convertLengthQuantityToUm(q, 1.0);
      }
    }
  }
  return 1.0;  // Default ITF unit is 1 micron
}

enum class RawItemKind
{
  kDielectric,
  kConductor
};

struct RawStackItem
{
  RawItemKind kind = RawItemKind::kDielectric;
  std::size_t decl_order = 0;
  std::string key_upper;
  std::string name;
  double thickness = 0.0;
  double er = 1.0;
  double wmin = 0.0;
  double smin = 0.0;
  std::optional<double> explicit_height;
  std::string measured_from;
  std::string layer_type;
  double z0 = 0.0;
  double z1 = 0.0;
  bool resolved = false;
};

bool detectTopToBottomOrder(const ProcessTechnology& tech, const std::vector<RawStackItem>& items)
{
  std::unordered_map<std::string, std::size_t> cond_order;
  bool uses_itf_keywords = false;
  bool has_explicit_height = false;

  for (const auto& item : items) {
    if (item.explicit_height.has_value()) {
      has_explicit_height = true;
    }
    if (item.key_upper == "CONDUCTOR") {
      uses_itf_keywords = true;
    }
    if (item.kind == RawItemKind::kConductor) {
      cond_order[item.name] = item.decl_order;
    }
  }

  if (has_explicit_height) {
    return false;
  }

  int top_to_bottom_votes = 0;
  int bottom_to_top_votes = 0;
  for (const auto& via : tech.vias) {
    auto it_lo = cond_order.find(via.get_from_layer_name());
    auto it_hi = cond_order.find(via.get_to_layer_name());
    if (it_lo != cond_order.end() && it_hi != cond_order.end()) {
      if (it_lo->second > it_hi->second) {
        ++top_to_bottom_votes;
      } else if (it_lo->second < it_hi->second) {
        ++bottom_to_top_votes;
      }
    }
  }

  if (top_to_bottom_votes > 0 || bottom_to_top_votes > 0) {
    return top_to_bottom_votes >= bottom_to_top_votes;
  }

  if (uses_itf_keywords && items.size() >= 2) {
    // ITF declares cross-section layers from top passivation down to bottom oxide on substrate.
    return items.back().kind == RawItemKind::kDielectric;
  }
  return false;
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

void FieldStackAdapter::applyWidthMapFile(const std::string& width_map_path, FieldStack& stack)
{
  std::ifstream in(width_map_path);
  if (!in) {
    throw std::runtime_error("FieldStackAdapter: cannot open width map file: " + width_map_path);
  }

  std::map<std::string, double> entries;
  std::size_t line_no = 0;
  for (std::string raw; std::getline(in, raw);) {
    ++line_no;
    const std::string cleaned = stripMapComments(raw);
    std::istringstream iss(cleaned);
    std::string layer_name;
    std::string extra;
    double width = 0.0;
    if (!(iss >> layer_name)) {
      continue;
    }
    if (!(iss >> width) || (iss >> extra) || !std::isfinite(width) || width <= 0.0 ||
        !entries.emplace(layer_name, width).second) {
      throw std::runtime_error(width_map_path + ":" + std::to_string(line_no) + ": invalid width map entry");
    }
  }

  std::set<std::string> consumed;
  for (auto& layer : stack.routing_layers) {
    if (auto it = entries.find(layer.design_name); it != entries.end()) {
      layer.nominal_width = it->second;
      consumed.insert(it->first);
    } else if (auto it_p = entries.find(layer.process_name); it_p != entries.end()) {
      layer.nominal_width = it_p->second;
      consumed.insert(it_p->first);
    } else {
      throw std::runtime_error("FieldStackAdapter: width map missing routing layer " + layer.design_name +
                               " (process: " + layer.process_name + ")");
    }
  }
  if (consumed.size() != entries.size()) {
    throw std::runtime_error("FieldStackAdapter: width map contains unknown or duplicate-alias layers");
  }
}

FieldStack FieldStackAdapter::buildFromLayerTable(const ProcessTechnology& tech, LayerTable& layer_table)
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

FieldStack FieldStackAdapter::build(const ProcessTechnology& tech, const StandaloneLayerMap* layer_map)
{
  FieldStack stack;
  stack.nominal_temperature_c = std::isfinite(tech.nominal_temperature) ? tech.nominal_temperature : 25.0;
  stack.geometry_scale = tech.geometry_scale;
  if (!std::isfinite(stack.geometry_scale) || stack.geometry_scale <= 0.0) {
    throw std::runtime_error("FieldStackAdapter: invalid HALF_NODE_SCALE_FACTOR");
  }

  const double len_scale_um = resolveDefaultLengthScaleUm(tech);

  std::unordered_map<std::string, const ProcessConductor*> norm_conductors;
  for (const auto& c : tech.conductors) {
    norm_conductors[c.get_layer_name()] = &c;
  }

  std::vector<RawStackItem> items;
  std::size_t order_counter = 0;

  for (const auto& prop : tech.properties) {
    const std::string key_u = toUpperAscii(prop.key);
    if (key_u == "TECHNOLOGY" && !prop.references.empty()) {
      stack.technology_name = prop.references.front();
      continue;
    }
    if ((key_u == "BACKGROUND_ER" || key_u == "AIR_ER") && !prop.values.empty()) {
      stack.background_er = prop.values.front().value;
      continue;
    }

    if (key_u == "DIELECTRIC") {
      RawStackItem item;
      item.kind = RawItemKind::kDielectric;
      item.decl_order = order_counter++;
      item.key_upper = key_u;
      item.name = prop.name;
      bool has_thickness = false;
      bool has_er = false;

      for (const auto& child : prop.children) {
        const std::string ck = toUpperAscii(child.key);
        if (ck == "THICKNESS" && !child.values.empty()) {
          item.thickness = convertLengthQuantityToUm(child.values.front(), len_scale_um);
          has_thickness = true;
        } else if ((ck == "ER" || ck == "CONSTANT" || ck == "EPSILON") && !child.values.empty()) {
          item.er = child.values.front().value;
          has_er = true;
        } else if ((ck == "MEASURED_FROM" || ck == "ABOVE") && !child.references.empty()) {
          item.measured_from = child.references.front();
        } else if (ck == "HEIGHT" && !child.values.empty()) {
          item.explicit_height = convertLengthQuantityToUm(child.values.front(), len_scale_um);
        }
      }

      if (!has_thickness || item.thickness < 0.0) {
        throw std::runtime_error("FieldStackAdapter: DIELECTRIC '" + item.name + "' missing valid THICKNESS >= 0");
      }
      if (!has_er || !std::isfinite(item.er) || item.er <= 0.0) {
        throw std::runtime_error("FieldStackAdapter: DIELECTRIC '" + item.name + "' missing valid ER > 0");
      }
      items.push_back(std::move(item));
    } else if (key_u == "CONDUCTOR" || key_u == "METAL") {
      RawStackItem item;
      item.kind = RawItemKind::kConductor;
      item.decl_order = order_counter++;
      item.key_upper = key_u;
      item.name = prop.name;

      auto it_nc = norm_conductors.find(prop.name);
      if (it_nc != norm_conductors.end()) {
        item.thickness = it_nc->second->get_thickness();
      }

      for (const auto& child : prop.children) {
        const std::string ck = toUpperAscii(child.key);
        if (ck == "THICKNESS" && !child.values.empty() && item.thickness <= 0.0) {
          item.thickness = convertLengthQuantityToUm(child.values.front(), len_scale_um);
        } else if ((ck == "WMIN" || ck == "MINWIDTH") && !child.values.empty()) {
          item.wmin = convertLengthQuantityToUm(child.values.front(), len_scale_um);
        } else if ((ck == "SMIN" || ck == "MINSPACE") && !child.values.empty()) {
          item.smin = convertLengthQuantityToUm(child.values.front(), len_scale_um);
        } else if ((ck == "MEASURED_FROM" || ck == "ABOVE") && !child.references.empty()) {
          item.measured_from = child.references.front();
        } else if (ck == "HEIGHT" && !child.values.empty()) {
          item.explicit_height = convertLengthQuantityToUm(child.values.front(), len_scale_um);
        } else if (ck == "LAYER_TYPE" && !child.references.empty()) {
          item.layer_type = toUpperAscii(child.references.front());
        }
      }

      if (item.thickness <= 0.0) {
        throw std::runtime_error("FieldStackAdapter: CONDUCTOR '" + item.name + "' must have THICKNESS > 0");
      }
      items.push_back(std::move(item));
    }
  }

  // Sort bottom-to-top if file declared cross-section top-to-bottom (ITF convention)
  if (detectTopToBottomOrder(tech, items)) {
    std::reverse(items.begin(), items.end());
  }

  std::unordered_map<std::string, std::size_t> name_to_item_idx;
  for (std::size_t i = 0; i < items.size(); ++i) {
    name_to_item_idx[items[i].name] = i;
  }

  const RawStackItem* last_diel = nullptr;
  for (auto& item : items) {
    if (item.kind == RawItemKind::kDielectric) {
      if (item.explicit_height.has_value()) {
        item.z0 = *item.explicit_height;
      } else if (!item.measured_from.empty()) {
        const std::string mf_upper = toUpperAscii(item.measured_from);
        if (mf_upper == "TOP_OF_CHIP") {
          item.z0 = (last_diel != nullptr) ? last_diel->z1 : 0.0;
        } else if (mf_upper == "SUBSTRATE") {
          item.z0 = 0.0;
        } else {
          auto it_ref = name_to_item_idx.find(item.measured_from);
          if (it_ref == name_to_item_idx.end() || !items[it_ref->second].resolved) {
            throw std::runtime_error("FieldStackAdapter: DIELECTRIC '" + item.name +
                                     "' references unresolved MEASURED_FROM layer '" + item.measured_from + "'");
          }
          item.z0 = items[it_ref->second].z1;
        }
      } else if (last_diel != nullptr) {
        item.z0 = last_diel->z1;
      } else {
        item.z0 = 0.0;
      }
      item.z1 = item.z0 + item.thickness;
      item.resolved = true;
      last_diel = &item;
    } else {
      if (item.explicit_height.has_value()) {
        item.z0 = *item.explicit_height;
      } else if (!item.measured_from.empty()) {
        const std::string mf_upper = toUpperAscii(item.measured_from);
        if (mf_upper == "SUBSTRATE") {
          item.z0 = 0.0;
        } else {
          auto it_ref = name_to_item_idx.find(item.measured_from);
          if (it_ref == name_to_item_idx.end() || !items[it_ref->second].resolved) {
            throw std::runtime_error("FieldStackAdapter: CONDUCTOR '" + item.name +
                                     "' references unresolved MEASURED_FROM layer '" + item.measured_from + "'");
          }
          item.z0 = items[it_ref->second].z1;
        }
      } else if (last_diel != nullptr) {
        item.z0 = last_diel->z1;
      } else {
        item.z0 = 0.0;
      }
      item.z1 = item.z0 + item.thickness;
      item.resolved = true;
    }
  }

  double max_routing_z1 = 0.0;
  for (const auto& item : items) {
    if (item.kind == RawItemKind::kDielectric) {
      if (item.thickness > kEps) {
        stack.raw_dielectrics.push_back({item.name, item.z0, item.z1, item.er});
      }
    } else {
      // Skip non-routing device layers such as GATE (NPOLY/PPOLY) and DIFFUSION (NDIFF/PDIFF),
      // while capturing the first resolved GATE conductor as an optional lower reference plane for M1.
      if (!item.layer_type.empty()) {
        if (item.layer_type == "GATE" && !stack.gate_plane.has_value()) {
          stack.gate_plane = FieldReferencePlane{item.name, item.z0, item.z1};
        }
        continue;
      }
      std::string design_name = item.name;
      if (layer_map != nullptr) {
        auto it_d = layer_map->process_to_design.find(item.name);
        if (it_d == layer_map->process_to_design.end()) {
          throw std::runtime_error("FieldStackAdapter: layer map missing routing conductor '" + item.name + "'");
        }
        design_name = it_d->second;
      }

      FieldLayer fl;
      fl.design_name = std::move(design_name);
      fl.process_name = item.name;
      fl.wmin = item.wmin;
      fl.smin = item.smin;
      fl.nominal_width = item.wmin;
      fl.z0 = item.z0;
      fl.z1 = item.z1;
      if (auto it_nc = norm_conductors.find(item.name); it_nc != norm_conductors.end()) {
        const ProcessConductor* nc = it_nc->second;
        fl.side_tangent = nc->get_side_tangent();
        fl.capacitive_etch = nc->get_etch() + nc->get_capacitive_only_etch();
        if (nc->get_sheet_resistance() > 0.0) {
          fl.r_sheet_ohm = nc->get_sheet_resistance();
        } else if (nc->get_resistivity() > 0.0 && fl.thickness() > 0.0) {
          fl.r_sheet_ohm = nc->get_resistivity() / fl.thickness();
        } else if (fl.wmin > 0.0) {
          if (auto r_w = nc->get_sheet_resistance_by_width_table().query(fl.wmin); r_w.has_value() && *r_w > 0.0) {
            fl.r_sheet_ohm = *r_w;
          }
        }
        nc->query_tmpr_coefficient(fl.wmin, fl.crt1, fl.crt2);
      }
      max_routing_z1 = std::max(max_routing_z1, fl.z1);
      stack.routing_layers.push_back(std::move(fl));
    }
  }

  if (stack.routing_layers.empty()) {
    throw std::runtime_error("FieldStackAdapter: no routing conductors found in process technology");
  }

  // Ensure routing layers are strictly ordered by bottom elevation z0 ascending
  std::stable_sort(stack.routing_layers.begin(), stack.routing_layers.end(),
                   [](const FieldLayer& a, const FieldLayer& b) { return a.z0 < b.z0; });

  // Resolve via elevations [z0, z1]
  for (const auto& via : tech.vias) {
    const std::string& lo_name = via.get_from_layer_name();
    const std::string& hi_name = via.get_to_layer_name();

    double vz0 = 0.0;
    if (toUpperAscii(lo_name) != "SUBSTRATE") {
      auto it_lo = name_to_item_idx.find(lo_name);
      if (it_lo == name_to_item_idx.end()) {
        continue;
      }
      vz0 = items[it_lo->second].z1;
    }
    auto it_hi = name_to_item_idx.find(hi_name);
    if (it_hi == name_to_item_idx.end()) {
      continue;
    }
    double vz1 = items[it_hi->second].z0;
    if (vz1 < vz0) {
      std::swap(vz0, vz1);
    }

    FieldViaLayer fvl;
    fvl.process_name = via.get_layer_name();
    fvl.lower_process_name = lo_name;
    fvl.upper_process_name = hi_name;
    fvl.z0 = vz0;
    fvl.z1 = std::max(vz1, vz0 + 1e-4);
    fvl.area_um2 = via.get_area();
    if (via.get_resistance() > 0.0) {
      fvl.r_via_ohm = via.get_resistance();
    } else if (fvl.area_um2 > 0.0) {
      if (auto r_a = via.get_resistance_by_area_table().query(fvl.area_um2); r_a.has_value() && *r_a > 0.0) {
        fvl.r_via_ohm = *r_a;
      }
    }
    via.query_tmpr_coefficient(fvl.area_um2, fvl.crt1, fvl.crt2);
    fvl.is_inter_routing =
        (stack.findRoutingByProcessName(lo_name) != nullptr && stack.findRoutingByProcessName(hi_name) != nullptr);

    if (layer_map != nullptr) {
      auto it_d = layer_map->process_to_design.find(via.get_layer_name());
      if (it_d == layer_map->process_to_design.end()) {
        fvl.mapped_in_design = false;
        fvl.design_name = via.get_layer_name();
      } else {
        fvl.mapped_in_design = true;
        fvl.design_name = it_d->second;
      }
    } else {
      fvl.mapped_in_design = true;
      fvl.design_name = via.get_layer_name();
    }

    if (fvl.mapped_in_design || fvl.is_inter_routing) {
      stack.via_layers.push_back(std::move(fvl));
    }
  }

  std::stable_sort(stack.via_layers.begin(), stack.via_layers.end(),
                   [](const FieldViaLayer& a, const FieldViaLayer& b) { return a.z0 < b.z0; });

  stack.dielectric_layers = buildDisjointPlanarSlabs(stack.raw_dielectrics, max_routing_z1, stack.background_er);
  if (stack.dielectric_layers.empty()) {
    throw std::runtime_error("FieldStackAdapter: process file '" + tech.source_name +
                             "' contains no valid DIELECTRIC stack required for field solving");
  }

  return stack;
}

}  // namespace ircx::field_solver

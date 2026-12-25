// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
//
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <algorithm>
#include <cctype>
#include <cmath>
#include <limits>
#include <optional>
#include <sstream>
#include <tuple>

#include "DataManager.hpp"
#include "FPInterface.hpp"
#include "IOCellPlacer.hpp"
#include "IdbOrientTransform.h"
#include "Logger.hpp"

namespace ifp {

namespace {

bool matchPattern(const std::string& value, const std::string& pattern)
{
  size_t value_idx = 0;
  size_t pattern_idx = 0;
  size_t star_idx = std::string::npos;
  size_t retry_idx = 0;
  while (value_idx < value.size()) {
    if (pattern_idx < pattern.size() && (pattern[pattern_idx] == '?' || pattern[pattern_idx] == value[value_idx])) {
      ++value_idx;
      ++pattern_idx;
    } else if (pattern_idx < pattern.size() && pattern[pattern_idx] == '*') {
      star_idx = pattern_idx++;
      retry_idx = value_idx;
    } else if (star_idx != std::string::npos) {
      pattern_idx = star_idx + 1;
      value_idx = ++retry_idx;
    } else {
      return false;
    }
  }
  while (pattern_idx < pattern.size() && pattern[pattern_idx] == '*') {
    ++pattern_idx;
  }
  return pattern_idx == pattern.size();
}

std::string resolvePowerNet(const Database& database, const std::vector<std::string>& patterns)
{
  std::set<std::string> matches;
  for (const auto& net : database.get_net_list()) {
    for (const auto& pattern : patterns) {
      if (matchPattern(net.get_name(), pattern)) {
        matches.insert(net.get_name());
      }
    }
  }
  if (matches.size() != 1) {
    FPLOG.error(Loc::current(), "IO power definition must match exactly one net; matched ", matches.size(), ".");
  }
  return *matches.begin();
}

std::string getPowerPrefix(const std::string& pin_name)
{
  std::string prefix = pin_name;
  while (!prefix.empty() && std::isdigit(static_cast<unsigned char>(prefix.back()))) {
    prefix.pop_back();
  }
  std::transform(prefix.begin(), prefix.end(), prefix.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return prefix;
}

// Canonical package order: VDD, VSS, VSSIO/VSSD, VDDIO/VDDD.  Unknown roles
// keep their relative definition order after the known ones.
int32_t powerRoleOrder(const std::string& role)
{
  if (role == "vdd") {
    return 0;
  }
  if (role == "vss") {
    return 1;
  }
  if (role == "vssio" || role == "vssd") {
    return 2;
  }
  if (role == "vddio" || role == "vddd") {
    return 3;
  }
  return 4;
}

struct Axis2D
{
  int32_t dx = 0;
  int32_t dy = 0;
  bool operator==(const Axis2D&) const = default;
};

struct LocalAxes
{
  Axis2D x;
  Axis2D y;
};

// Local +X and +Y unit vectors in die coordinates (matching IdbOrientTransform).
LocalAxes orientAxes(PlacementOrientation orient)
{
  switch (orient) {
    case PlacementOrientation::kN:
      return {{1, 0}, {0, 1}};
    case PlacementOrientation::kS:
      return {{-1, 0}, {0, -1}};
    case PlacementOrientation::kW:
      return {{0, 1}, {-1, 0}};
    case PlacementOrientation::kE:
      return {{0, -1}, {1, 0}};
    case PlacementOrientation::kFN:
      return {{-1, 0}, {0, 1}};
    case PlacementOrientation::kFS:
      return {{1, 0}, {0, -1}};
    case PlacementOrientation::kFW:
      return {{0, 1}, {1, 0}};
    case PlacementOrientation::kFE:
      return {{0, -1}, {-1, 0}};
    default:
      return {{0, 0}, {0, 0}};
  }
}

struct EmbeddedPort
{
  int32_t x = 0;
  int32_t y = 0;
  idb::IdbRect rect;
};

int64_t alignDown(int64_t value, int64_t step)
{
  return value - ((value % step + step) % step);
}

int64_t alignUp(int64_t value, int64_t step)
{
  return alignDown(value + step - 1, step);
}

std::optional<EmbeddedPort> buildEmbeddedPort(const idb::IdbRect& pad_rect, const RoutingLayer& layer, int32_t manufacture_grid)
{
  const int64_t min_w = std::max<int64_t>(1, layer.get_min_width());
  const int64_t max_w = std::max<int64_t>(0, layer.get_max_width());
  const int64_t min_area = std::max<int64_t>(0, layer.get_min_area());
  const int64_t snap = std::max<int64_t>(1, manufacture_grid);
  const int64_t bx0 = alignUp(pad_rect.get_low_x(), snap);
  const int64_t bx1 = alignDown(pad_rect.get_high_x(), snap);
  const int64_t by0 = alignUp(pad_rect.get_low_y(), snap);
  const int64_t by1 = alignDown(pad_rect.get_high_y(), snap);
  const int64_t avail_w = bx1 - bx0;
  const int64_t avail_h = by1 - by0;
  if (avail_w < min_w || avail_h < min_w) {
    return std::nullopt;
  }

  int64_t side = min_w;
  if (min_area > 0) {
    int64_t root = static_cast<int64_t>(std::sqrt(static_cast<long double>(min_area)));
    while (root * root < min_area) {
      ++root;
    }
    while (root > 0 && (root - 1) * (root - 1) >= min_area) {
      --root;
    }
    side = std::max(side, root);
  }
  if (max_w > 0 && side > max_w) {
    side = max_w;
  }
  side = alignUp(side, snap);
  if (max_w > 0 && side > max_w) {
    side = alignDown(max_w, snap);
  }
  if (side < min_w) {
    return std::nullopt;
  }
  const int64_t even_side = alignUp(side, 2 * snap);
  if (even_side <= avail_w && even_side <= avail_h && (max_w <= 0 || even_side <= max_w)) {
    side = even_side;
  }

  int64_t w = std::min(side, avail_w);
  int64_t h = std::min(side, avail_h);
  if (w * h < min_area) {
    auto grow
        = [snap, min_area](int64_t& dim, int64_t other, int64_t avail) { dim = std::min(avail, std::max(dim, alignUp((min_area - 1) / other + 1, snap))); };
    if (avail_w >= avail_h) {
      grow(w, h, avail_w);
      if (w * h < min_area) {
        grow(h, w, avail_h);
      }
    } else {
      grow(h, w, avail_h);
      if (w * h < min_area) {
        grow(w, h, avail_w);
      }
    }
  }
  const int64_t short_side = std::min(w, h);
  if (w <= 0 || h <= 0 || w > avail_w || h > avail_h || short_side < min_w || w * h < min_area || (max_w > 0 && short_side > max_w)) {
    return std::nullopt;
  }

  auto place_axis = [snap](int64_t lo, int64_t hi, int64_t span) {
    const int64_t ll = std::clamp(alignDown(lo + (hi - lo - span) / 2, snap), lo, hi - span);
    const int64_t ur = ll + span;
    const int64_t origin = std::clamp(alignDown(ll + span / 2, snap), ll, ur);
    return std::tuple<int32_t, int32_t, int32_t>(static_cast<int32_t>(origin), static_cast<int32_t>(ll), static_cast<int32_t>(ur));
  };
  const auto [cx, ll_x, ur_x] = place_axis(bx0, bx1, w);
  const auto [cy, ll_y, ur_y] = place_axis(by0, by1, h);
  return EmbeddedPort{cx, cy, idb::IdbRect(ll_x, ll_y, ur_x, ur_y)};
}

}  // namespace

const IOCellPlacer::IOCellPowerMember* IOCellPlacer::powerMember(const std::string& master) const
{
  for (const auto& member : _definition.power_members) {
    if (member.master_name == master) {
      return &member;
    }
  }
  return nullptr;
}

bool IOCellPlacer::isRingMaster(const std::string& master) const
{
  return std::ranges::any_of(_definition.ring_members, [&](const auto& member) { return member.master_name == master; });
}

bool IOCellPlacer::isGeneratedBondPad(const Instance& instance)
{
  return !instance.is_from_netlist() && instance.get_name().starts_with("IO_BOND_");
}

bool IOCellPlacer::isBondPadMaster(const std::string& master) const
{
  return _definition.bond_pads.masters.contains(master);
}

bool IOCellPlacer::isCorePGMaster(const std::string& master) const
{
  const auto* member = powerMember(master);
  if (member == nullptr || member->net_name.empty()) {
    return false;
  }
  if (!_config.pg_io_core_connect.nets.empty()) {
    return std::ranges::find(_config.pg_io_core_connect.nets, member->net_name) != _config.pg_io_core_connect.nets.end();
  }
  auto resolve_default_core = [&](const std::string& configured, bool want_power) -> std::string {
    if (!configured.empty()) {
      return configured;
    }
    const auto& db = FPDM.getDatabase();
    std::string single;
    for (const auto& net : db.get_net_list()) {
      const bool matches = want_power ? net.get_power() : net.get_ground();
      if (!matches) {
        continue;
      }
      if (!single.empty() && single != net.get_name()) {
        return {};
      }
      single = net.get_name();
    }
    return single;
  };
  const std::string pwr = resolve_default_core(_config.core_power_net, /*want_power=*/true);
  const std::string gnd = resolve_default_core(_config.core_ground_net, /*want_power=*/false);
  return (!pwr.empty() && member->net_name == pwr) || (!gnd.empty() && member->net_name == gnd);
}

bool IOCellPlacer::isCoreOrSourcePGMaster(const std::string& master) const
{
  if (isCorePGMaster(master)) {
    return true;
  }
  if (const auto* member = powerMember(master); member != nullptr && member->source.has_value()) {
    return true;
  }
  return std::ranges::any_of(_definition.pad_sources, [&](const auto& source) { return source.master_name == master; });
}

bool IOCellPlacer::isExcludedBondHost(int32_t instance_idx, const std::string& instance_name) const
{
  if (instance_idx >= 0 && _excluded_bond_instance_indices.contains(instance_idx)) {
    return true;
  }
  return !instance_name.empty() && _config.io_cell_bond_pad.exclude_instances.contains(instance_name);
}

bool IOCellPlacer::isSignalMaster(const std::string& master) const
{
  if (isBondPadMaster(master)) {
    return false;
  }
  if (std::ranges::find(_definition.signal_master_names, master) != _definition.signal_master_names.end()) {
    return true;
  }
  if (powerMember(master) || isRingMaster(master) || master == _definition.corner_master_name
      || std::ranges::any_of(_definition.filler_masters, [&](const auto& filler) { return filler.master_name == master; })) {
    return false;
  }
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  auto it = masters.find(master);
  return it != masters.end() && it->second.get_pad() && !it->second.get_pad_filler() && !it->second.get_corner();
}

bool IOCellPlacer::isIOMaster(const std::string& master) const
{
  if (isBondPadMaster(master)) {
    return false;
  }
  const auto& masters = FPDM.getDatabase().get_cell_master_map();
  auto it = masters.find(master);
  return it != masters.end()
         && (it->second.get_pad() || it->second.get_pad_filler() || it->second.get_corner() || isSignalMaster(master) || powerMember(master)
             || isRingMaster(master) || master == _definition.corner_master_name
             || std::ranges::any_of(_definition.filler_masters, [&](const auto& filler) { return filler.master_name == master; }));
}

void IOCellPlacer::prepareDefinition()
{
  if (!_definition_ready) {
    try {
      loadDefinition(_definition);
    } catch (const nlohmann::json::exception& error) {
      FPLOG.error(Loc::current(), "Invalid IO cell definition '", _config.io_cell_definition_file, "': ", error.what());
    }
    validateDefinition(_definition);
    _definition_ready = true;
  }
}

int32_t IOCellPlacer::micronToDbu(double micron) const
{
  const double dbu = std::round(micron * FPDM.getDatabase().get_micron_dbu());
  if (!std::isfinite(dbu) || micron < 0 || dbu < 0 || dbu > INT32_MAX) {
    FPLOG.error(Loc::current(), "IO cell dimension outside the supported DBU range.");
  }
  return static_cast<int32_t>(dbu);
}

std::set<std::string> IOCellPlacer::powerGroundIOPinNames() const
{
  std::set<std::string> names;
  if (!_config.core_power_net.empty()) {
    names.insert(_config.core_power_net);
  }
  if (!_config.core_ground_net.empty()) {
    names.insert(_config.core_ground_net);
  }
  for (const PGGlobalConnect& rule : _config.pg_connect_list) {
    names.insert(rule.get_net_name());
  }
  for (const IOPin& io_pin : FPDM.getDatabase().get_io_pin_list()) {
    if (io_pin.get_special_net()) {
      names.insert(io_pin.get_name());
    }
  }
  return names;
}

void IOCellPlacer::loadDefinition(IOCellDefinition& definition)
{
  const std::string& file_path = _config.io_cell_definition_file;
  if (file_path.empty()) {
    FPLOG.error(Loc::current(), "io_cell.definition_file_path must not be empty.");
  }

  std::ifstream stream(file_path);
  if (!stream.is_open()) {
    FPLOG.error(Loc::current(), "Failed to open IO Cell definition file '", file_path, "'.");
  }

  nlohmann::json root;
  stream >> root;
  if (!root.is_object()) {
    FPLOG.error(Loc::current(), "IO Cell definition '", file_path, "' root must be a JSON object.");
  }
  definition = IOCellDefinition();
  nlohmann::json corner = root.value("corner", nlohmann::json::object());
  definition.corner_master_name = corner.value("master", "");
  for (const nlohmann::json& master : root.value("signal_masters", nlohmann::json::array())) {
    definition.signal_master_names.push_back(master.get<std::string>());
  }
  auto parse_power_member = [&](const nlohmann::json& member_json) {
    if (!member_json.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell power member in '", file_path, "' must be an object.");
    }
    IOCellPowerMember member;
    if (!member_json.contains("master") || !member_json["master"].is_string() || member_json["master"].get<std::string>().empty()) {
      FPLOG.error(Loc::current(), "IO Cell power member is missing 'master'.");
    }
    member.master_name = member_json["master"].get<std::string>();
    const std::string context = "IO Cell power member '" + member.master_name + "'";
    if (member_json.contains("pin") && !member_json["pin"].is_null()) {
      if (!member_json["pin"].is_string()) {
        FPLOG.error(Loc::current(), context, ": 'pin' must be a string.");
      }
      member.pin_name = member_json["pin"].get<std::string>();
    }
    if (member_json.contains("net_pattern") && !member_json["net_pattern"].is_null()) {
      member.net_patterns = parseIOPadNetPatterns(member_json["net_pattern"], context);
    }
    if (member_json.contains("source") && !member_json["source"].is_null()) {
      member.source = parseIOPadSourceSpec(member_json["source"], context);
    }
    member.prefix = getPowerPrefix(member.pin_name);
    definition.power_members.push_back(member);
  };

  if (root.contains("power_members")) {
    if (!root["power_members"].is_array()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'power_members' must be an array.");
    }
    for (const nlohmann::json& member_json : root["power_members"]) {
      parse_power_member(member_json);
    }
  } else if (root.contains("power_groups")) {
    if (!root["power_groups"].is_array()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'power_groups' must be an array.");
    }
    // Backward compatibility: merge all members from the old power_groups schema.
    for (const nlohmann::json& group_json : root["power_groups"]) {
      if (!group_json.is_object()) {
        FPLOG.error(Loc::current(), "IO Cell 'power_groups' entry must be an object.");
      }
      if (!group_json.contains("members")) {
        continue;
      }
      if (!group_json["members"].is_array()) {
        FPLOG.error(Loc::current(), "IO Cell 'power_groups.members' must be an array.");
      }
      for (const nlohmann::json& member_json : group_json["members"]) {
        parse_power_member(member_json);
      }
    }
  }

  definition.pad_sources = parseIOPadSourceList(root, file_path);
  {
    std::vector<IOPadSourceDeclaration> all_sources;
    for (const IOCellPowerMember& member : definition.power_members) {
      if (member.source.has_value()) {
        all_sources.push_back(IOPadSourceDeclaration{member.master_name, member.pin_name, member.net_patterns, *member.source, true});
      }
    }
    for (const IOPadSourceDeclaration& extra : definition.pad_sources) {
      all_sources.push_back(extra);
    }
    validateIOPadSourceDuplicates(all_sources, file_path);
  }

  for (const nlohmann::json& ring_json : root.value("ring_cells", nlohmann::json::array())) {
    IOCellRingMember ring;
    ring.master_name = ring_json.value("master", "");
    const auto count = ring_json.value("count", nlohmann::json(1));
    if (ring.master_name.empty() || !count.is_number_integer() || count <= 0 || count > INT32_MAX) {
      FPLOG.error(Loc::current(), "Invalid ring cell in IO Cell definition file.");
    }
    ring.count = count.get<int32_t>();
    definition.ring_members.push_back(ring);
  }

  for (const nlohmann::json& filler_json : root.value("filler_masters", nlohmann::json::array())) {
    IOCellFillerMaster filler;
    filler.master_name = filler_json.value("master", "");
    filler.width_micron = filler_json.value("width_micron", 0.0);
    if (filler.master_name.empty() || filler.width_micron <= 0.0) {
      FPLOG.error(Loc::current(), "Invalid filler master in IO Cell definition file.");
    }
    definition.filler_masters.push_back(filler);
  }

  if (root.contains("forbidden_adjacencies")) {
    const auto& rules = root["forbidden_adjacencies"];
    if (!rules.is_array()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'forbidden_adjacencies' must be an array.");
    }
    for (const nlohmann::json& rule_json : rules) {
      if (!rule_json.is_object()) {
        FPLOG.error(Loc::current(), "Invalid forbidden adjacency entry in IO Cell definition file.");
      }
      const std::string left = rule_json.value("left", "");
      const std::string right = rule_json.value("right", "");
      if (left.empty() || right.empty()) {
        FPLOG.error(Loc::current(), "IO Cell forbidden adjacency must specify non-empty 'left' and 'right' masters.");
      }
      definition.forbidden_adjacencies.emplace(left, right);
    }
  }

  if (root.contains("bond_pads")) {
    const auto& bp_json = root["bond_pads"];
    if (!bp_json.is_object()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads' must be an object.");
    }
    static const std::set<std::string> kBondPadKeys
        = {"min_spacing_micron", "rdl_spacing_micron", "outer_overhang_micron", "masters", "schemes", "hosts"};
    for (const auto& [key, _] : bp_json.items()) {
      if (!kBondPadKeys.contains(key)) {
        FPLOG.error(Loc::current(), "Unknown key 'bond_pads.", key, "' in IO Cell definition '", file_path, "'.");
      }
    }
    const int32_t dbu = FPDM.getDatabase().get_micron_dbu();
    if (dbu <= 0) {
      FPLOG.error(Loc::current(), "Invalid micron DBU while parsing 'bond_pads'.");
    }
    auto parse_nonneg = [&](const char* key, double fallback) -> double {
      if (!bp_json.contains(key)) {
        return fallback;
      }
      if (!bp_json[key].is_number()) {
        FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.", key, "' must be a number.");
      }
      const double value = bp_json[key].get<double>();
      if (!std::isfinite(value) || value < 0.0) {
        FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.", key, "' must be finite and >= 0.");
      }
      return value;
    };
    auto signed_um_to_dbu = [&](double value, const std::string& ctx) -> int32_t {
      const double raw = std::round(value * dbu);
      if (!std::isfinite(raw) || raw < INT32_MIN || raw > INT32_MAX) {
        FPLOG.error(Loc::current(), ctx, " coordinate out of DBU range.");
      }
      return static_cast<int32_t>(raw);
    };

    BondPadDefinition& bp = definition.bond_pads;
    bp.configured = true;
    bp.min_spacing_micron = parse_nonneg("min_spacing_micron", 5.0);
    bp.rdl_spacing_micron = parse_nonneg("rdl_spacing_micron", 5.0);
    bp.outer_overhang_micron = parse_nonneg("outer_overhang_micron", 0.4);

    if (!bp_json.contains("masters") || !bp_json["masters"].is_object() || bp_json["masters"].empty()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.masters' must be a non-empty object.");
    }
    for (const auto& [master_name, spec_json] : bp_json["masters"].items()) {
      if (master_name.empty() || !spec_json.is_object()) {
        FPLOG.error(Loc::current(), "Invalid 'bond_pads.masters.", master_name, "' entry.");
      }
      for (const auto& [k, _] : spec_json.items()) {
        if (k != "footprints_um") {
          FPLOG.error(Loc::current(), "Unknown key 'bond_pads.masters.", master_name, ".", k, "'.");
        }
      }
      if (!spec_json.contains("footprints_um") || !spec_json["footprints_um"].is_array() || spec_json["footprints_um"].empty()) {
        FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.masters.", master_name, ".footprints_um' must be a non-empty array.");
      }
      BondPadMasterSpec spec;
      for (const auto& rect_json : spec_json["footprints_um"]) {
        if (!rect_json.is_array() || rect_json.size() != 4) {
          FPLOG.error(Loc::current(), "Each footprint in 'bond_pads.masters.", master_name, ".footprints_um' must be [x0, y0, x1, y1].");
        }
        std::array<int32_t, 4> coords{};
        for (size_t c = 0; c < 4; ++c) {
          if (!rect_json[c].is_number()) {
            FPLOG.error(Loc::current(), "Footprint coordinates in 'bond_pads.masters.", master_name, "' must be numbers.");
          }
          coords[c] = signed_um_to_dbu(rect_json[c].get<double>(), "bond_pads.masters." + master_name);
        }
        if (coords[0] >= coords[2] || coords[1] >= coords[3]) {
          FPLOG.error(Loc::current(), "Footprint in 'bond_pads.masters.", master_name, "' must have x0 < x1 and y0 < y1.");
        }
        spec.footprints.emplace_back(coords[0], coords[1], coords[2], coords[3]);
      }
      bp.masters.emplace(master_name, std::move(spec));
    }

    if (!bp_json.contains("schemes") || !bp_json["schemes"].is_object() || bp_json["schemes"].empty()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.schemes' must be a non-empty object.");
    }
    std::vector<std::string> scheme_order;
    for (const char* preferred : {"single_row", "staggered"}) {
      if (bp_json["schemes"].contains(preferred)) {
        scheme_order.emplace_back(preferred);
      }
    }
    for (const auto& [sname, _] : bp_json["schemes"].items()) {
      if (std::ranges::find(scheme_order, sname) == scheme_order.end()) {
        scheme_order.push_back(sname);
      }
    }
    for (const auto& sname : scheme_order) {
      if (sname.empty()) {
        FPLOG.error(Loc::current(), "Bondpad scheme name in 'bond_pads.schemes' must be non-empty.");
      }
      const auto& sjson = bp_json["schemes"].at(sname);
      if (!sjson.is_object() || sjson.empty()) {
        FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.schemes.", sname, "' must be a non-empty object.");
      }
      BondPadScheme scheme;
      scheme.name = sname;
      for (const auto& [kind, list_json] : sjson.items()) {
        if (kind.empty() || !list_json.is_array() || list_json.empty() || list_json.size() > 2) {
          FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.schemes.", sname, ".", kind, "' must be an array of 1 or 2 bondpad master names.");
        }
        std::vector<std::string> variants;
        for (const auto& m : list_json) {
          if (!m.is_string() || m.get<std::string>().empty()) {
            FPLOG.error(Loc::current(), "Bondpad master name in 'bond_pads.schemes.", sname, ".", kind, "' must be a non-empty string.");
          }
          const std::string mname = m.get<std::string>();
          if (!bp.masters.contains(mname)) {
            FPLOG.error(Loc::current(), "Bondpad master '", mname, "' in scheme '", sname, "' is missing from 'bond_pads.masters'.");
          }
          if (std::ranges::find(variants, mname) != variants.end()) {
            FPLOG.error(Loc::current(), "Duplicate bondpad master '", mname, "' in 'bond_pads.schemes.", sname, ".", kind, "'.");
          }
          variants.push_back(mname);
        }
        scheme.variants.emplace(kind, std::move(variants));
      }
      bp.schemes.push_back(std::move(scheme));
    }

    if (!bp_json.contains("hosts") || !bp_json["hosts"].is_object() || bp_json["hosts"].empty()) {
      FPLOG.error(Loc::current(), "IO Cell definition 'bond_pads.hosts' must be a non-empty object.");
    }
    for (const auto& [host_master, kind_json] : bp_json["hosts"].items()) {
      if (host_master.empty() || !kind_json.is_string() || kind_json.get<std::string>().empty()) {
        FPLOG.error(Loc::current(), "Invalid 'bond_pads.hosts.", host_master, "' mapping.");
      }
      const std::string kind = kind_json.get<std::string>();
      for (const auto& scheme : bp.schemes) {
        if (!scheme.variants.contains(kind)) {
          FPLOG.error(Loc::current(), "Host kind '", kind, "' (for '", host_master, "') is missing in bondpad scheme '", scheme.name, "'.");
        }
      }
      bp.hosts.emplace(host_master, kind);
    }
  }

  std::sort(definition.signal_master_names.begin(), definition.signal_master_names.end());
  definition.signal_master_names.erase(std::unique(definition.signal_master_names.begin(), definition.signal_master_names.end()),
                                       definition.signal_master_names.end());
  std::stable_sort(definition.power_members.begin(), definition.power_members.end(),
                   [](const IOCellPowerMember& lhs, const IOCellPowerMember& rhs) { return powerRoleOrder(lhs.prefix) < powerRoleOrder(rhs.prefix); });
  if (definition.corner_master_name.empty()) {
    FPLOG.error(Loc::current(), "IO Cell definition does not specify corner.master.");
  }
  if (definition.power_members.empty()) {
    FPLOG.error(Loc::current(), "IO Cell definition must contain at least one power member.");
  }
  if (definition.filler_masters.empty()) {
    FPLOG.error(Loc::current(), "IO Cell definition must contain filler_masters.");
  }
}

void IOCellPlacer::validateDefinition(IOCellDefinition& definition)
{
  const auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  auto lookup = [&](const std::string& name) -> const CellMaster& {
    auto it = masters.find(name);
    if (it == masters.end() || it->second.get_width() <= 0 || it->second.get_height() <= 0) {
      FPLOG.error(Loc::current(), "Missing or invalid IO cell master '", name, "'.");
    }
    return it->second;
  };
  const auto& corner = lookup(definition.corner_master_name);
  if (corner.get_width() != corner.get_height()) {
    FPLOG.error(Loc::current(), "IO corner master must be square.");
  }
  if (db.get_micron_dbu() <= 0 || micronToDbu(_config.io_cell_power_spacing_micron) <= 0) {
    FPLOG.error(Loc::current(), "IO cell power spacing must be at least one DBU.");
  }
  std::set<std::string> assigned{definition.corner_master_name};
  auto assign = [&](const std::string& name) -> const CellMaster& {
    if (!assigned.insert(name).second) {
      FPLOG.error(Loc::current(), "Duplicate or conflicting IO cell role for '", name, "'.");
    }
    return lookup(name);
  };
  for (const auto& name : definition.signal_master_names) {
    assign(name);
  }
  std::set<std::string> prefixes;
  for (auto& member : definition.power_members) {
    const auto& master = assign(member.master_name);
    if (member.prefix.empty() || !prefixes.insert(member.prefix).second || member.net_patterns.empty()) {
      FPLOG.error(Loc::current(), "Missing power pattern or missing/duplicate power role for '", member.master_name, "'.");
    }
    member.net_name = resolvePowerNet(db, member.net_patterns);
    if (member.source.has_value()) {
      (void) validateIOPadSourceSpec(db, master, member.pin_name, *member.source, /*require_routing_layer=*/false);
    }
  }
  for (const auto& extra_source : definition.pad_sources) {
    if (extra_source.required || masters.contains(extra_source.master_name)) {
      const auto& master = lookup(extra_source.master_name);
      (void) validateIOPadSourceSpec(db, master, extra_source.pin_name, extra_source.source, /*require_routing_layer=*/false);
    }
  }
  for (const auto& filler : definition.filler_masters) {
    const auto& master = assign(filler.master_name);
    if (master.get_height() > corner.get_height()) {
      FPLOG.error(Loc::current(), "IO filler '", filler.master_name, "' is deeper than the corner.");
    }
    if (micronToDbu(filler.width_micron) != master.get_width()) {
      FPLOG.error(Loc::current(), "IO filler '", filler.master_name, "' width does not match LEF.");
    }
  }
  for (const auto& ring : definition.ring_members) {
    assign(ring.master_name);
  }
  for (const auto& [left, right] : definition.forbidden_adjacencies) {
    lookup(left);
    lookup(right);
  }
  if (_config.io_cell_bond_pad.enable && !definition.bond_pads.configured) {
    FPLOG.error(Loc::current(), "io_placer.io_cell.bond_pad.enable is true, but IO cell definition '", _config.io_cell_definition_file,
                "' does not define 'bond_pads'.");
  }
  if (definition.bond_pads.configured) {
    for (const auto& [bp_master_name, _] : definition.bond_pads.masters) {
      if (assigned.contains(bp_master_name)) {
        FPLOG.error(Loc::current(), "Bondpad master '", bp_master_name, "' conflicts with an IO cell master role.");
      }
      if (_config.io_cell_bond_pad.enable) {
        const auto& bp_master = lookup(bp_master_name);
        if (!bp_master.get_pad() || bp_master.get_pad_filler() || bp_master.get_corner()) {
          FPLOG.error(Loc::current(), "Bondpad master '", bp_master_name, "' must have LEF CLASS PAD (non-corner, non-filler).");
        }
        if (!bp_master.get_pin_directions().empty() || !bp_master.get_pg_pin_types().empty() || !bp_master.get_pg_pin_shapes().empty()
            || !bp_master.get_signal_pin_shapes().empty()) {
          FPLOG.error(Loc::current(), "Bondpad master '", bp_master_name, "' declares LEF pins; iFP only supports pinless physical bondpad overlays.");
        }
      }
    }
    if (_config.io_cell_bond_pad.enable) {
      for (const auto& [host_name, kind] : definition.bond_pads.hosts) {
        auto host_it = masters.find(host_name);
        if (host_it == masters.end()) {
          continue;
        }
        const auto& host_master = host_it->second;
        if (host_master.get_corner() || host_master.get_pad_filler()) {
          FPLOG.error(Loc::current(), "Bondpad host master '", host_name, "' cannot be a corner or pad filler.");
        }
        for (const auto& scheme : definition.bond_pads.schemes) {
          for (const auto& bp_name : scheme.variants.at(kind)) {
            const auto& bp_master = masters.at(bp_name);
            if (bp_master.get_width() != host_master.get_width() || bp_master.get_height() != host_master.get_height()) {
              FPLOG.error(Loc::current(), "Bondpad master '", bp_name, "' (", bp_master.get_width(), "x", bp_master.get_height(),
                          ") does not match host IO master '", host_name, "' (", host_master.get_width(), "x", host_master.get_height(), ").");
            }
            if (bp_master.get_origin_x() != host_master.get_origin_x() || bp_master.get_origin_y() != host_master.get_origin_y()) {
              FPLOG.error(Loc::current(), "Bondpad master '", bp_name, "' ORIGIN (", bp_master.get_origin_x(), ", ", bp_master.get_origin_y(),
                          ") does not match host IO master '", host_name, "' ORIGIN (", host_master.get_origin_x(), ", ", host_master.get_origin_y(), ").");
            }
          }
        }
      }
    }
  }
}

void IOCellPlacer::verifyAdjacencies() const
{
  if (_definition.forbidden_adjacencies.empty()) {
    return;
  }
  const auto& db = FPDM.getDatabase();
  const int32_t micron_dbu = db.get_micron_dbu();
  std::vector<const Instance*> placed;
  for (const auto& instance : db.get_instance_list()) {
    if (!instance.is_delete_instance() && instance.get_placed() && isIOMaster(instance.get_master_name())
        && instance.get_master_name() != _definition.corner_master_name) {
      placed.push_back(&instance);
    }
  }

  auto check_seam = [&](const Instance* first, const Instance* second, Axis2D dir, const char* axis_name, int32_t seam_dbu) {
    const LocalAxes a = orientAxes(first->get_orient());
    const LocalAxes b = orientAxes(second->get_orient());
    if (a.y != b.y || a.x != b.x) {
      return;
    }
    const Instance* left = nullptr;
    const Instance* right = nullptr;
    if (a.x == dir) {
      left = first;
      right = second;
    } else if (a.x == Axis2D{-dir.dx, -dir.dy}) {
      left = second;
      right = first;
    } else {
      return;
    }
    if (_definition.forbidden_adjacencies.contains({left->get_master_name(), right->get_master_name()})) {
      const double seam_um = micron_dbu > 0 ? static_cast<double>(seam_dbu) / micron_dbu : static_cast<double>(seam_dbu);
      FPLOG.error(Loc::current(), "Forbidden IO cell adjacency '", left->get_name(), "' (", left->get_master_name(), ", ",
                  GetPlacementOrientationName()(left->get_orient()), ") -> '", right->get_name(), "' (", right->get_master_name(), ", ",
                  GetPlacementOrientationName()(right->get_orient()), ") at ", axis_name, " = ", seam_um, " um.");
    }
  };

  std::ranges::sort(placed, {}, [](const Instance* cell) { return cell->get_bounding_rect().get_ll_x(); });
  for (size_t i = 0; i < placed.size(); ++i) {
    const auto& a = placed[i]->get_bounding_rect();
    for (size_t j = i + 1; j < placed.size(); ++j) {
      const auto& b = placed[j]->get_bounding_rect();
      if (b.get_ll_x() > a.get_ur_x()) {
        break;
      }
      if (b.get_ll_x() == a.get_ur_x() && std::min(a.get_ur_y(), b.get_ur_y()) > std::max(a.get_ll_y(), b.get_ll_y())) {
        check_seam(placed[i], placed[j], {1, 0}, "x", a.get_ur_x());
      }
    }
  }

  std::ranges::sort(placed, {}, [](const Instance* cell) { return cell->get_bounding_rect().get_ll_y(); });
  for (size_t i = 0; i < placed.size(); ++i) {
    const auto& a = placed[i]->get_bounding_rect();
    for (size_t j = i + 1; j < placed.size(); ++j) {
      const auto& b = placed[j]->get_bounding_rect();
      if (b.get_ll_y() > a.get_ur_y()) {
        break;
      }
      if (b.get_ll_y() == a.get_ur_y() && std::min(a.get_ur_x(), b.get_ur_x()) > std::max(a.get_ll_x(), b.get_ll_x())) {
        check_seam(placed[i], placed[j], {0, 1}, "y", a.get_ur_y());
      }
    }
  }
}

std::optional<IOPort> IOCellPlacer::buildEmbeddedPadPort(const Instance& instance, const std::vector<InstancePinShape>& local_shapes,
                                                         const std::string& pin_name, bool prefer_non_core_port)
{
  idb::IdbOrient orient = idb::IdbOrient::kNone;
  switch (instance.get_orient()) {
    case PlacementOrientation::kN:
      orient = idb::IdbOrient::kN_R0;
      break;
    case PlacementOrientation::kE:
      orient = idb::IdbOrient::kE_R270;
      break;
    case PlacementOrientation::kS:
      orient = idb::IdbOrient::kS_R180;
      break;
    case PlacementOrientation::kW:
      orient = idb::IdbOrient::kW_R90;
      break;
    case PlacementOrientation::kFN:
      orient = idb::IdbOrient::kFN_MY;
      break;
    case PlacementOrientation::kFS:
      orient = idb::IdbOrient::kFS_MX;
      break;
    case PlacementOrientation::kFE:
      orient = idb::IdbOrient::kFE_MY90;
      break;
    case PlacementOrientation::kFW:
      orient = idb::IdbOrient::kFW_MX90;
      break;
    default:
      return std::nullopt;
  }

  const Database& database = FPDM.getDatabase();
  const int32_t mfg_grid = database.get_manufacture_grid();
  idb::IdbCoordinate<int32_t> origin(instance.get_x(), instance.get_y());
  idb::IdbOrientTransform transform(orient, &origin, instance.get_width(), instance.get_height());

  const InstancePinShape* access = nullptr;
  std::optional<EmbeddedPort> best_embedded;
  int access_order = -1;
  bool access_non_core = false;
  int64_t access_area = -1;
  for (const InstancePinShape& shape : local_shapes) {
    if (shape.get_pin_name() != pin_name) {
      continue;
    }
    const RoutingLayer* layer = nullptr;
    auto layer_iter = database.get_routing_layer_name_to_idx_map().find(shape.get_layer_name());
    if (layer_iter != database.get_routing_layer_name_to_idx_map().end()) {
      layer = &database.get_routing_layer_list()[layer_iter->second];
    }
    if (layer == nullptr) {
      continue;
    }
    // IDB already normalizes LEF ORIGIN when loading the master. Its rectangles
    // are bbox-local here; transform and validate on the real manufacture grid
    // inside the candidate loop so a grid-rejected shape falls back cleanly.
    idb::IdbRect rect(shape.get_ll_x() + instance.get_x(), shape.get_ll_y() + instance.get_y(), shape.get_ur_x() + instance.get_x(),
                      shape.get_ur_y() + instance.get_y());
    transform.transformRect(&rect);
    const std::optional<EmbeddedPort> candidate = buildEmbeddedPort(rect, *layer, mfg_grid);
    if (!candidate.has_value()) {
      continue;
    }
    const bool non_core = prefer_non_core_port && !shape.is_core_port();
    const int64_t area = (static_cast<int64_t>(shape.get_ur_x()) - shape.get_ll_x()) * (static_cast<int64_t>(shape.get_ur_y()) - shape.get_ll_y());
    if (access == nullptr || std::make_tuple(non_core, layer->get_order(), area) > std::make_tuple(access_non_core, access_order, access_area)) {
      access = &shape;
      best_embedded = candidate;
      access_order = layer->get_order();
      access_non_core = non_core;
      access_area = area;
    }
  }
  if (access == nullptr || !best_embedded.has_value()) {
    return std::nullopt;
  }

  IOPort port;
  port.set_layer_name(access->get_layer_name());
  port.set_coord(best_embedded->x, best_embedded->y);
  port.set_placed(true);
  port.set_rect(best_embedded->rect.get_low_x(), best_embedded->rect.get_low_y(), best_embedded->rect.get_high_x(), best_embedded->rect.get_high_y());
  return port;
}

namespace {

struct Rect64
{
  int64_t ll_x = 0;
  int64_t ll_y = 0;
  int64_t ur_x = 0;
  int64_t ur_y = 0;
};

Rect64 transformLocalRect64(int32_t ll_x, int32_t ll_y, int32_t width, int32_t height, PlacementOrientation orient, int64_t local_ll_x, int64_t local_ll_y,
                            int64_t local_ur_x, int64_t local_ur_y)
{
  const int64_t ox = ll_x;
  const int64_t oy = ll_y;
  const int64_t w = width;
  const int64_t h = height;
  auto xform_pt = [&](int64_t x, int64_t y) -> std::pair<int64_t, int64_t> {
    switch (orient) {
      case PlacementOrientation::kN:
        return {ox + x, oy + y};
      case PlacementOrientation::kW:
        return {ox + h - y, oy + x};
      case PlacementOrientation::kS:
        return {ox + w - x, oy + h - y};
      case PlacementOrientation::kE:
        return {ox + y, oy + w - x};
      case PlacementOrientation::kFN:
        return {ox + w - x, oy + y};
      case PlacementOrientation::kFS:
        return {ox + x, oy + h - y};
      case PlacementOrientation::kFW:
        return {ox + y, oy + x};
      case PlacementOrientation::kFE:
        return {ox + h - y, oy + w - x};
      default:
        return {ox + x, oy + y};
    }
  };
  const auto [x0, y0] = xform_pt(local_ll_x, local_ll_y);
  const auto [x1, y1] = xform_pt(local_ur_x, local_ur_y);
  return Rect64{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1), std::max(y0, y1)};
}

Rect64 transformLocalRect64(int32_t ll_x, int32_t ll_y, int32_t width, int32_t height, PlacementOrientation orient, const PlanarRect& local)
{
  return transformLocalRect64(ll_x, ll_y, width, height, orient, local.get_ll_x(), local.get_ll_y(), local.get_ur_x(), local.get_ur_y());
}

// Open-interval overlap check after expanding rectangle `a` by `spacing` on all sides in checked int64_t.
bool rectsClash64(const Rect64& a, const Rect64& b, int64_t spacing)
{
  return a.ll_x - spacing < b.ur_x && b.ll_x < a.ur_x + spacing && a.ll_y - spacing < b.ur_y && b.ll_y < a.ur_y + spacing;
}

bool rectListClashes64(const std::vector<Rect64>& a, const std::vector<Rect64>& b, int64_t spacing)
{
  for (const auto& ra : a) {
    for (const auto& rb : b) {
      if (rectsClash64(ra, rb, spacing)) {
        return true;
      }
    }
  }
  return false;
}

std::string formatUm(int64_t dbu_value, int32_t dbu)
{
  std::ostringstream out;
  out.setf(std::ios::fixed);
  out.precision(3);
  out << (dbu > 0 ? static_cast<double>(dbu_value) / dbu : static_cast<double>(dbu_value));
  return out.str();
}

int64_t requiredEdgeMargin64(size_t edge_idx, const Rect64& fp, const PlanarRect& die, int64_t spacing)
{
  switch (edge_idx) {
    case 0:  // bottom
      return fp.ur_y - int64_t{die.get_ll_y()} + spacing;
    case 1:  // right
      return int64_t{die.get_ur_x()} - fp.ll_x + spacing;
    case 2:  // top
      return int64_t{die.get_ur_y()} - fp.ll_y + spacing;
    default:  // left
      return fp.ur_x - int64_t{die.get_ll_x()} + spacing;
  }
}

using ConflictTable = std::vector<std::array<std::vector<std::pair<size_t, uint8_t>>, 2>>;

// Exact O(V + E) 2-SAT feasibility solver using Tarjan's SCC algorithm on the implication graph.
// Literal encoding for local node idx in [0, m): 2*idx = value 0, 2*idx + 1 = value 1.
std::optional<std::vector<int8_t>> solveComponent2Sat(const std::vector<size_t>& comp, const std::vector<std::array<bool, 2>>& allowed,
                                                      const ConflictTable& conflicts)
{
  const size_t m = comp.size();
  std::unordered_map<size_t, size_t> global_to_local;
  global_to_local.reserve(m * 2);
  for (size_t i = 0; i < m; ++i) {
    global_to_local.emplace(comp[i], i);
  }
  const size_t n_lit = 2 * m;
  std::vector<std::vector<size_t>> adj(n_lit);
  for (size_t i = 0; i < m; ++i) {
    const size_t u = comp[i];
    if (!allowed[u][0] && !allowed[u][1]) {
      return std::nullopt;
    }
    if (!allowed[u][0]) {
      adj[2 * i].push_back(2 * i + 1);
    }
    if (!allowed[u][1]) {
      adj[2 * i + 1].push_back(2 * i);
    }
    for (uint8_t vu = 0; vu < 2; ++vu) {
      if (!allowed[u][vu]) {
        continue;
      }
      for (const auto& [v, vv] : conflicts[u][vu]) {
        if (!allowed[v][vv]) {
          continue;
        }
        auto it = global_to_local.find(v);
        if (it == global_to_local.end()) {
          continue;
        }
        const size_t j = it->second;
        // (u = vu) conflicts with (v = vv) => (u = vu) -> (v = 1 - vv).
        adj[2 * i + vu].push_back(2 * j + (1 - vv));
      }
    }
  }

  std::vector<int32_t> dfn(n_lit, -1), low(n_lit, 0), scc(n_lit, -1);
  std::vector<bool> on_stack(n_lit, false);
  std::vector<size_t> st;
  st.reserve(n_lit);
  int32_t timer = 0;
  int32_t scc_count = 0;

  // Iterative Tarjan SCC to guarantee zero recursion-stack overflow even on huge rings.
  struct Frame
  {
    size_t u = 0;
    size_t edge_idx = 0;
  };
  std::vector<Frame> call_stack;
  call_stack.reserve(n_lit);
  for (size_t start = 0; start < n_lit; ++start) {
    if (dfn[start] != -1) {
      continue;
    }
    dfn[start] = low[start] = timer++;
    st.push_back(start);
    on_stack[start] = true;
    call_stack.push_back({start, 0});
    while (!call_stack.empty()) {
      auto& frame = call_stack.back();
      const size_t u = frame.u;
      if (frame.edge_idx < adj[u].size()) {
        const size_t w = adj[u][frame.edge_idx++];
        if (dfn[w] == -1) {
          dfn[w] = low[w] = timer++;
          st.push_back(w);
          on_stack[w] = true;
          call_stack.push_back({w, 0});
        } else if (on_stack[w]) {
          low[u] = std::min(low[u], dfn[w]);
        }
      } else {
        if (low[u] == dfn[u]) {
          while (true) {
            const size_t w = st.back();
            st.pop_back();
            on_stack[w] = false;
            scc[w] = scc_count;
            if (w == u) {
              break;
            }
          }
          ++scc_count;
        }
        call_stack.pop_back();
        if (!call_stack.empty()) {
          low[call_stack.back().u] = std::min(low[call_stack.back().u], low[u]);
        }
      }
    }
  }

  std::vector<int8_t> assign(m, 0);
  for (size_t i = 0; i < m; ++i) {
    if (scc[2 * i] == scc[2 * i + 1]) {
      return std::nullopt;
    }
    // Tarjan assigns smaller SCC ids to sinks, so picking the smaller SCC id guarantees no TRUE -> FALSE edge.
    assign[i] = (scc[2 * i] < scc[2 * i + 1]) ? 0 : 1;
  }
  return assign;
}

// Maximize (prefer_outer hosts on outer variant 0, total hosts on outer variant 0) for a satisfiable component.
// Uses exact O(m) DP on paths/cycles and 2-SAT-seeded bounded branch-and-bound on general components.
std::vector<int8_t> optimizeComponentAssignment(const std::vector<size_t>& comp, const std::vector<std::array<bool, 2>>& allowed,
                                                const ConflictTable& conflicts, const std::vector<bool>& prefer_outer,
                                                const std::vector<int8_t>& seed_choice)
{
  const size_t m = comp.size();
  std::unordered_map<size_t, size_t> global_to_local;
  global_to_local.reserve(m * 2);
  for (size_t i = 0; i < m; ++i) {
    global_to_local.emplace(comp[i], i);
  }

  // Build deduplicated local conflict masks: mask bit (2*va + vb) means (a=va, b=vb) clashes.
  std::vector<std::map<size_t, uint8_t>> local_edges(m);
  for (size_t i = 0; i < m; ++i) {
    const size_t u = comp[i];
    for (uint8_t vu = 0; vu < 2; ++vu) {
      if (!allowed[u][vu]) {
        continue;
      }
      for (const auto& [v, vv] : conflicts[u][vu]) {
        if (!allowed[v][vv]) {
          continue;
        }
        auto it = global_to_local.find(v);
        if (it == global_to_local.end()) {
          continue;
        }
        const size_t j = it->second;
        local_edges[i][j] |= static_cast<uint8_t>(1u << (2 * vu + vv));
        local_edges[j][i] |= static_cast<uint8_t>(1u << (2 * vv + vu));
      }
    }
  }

  // Propagate unit-forced variables first.
  std::vector<int8_t> fixed(m, -1);
  auto propagate_local = [&](std::vector<int8_t>& state, size_t seed, int8_t val, std::vector<size_t>& trail) -> bool {
    std::vector<std::pair<size_t, int8_t>> q;
    q.emplace_back(seed, val);
    size_t head = 0;
    while (head < q.size()) {
      const auto [i, vi] = q[head++];
      if (!allowed[comp[i]][vi]) {
        return false;
      }
      if (state[i] != -1) {
        if (state[i] != vi) {
          return false;
        }
        continue;
      }
      state[i] = vi;
      trail.push_back(i);
      for (const auto& [j, mask] : local_edges[i]) {
        for (int8_t vj = 0; vj < 2; ++vj) {
          if ((mask & (1u << (2 * vi + vj))) == 0) {
            continue;
          }
          if (state[j] == vj) {
            return false;
          }
          const int8_t other = static_cast<int8_t>(1 - vj);
          if (!allowed[comp[j]][other]) {
            return false;
          }
          if (state[j] == -1) {
            q.emplace_back(j, other);
          }
        }
      }
    }
    return true;
  };

  std::vector<size_t> init_trail;
  for (size_t i = 0; i < m; ++i) {
    if (allowed[comp[i]][0] != allowed[comp[i]][1]) {
      const int8_t forced = allowed[comp[i]][0] ? 0 : 1;
      if (!propagate_local(fixed, i, forced, init_trail)) {
        return seed_choice;
      }
    }
  }

  std::vector<size_t> free_nodes;
  for (size_t i = 0; i < m; ++i) {
    if (fixed[i] == -1) {
      free_nodes.push_back(i);
    }
  }
  if (free_nodes.empty()) {
    return fixed;
  }

  // Check whether the remaining free subgraph has max degree <= 2 (paths and cycles -> exact O(m) DP).
  std::vector<std::vector<std::pair<size_t, uint8_t>>> free_adj(m);
  size_t max_deg = 0;
  for (size_t i : free_nodes) {
    for (const auto& [j, mask] : local_edges[i]) {
      if (fixed[j] == -1 && mask != 0) {
        free_adj[i].emplace_back(j, mask);
      }
    }
    max_deg = std::max(max_deg, free_adj[i].size());
  }

  auto node_gain = [&](size_t i, int8_t v) -> std::pair<int32_t, int32_t> {
    return v == 0 ? std::pair<int32_t, int32_t>{prefer_outer[comp[i]] ? 1 : 0, 1} : std::pair<int32_t, int32_t>{0, 0};
  };

  if (max_deg <= 2) {
    std::vector<int8_t> result = fixed;
    std::vector<bool> seen(m, false);
    auto solve_chain = [&](const std::vector<size_t>& ord, bool is_cycle) {
      const size_t k = ord.size();
      if (k == 1) {
        result[ord[0]] = 0;
        return;
      }
      auto edge_mask = [&](size_t a, size_t b) -> uint8_t {
        auto it = local_edges[a].find(b);
        return it == local_edges[a].end() ? 0 : it->second;
      };
      constexpr int32_t kNeg = -1000000000;
      const std::pair<int32_t, int32_t> neg{kNeg, kNeg};
      std::pair<int32_t, int32_t> best_total = neg;
      std::vector<int8_t> best_vals(k, 0);

      for (int8_t start_v : {int8_t{0}, int8_t{1}}) {
        if (!is_cycle && start_v == 1) {
          break;
        }
        std::vector<std::array<std::pair<int32_t, int32_t>, 2>> dp(k, {neg, neg});
        std::vector<std::array<int8_t, 2>> parent(k, {-1, -1});
        if (is_cycle) {
          dp[0][start_v] = node_gain(ord[0], start_v);
        } else {
          dp[0][0] = node_gain(ord[0], 0);
          dp[0][1] = node_gain(ord[0], 1);
        }
        for (size_t t = 1; t < k; ++t) {
          const uint8_t mask = edge_mask(ord[t - 1], ord[t]);
          for (int8_t cur = 0; cur < 2; ++cur) {
            const auto g = node_gain(ord[t], cur);
            for (int8_t prev = 0; prev < 2; ++prev) {
              if (dp[t - 1][prev].first == kNeg || (mask & (1u << (2 * prev + cur))) != 0) {
                continue;
              }
              const std::pair<int32_t, int32_t> cand{dp[t - 1][prev].first + g.first, dp[t - 1][prev].second + g.second};
              if (cand > dp[t][cur]) {
                dp[t][cur] = cand;
                parent[t][cur] = prev;
              }
            }
          }
        }
        const uint8_t close_mask = is_cycle ? edge_mask(ord[k - 1], ord[0]) : 0;
        for (int8_t end_v = 0; end_v < 2; ++end_v) {
          if (dp[k - 1][end_v].first == kNeg) {
            continue;
          }
          if (is_cycle && (close_mask & (1u << (2 * end_v + start_v))) != 0) {
            continue;
          }
          if (dp[k - 1][end_v] > best_total) {
            best_total = dp[k - 1][end_v];
            int8_t cur = end_v;
            for (size_t t = k; t-- > 0;) {
              best_vals[t] = cur;
              if (t > 0) {
                cur = parent[t][cur];
              }
            }
          }
        }
      }
      if (best_total.first != kNeg) {
        for (size_t t = 0; t < k; ++t) {
          result[ord[t]] = best_vals[t];
        }
      } else {
        for (size_t t = 0; t < k; ++t) {
          result[ord[t]] = seed_choice[ord[t]];
        }
      }
    };

    // First process paths (starting from degree-0 or degree-1 endpoints).
    for (size_t u : free_nodes) {
      if (seen[u] || free_adj[u].size() >= 2) {
        continue;
      }
      std::vector<size_t> ord;
      size_t cur = u;
      size_t prev = m;
      while (cur != m && !seen[cur]) {
        seen[cur] = true;
        ord.push_back(cur);
        size_t nxt = m;
        for (const auto& [nb, _] : free_adj[cur]) {
          if (nb != prev && !seen[nb]) {
            nxt = nb;
            break;
          }
        }
        prev = cur;
        cur = nxt;
      }
      solve_chain(ord, /*is_cycle=*/false);
    }
    // Remaining unvisited free nodes form pure cycles.
    for (size_t u : free_nodes) {
      if (seen[u]) {
        continue;
      }
      std::vector<size_t> ord;
      size_t cur = u;
      size_t prev = m;
      while (cur != m && !seen[cur]) {
        seen[cur] = true;
        ord.push_back(cur);
        size_t nxt = m;
        for (const auto& [nb, _] : free_adj[cur]) {
          if (nb != prev && !seen[nb]) {
            nxt = nb;
            break;
          }
        }
        prev = cur;
        cur = nxt;
      }
      solve_chain(ord, /*is_cycle=*/ord.size() >= 3);
    }
    return result;
  }

  // General high-degree component: seed with guaranteed-valid 2-SAT solution and run strictly bounded branch-and-bound.
  std::vector<int8_t> best = seed_choice;
  auto score_of = [&](const std::vector<int8_t>& ch) -> std::pair<int32_t, int32_t> {
    int32_t pg = 0;
    int32_t all = 0;
    for (size_t i = 0; i < m; ++i) {
      if (ch[i] == 0) {
        ++all;
        if (prefer_outer[comp[i]]) {
          ++pg;
        }
      }
    }
    return {pg, all};
  };
  std::pair<int32_t, int32_t> best_score = score_of(seed_choice);
  std::vector<int8_t> assign = fixed;
  int32_t budget = 4096;

  auto dfs = [&](auto&& self, int32_t pg_outer, int32_t all_outer, int32_t rem_pg, int32_t rem_all) -> void {
    if (std::pair{pg_outer + rem_pg, all_outer + rem_all} <= best_score) {
      return;
    }
    size_t pick = m;
    for (size_t i : free_nodes) {
      if (assign[i] != -1) {
        continue;
      }
      if (pick == m || std::make_tuple(prefer_outer[comp[i]], free_adj[i].size()) > std::make_tuple(prefer_outer[comp[pick]], free_adj[pick].size())) {
        pick = i;
      }
    }
    if (pick == m) {
      const std::pair<int32_t, int32_t> sc{pg_outer, all_outer};
      if (sc > best_score) {
        best_score = sc;
        best = assign;
      }
      return;
    }
    if (--budget <= 0) {
      return;
    }
    for (int8_t v : {int8_t{0}, int8_t{1}}) {
      std::vector<size_t> trail;
      if (propagate_local(assign, pick, v, trail)) {
        int32_t add_pg = 0, add_all = 0, sub_pg = 0, sub_all = 0;
        for (size_t t : trail) {
          ++sub_all;
          if (prefer_outer[comp[t]]) {
            ++sub_pg;
          }
          if (assign[t] == 0) {
            ++add_all;
            if (prefer_outer[comp[t]]) {
              ++add_pg;
            }
          }
        }
        self(self, pg_outer + add_pg, all_outer + add_all, rem_pg - sub_pg, rem_all - sub_all);
      }
      for (size_t t : trail) {
        assign[t] = -1;
      }
    }
  };

  int32_t init_pg = 0, init_all = 0, rem_pg = 0, rem_all = 0;
  for (size_t i = 0; i < m; ++i) {
    if (assign[i] != -1) {
      if (assign[i] == 0) {
        ++init_all;
        if (prefer_outer[comp[i]]) {
          ++init_pg;
        }
      }
    } else {
      ++rem_all;
      if (prefer_outer[comp[i]]) {
        ++rem_pg;
      }
    }
  }
  dfs(dfs, init_pg, init_all, rem_pg, rem_all);
  return best;
}

}  // namespace

IOCellPlacer::BondPadSolution IOCellPlacer::solveBondPads(const std::vector<BondPadHost>& hosts, const std::string& only_scheme) const
{
  BondPadSolution failure;
  if (!_definition.bond_pads.configured || hosts.empty()) {
    failure.valid = true;
    return failure;
  }

  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& core = db.get_core();
  const auto& masters = db.get_cell_master_map();
  const int32_t dbu = std::max(1, db.get_micron_dbu());
  const int64_t min_spacing = micronToDbu(_definition.bond_pads.min_spacing_micron);
  const int64_t rdl_spacing = micronToDbu(_definition.bond_pads.rdl_spacing_micron);
  const int64_t outer_overhang = micronToDbu(_definition.bond_pads.outer_overhang_micron);
  const bool check_core = core.get_width() > 0 && core.get_height() > 0;
  const Rect64 core_rect{core.get_ll_x(), core.get_ll_y(), core.get_ur_x(), core.get_ur_y()};
  const int64_t die_min_x = int64_t{die.get_ll_x()} - outer_overhang;
  const int64_t die_min_y = int64_t{die.get_ll_y()} - outer_overhang;
  const int64_t die_max_x = int64_t{die.get_ur_x()} + outer_overhang;
  const int64_t die_max_y = int64_t{die.get_ur_y()} + outer_overhang;

  struct UnaryCheck
  {
    bool ok = true;
    bool ok_ignoring_core = true;
    bool core_margin_violation = false;
    int64_t required_core_margin = 0;
    std::string reason;
    std::vector<Rect64> transformed_footprints;
  };

  auto check_unary = [&](const BondPadHost& host, const std::string& bp_name) -> UnaryCheck {
    UnaryCheck res;
    const auto& spec = _definition.bond_pads.masters.at(bp_name);
    const auto bp_mit = masters.find(bp_name);
    const int64_t bp_ox = bp_mit != masters.end() ? bp_mit->second.get_origin_x() : 0;
    const int64_t bp_oy = bp_mit != masters.end() ? bp_mit->second.get_origin_y() : 0;
    res.transformed_footprints.reserve(spec.footprints.size());
    for (const auto& local_fp : spec.footprints) {
      // Shift macro-local footprint by LEF ORIGIN to match IDB's bbox-local coordinate frame (buildLefData.cpp).
      const Rect64 fp = transformLocalRect64(host.ll_x, host.ll_y, host.width, host.height, host.orient,
                                             int64_t{local_fp.get_ll_x()} + bp_ox, int64_t{local_fp.get_ll_y()} + bp_oy,
                                             int64_t{local_fp.get_ur_x()} + bp_ox, int64_t{local_fp.get_ur_y()} + bp_oy);
      res.transformed_footprints.push_back(fp);
      if (fp.ll_x < INT32_MIN || fp.ll_y < INT32_MIN || fp.ur_x > INT32_MAX || fp.ur_y > INT32_MAX) {
        res.ok = false;
        res.ok_ignoring_core = false;
        res.reason = "bondpad '" + bp_name + "' on '" + host.name + "' overflows representable DBU coordinates";
        return res;
      }
      if (fp.ll_x < die_min_x || fp.ll_y < die_min_y || fp.ur_x > die_max_x || fp.ur_y > die_max_y) {
        res.ok = false;
        res.ok_ignoring_core = false;
        res.reason = "bondpad '" + bp_name + "' on '" + host.name + "' exceeds allowed outer die overhang (" + formatUm(outer_overhang, dbu) + " um)";
        return res;
      }
      if (check_core && rectsClash64(fp, core_rect, rdl_spacing)) {
        res.ok = false;
        res.core_margin_violation = true;
        res.required_core_margin = std::max(res.required_core_margin, requiredEdgeMargin64(host.edge_idx, fp, die, rdl_spacing));
        res.reason = "bondpad '" + bp_name + "' on '" + host.name + "' violates core bondpad/RDL clearance (requires die_builder.margin >= "
                     + formatUm(res.required_core_margin, dbu) + " um)";
      }
    }
    if (check_core) {
      if (auto mit = masters.find(bp_name); mit != masters.end()) {
        for (const auto& obs : mit->second.get_obs_only_shapes()) {
          const Rect64 placed_obs = transformLocalRect64(host.ll_x, host.ll_y, host.width, host.height, host.orient, obs);
          int64_t layer_spacing = obs.get_obs_spacing();
          if (auto lit = db.get_routing_layer_name_to_idx_map().find(obs.get_layer_name()); lit != db.get_routing_layer_name_to_idx_map().end()) {
            const auto& layer = db.get_routing_layer_list()[lit->second];
            layer_spacing = std::max<int64_t>(layer_spacing, layer.get_spacing());
            const int64_t w64 = std::min(placed_obs.ur_x - placed_obs.ll_x, placed_obs.ur_y - placed_obs.ll_y);
            const int64_t l64 = std::max(placed_obs.ur_x - placed_obs.ll_x, placed_obs.ur_y - placed_obs.ll_y);
            const int32_t w = static_cast<int32_t>(std::min<int64_t>(w64, INT32_MAX));
            const int32_t l = static_cast<int32_t>(std::min<int64_t>(l64, INT32_MAX));
            layer_spacing = std::max<int64_t>(layer_spacing, FPI.getRoutingLayerSpacing(obs.get_layer_name(), w, l));
          }
          if (rectsClash64(placed_obs, core_rect, layer_spacing)) {
            res.ok = false;
            res.core_margin_violation = true;
            res.required_core_margin = std::max(res.required_core_margin, requiredEdgeMargin64(host.edge_idx, placed_obs, die, layer_spacing));
            res.reason = "bondpad '" + bp_name + "' on '" + host.name + "' OBS on " + obs.get_layer_name()
                         + " violates core clearance (requires die_builder.margin >= " + formatUm(res.required_core_margin, dbu) + " um)";
          }
        }
      }
    }
    return res;
  };

  const size_t n = hosts.size();
  std::vector<bool> prefer_outer(n, false);
  for (size_t i = 0; i < n; ++i) {
    prefer_outer[i] = hosts[i].prefer_outer;
  }

  std::vector<std::string> scheme_errors;
  bool any_core_margin_violation = false;

  for (const auto& scheme : _definition.bond_pads.schemes) {
    if (!only_scheme.empty() && scheme.name != only_scheme) {
      continue;
    }
    std::vector<std::vector<std::string>> variant_names(n);
    std::vector<std::vector<UnaryCheck>> unary(n);
    std::vector<std::array<bool, 2>> allowed(n, {false, false});
    std::vector<std::array<bool, 2>> allowed_no_core(n, {false, false});

    bool unary_impossible = false;
    bool scheme_core_violation = false;
    int64_t scheme_req_margin = 0;
    std::string first_unary_err;

    for (size_t i = 0; i < n; ++i) {
      variant_names[i] = scheme.variants.at(hosts[i].kind);
      unary[i].resize(variant_names[i].size());
      bool any_ok = false;
      for (size_t v = 0; v < variant_names[i].size(); ++v) {
        unary[i][v] = check_unary(hosts[i], variant_names[i][v]);
        allowed[i][v] = unary[i][v].ok;
        allowed_no_core[i][v] = unary[i][v].ok_ignoring_core;
        any_ok = any_ok || unary[i][v].ok;
        if (!unary[i][v].ok && unary[i][v].core_margin_violation) {
          scheme_core_violation = true;
          scheme_req_margin = std::max(scheme_req_margin, unary[i][v].required_core_margin);
        }
      }
      if (!any_ok) {
        unary_impossible = true;
        if (first_unary_err.empty()) {
          first_unary_err = unary[i][0].reason;
        }
      }
    }

    // Build exact pairwise conflict lists across all hosts (including nonadjacent & cross-edge corners).
    ConflictTable all_conflicts(n);
    std::vector<std::vector<size_t>> neighbors(n);
    std::string first_fixed_clash;
    bool fixed_clash = false;

    for (size_t i = 0; i < n; ++i) {
      for (size_t j = i + 1; j < n; ++j) {
        bool any_active_edge = false;
        for (size_t vi = 0; vi < variant_names[i].size(); ++vi) {
          if (!allowed_no_core[i][vi]) {
            continue;
          }
          for (size_t vj = 0; vj < variant_names[j].size(); ++vj) {
            if (!allowed_no_core[j][vj]) {
              continue;
            }
            if (rectListClashes64(unary[i][vi].transformed_footprints, unary[j][vj].transformed_footprints, min_spacing)) {
              all_conflicts[i][vi].emplace_back(j, static_cast<uint8_t>(vj));
              all_conflicts[j][vj].emplace_back(i, static_cast<uint8_t>(vi));
              if (allowed[i][vi] && allowed[j][vj]) {
                any_active_edge = true;
              }
            }
          }
        }
        if (any_active_edge) {
          neighbors[i].push_back(j);
          neighbors[j].push_back(i);
          const bool i_single = (allowed[i][0] != allowed[i][1]);
          const bool j_single = (allowed[j][0] != allowed[j][1]);
          if (i_single && j_single && first_fixed_clash.empty()) {
            const size_t vi = allowed[i][0] ? 0 : 1;
            const size_t vj = allowed[j][0] ? 0 : 1;
            if (rectListClashes64(unary[i][vi].transformed_footprints, unary[j][vj].transformed_footprints, min_spacing)) {
              fixed_clash = true;
              first_fixed_clash = "bondpad '" + variant_names[i][vi] + "' on '" + hosts[i].name + "' clashes (< " + formatUm(min_spacing, dbu)
                                  + " um) with '" + variant_names[j][vj] + "' on '" + hosts[j].name + "'";
            }
          }
        }
      }
    }

    auto feasible_ignoring_core = [&]() -> bool {
      if (!scheme_core_violation) {
        return false;
      }
      std::vector<size_t> all_nodes(n);
      for (size_t i = 0; i < n; ++i) {
        all_nodes[i] = i;
      }
      return solveComponent2Sat(all_nodes, allowed_no_core, all_conflicts).has_value();
    };

    if (unary_impossible) {
      const bool caused_by_core = feasible_ignoring_core();
      scheme_errors.push_back(scheme.name + ": " + first_unary_err);
      if (caused_by_core) {
        any_core_margin_violation = true;
      }
      continue;
    }
    if (fixed_clash) {
      const bool caused_by_core = feasible_ignoring_core();
      std::string err = scheme.name + ": " + first_fixed_clash;
      if (caused_by_core) {
        err += "; inner-row variant was blocked by core clearance (requires die_builder.margin >= " + formatUm(scheme_req_margin, dbu) + " um)";
        any_core_margin_violation = true;
      }
      scheme_errors.push_back(std::move(err));
      continue;
    }

    // Solve each connected component in O(V+E) via 2-SAT, then optimize (pg_outer, all_outer).
    std::vector<int8_t> final_choice(n, -1);
    std::vector<bool> visited(n, false);
    bool all_components_ok = true;
    std::string comp_err;

    for (size_t start = 0; start < n; ++start) {
      if (visited[start]) {
        continue;
      }
      std::vector<size_t> comp;
      std::vector<size_t> stack{start};
      visited[start] = true;
      while (!stack.empty()) {
        const size_t u = stack.back();
        stack.pop_back();
        comp.push_back(u);
        for (size_t nb : neighbors[u]) {
          if (!visited[nb]) {
            visited[nb] = true;
            stack.push_back(nb);
          }
        }
      }
      std::sort(comp.begin(), comp.end());

      if (comp.size() == 1) {
        const size_t u = comp[0];
        final_choice[u] = allowed[u][0] ? 0 : 1;
        continue;
      }

      const auto sat = solveComponent2Sat(comp, allowed, all_conflicts);
      if (!sat.has_value()) {
        all_components_ok = false;
        const size_t sample = comp.front();
        comp_err = "no legal spacing assignment around '" + hosts[sample].name + "' (component of " + std::to_string(comp.size()) + " hosts)";
        break;
      }
      const auto opt = optimizeComponentAssignment(comp, allowed, all_conflicts, prefer_outer, *sat);
      for (size_t k = 0; k < comp.size(); ++k) {
        final_choice[comp[k]] = opt[k];
      }
    }

    if (all_components_ok) {
      BondPadSolution sol;
      sol.valid = true;
      sol.scheme_name = scheme.name;
      sol.assignments.reserve(n);
      for (size_t i = 0; i < n; ++i) {
        sol.assignments.push_back({hosts[i].instance_idx, variant_names[i][final_choice[i]]});
      }
      return sol;
    }
    const bool caused_by_core = feasible_ignoring_core();
    if (caused_by_core) {
      comp_err += "; inner-row variant was blocked by core clearance (requires die_builder.margin >= " + formatUm(scheme_req_margin, dbu) + " um)";
      any_core_margin_violation = true;
    }
    scheme_errors.push_back(scheme.name + ": " + comp_err);
  }

  failure.valid = false;
  failure.core_margin_violation = any_core_margin_violation;
  std::ostringstream oss;
  oss << "No bondpad scheme fits this IO ring";
  for (size_t i = 0; i < scheme_errors.size(); ++i) {
    oss << (i == 0 ? ": " : " | ") << scheme_errors[i];
  }
  failure.error = oss.str();
  return failure;
}

IOCellPlacer::BondPadSolution IOCellPlacer::solveBondPadsForSidePlans(const std::array<SidePlan, 4>& sides, const std::string& only_scheme) const
{
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& masters = db.get_cell_master_map();
  const auto& instances = db.get_instance_list();
  std::vector<BondPadHost> hosts;

  for (size_t s = 0; s < kEdges.size(); ++s) {
    const auto& edge = kEdges[s];
    // Pre-number power runs along the same sort order as normalizePowerInstanceNames() so exclusions match.
    std::map<std::string, int32_t> power_seq;
    struct ExpandedPlanRun
    {
      const CellRun* run = nullptr;
      int64_t offset = 0;
      std::string planned_name;
    };
    std::vector<ExpandedPlanRun> expanded;
    for (const auto& run : sides[s].runs) {
      if (run.role == Role::kFiller) {
        continue;
      }
      const auto& master = masters.at(run.master);
      int64_t offset = run.offset;
      for (int32_t j = 0; j < run.count; ++j) {
        std::string hname = run.name;
        if (hname.empty() && run.instance_idx >= 0) {
          hname = instances[run.instance_idx].get_name();
        }
        expanded.push_back({&run, offset, std::move(hname)});
        offset += master.get_width();
      }
    }
    // Match normalizePowerInstanceNames() ordering: bottom/top sort by ascending x, left/right by descending y.
    std::vector<size_t> order(expanded.size());
    for (size_t k = 0; k < expanded.size(); ++k) {
      order[k] = k;
    }
    if (edge.type == IOEdgeType::kTop || edge.type == IOEdgeType::kRight) {
      std::reverse(order.begin(), order.end());
    }
    for (size_t idx : order) {
      auto& item = expanded[idx];
      if (!item.planned_name.empty()) {
        continue;
      }
      if (const auto* pm = powerMember(item.run->master); pm != nullptr) {
        const int32_t seq = power_seq[pm->prefix]++;
        item.planned_name = "IO_POWER_" + pm->prefix + "_" + std::string(edge.name) + "_" + std::to_string(seq);
      } else {
        item.planned_name = std::string(edge.name) + "_" + item.run->master + "_" + std::to_string(item.offset);
      }
    }

    for (const auto& item : expanded) {
      const auto& run = *item.run;
      auto kind_it = _definition.bond_pads.hosts.find(run.master);
      if (kind_it == _definition.bond_pads.hosts.end()) {
        continue;
      }
      if (isExcludedBondHost(run.instance_idx, item.planned_name)) {
        continue;
      }
      // Also check netlist-normalized power alias (<prefix>_<edge>_<seq>) when prefix matches.
      if (item.planned_name.starts_with("IO_POWER_") && isExcludedBondHost(-1, item.planned_name.substr(9))) {
        continue;
      }
      const auto& master = masters.at(run.master);
      const PlacementOrientation orient = run.orient == PlacementOrientation::kNone ? edge.orient : run.orient;
      const int32_t placed_w = isRotated(orient) ? master.get_height() : master.get_width();
      const int32_t placed_h = isRotated(orient) ? master.get_width() : master.get_height();
      int64_t x = die.get_ll_x();
      int64_t y = die.get_ll_y();
      switch (edge.type) {
        case IOEdgeType::kBottom:
          x += item.offset;
          break;
        case IOEdgeType::kRight:
          x = die.get_ur_x() - placed_w;
          y += item.offset;
          break;
        case IOEdgeType::kTop:
          x = die.get_ur_x() - item.offset - placed_w;
          y = die.get_ur_y() - placed_h;
          break;
        case IOEdgeType::kLeft:
          y = die.get_ur_y() - item.offset - placed_h;
          break;
        default:
          break;
      }
      hosts.push_back(BondPadHost{run.instance_idx,
                                  item.planned_name,
                                  kind_it->second,
                                  s,
                                  item.offset,
                                  static_cast<int32_t>(x),
                                  static_cast<int32_t>(y),
                                  master.get_width(),
                                  master.get_height(),
                                  orient,
                                  isCoreOrSourcePGMaster(run.master)});
    }
  }
  return solveBondPads(hosts, only_scheme);
}

IOCellPlacer::BondPadSolution IOCellPlacer::solveBondPadsForPlacedHosts(const std::string& only_scheme) const
{
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& masters = db.get_cell_master_map();
  const auto& instances = db.get_instance_list();
  std::vector<BondPadHost> hosts;

  for (size_t idx = 0; idx < instances.size(); ++idx) {
    const auto& inst = instances[idx];
    if (inst.is_delete_instance() || !inst.get_placed() || isGeneratedBondPad(inst) || isBondPadMaster(inst.get_master_name())) {
      continue;
    }
    auto kind_it = _definition.bond_pads.hosts.find(inst.get_master_name());
    if (kind_it == _definition.bond_pads.hosts.end()) {
      continue;
    }
    const auto& master = masters.at(inst.get_master_name());
    if (master.get_corner() || master.get_pad_filler()) {
      continue;
    }
    if (isExcludedBondHost(static_cast<int32_t>(idx), inst.get_name())) {
      continue;
    }
    const auto& rect = inst.get_bounding_rect();
    size_t edge_idx = 4;
    int64_t offset = 0;
    if (rect.get_ll_y() == die.get_ll_y()) {
      edge_idx = 0;
      offset = int64_t{rect.get_ll_x()} - die.get_ll_x();
    } else if (rect.get_ur_x() == die.get_ur_x()) {
      edge_idx = 1;
      offset = int64_t{rect.get_ll_y()} - die.get_ll_y();
    } else if (rect.get_ur_y() == die.get_ur_y()) {
      edge_idx = 2;
      offset = int64_t{die.get_ur_x()} - rect.get_ur_x();
    } else if (rect.get_ll_x() == die.get_ll_x()) {
      edge_idx = 3;
      offset = int64_t{die.get_ur_y()} - rect.get_ur_y();
    } else {
      // Only IO ring cells abutting a die edge are eligible bondpad hosts.
      continue;
    }
    hosts.push_back(BondPadHost{static_cast<int32_t>(idx),
                                inst.get_name(),
                                kind_it->second,
                                edge_idx,
                                offset,
                                inst.get_x(),
                                inst.get_y(),
                                master.get_width(),
                                master.get_height(),
                                inst.get_orient(),
                                isCoreOrSourcePGMaster(inst.get_master_name())});
  }
  std::sort(hosts.begin(), hosts.end(), [](const BondPadHost& a, const BondPadHost& b) {
    return std::tie(a.edge_idx, a.offset, a.name) < std::tie(b.edge_idx, b.offset, b.name);
  });
  return solveBondPads(hosts, only_scheme);
}

void IOCellPlacer::finalizeAutoBondPadPlan(IORingPlan& plan, const std::array<SidePlan, 4>& base_sides, const std::array<int64_t, 4>& base_free,
                                           const std::array<int64_t, 4>& tails, const std::array<std::optional<int64_t>, 4>& desired_centers,
                                           const std::vector<size_t>& active_filler_indices, const std::vector<int64_t>& filler_widths, int64_t filler_gcd,
                                           const FillerDecomposer& decompose_filler) const
{
  if (!_config.io_cell_bond_pad.enable || !_definition.bond_pads.configured || !plan.capacity.fits) {
    return;
  }
  const auto& db = FPDM.getDatabase();
  const auto& die = db.get_die();
  const auto& core = db.get_core();
  const auto& masters = db.get_cell_master_map();
  const auto& instances = db.get_instance_list();
  const int64_t corner = masters.at(_definition.corner_master_name).get_width();
  const int32_t dbu = std::max(1, db.get_micron_dbu());
  const int64_t min_spacing = micronToDbu(_definition.bond_pads.min_spacing_micron);
  const int64_t power_spacing = micronToDbu(_config.io_cell_power_spacing_micron);
  const bool check_pg_proj = _config.pg_io_core_connect.enabled && core.get_width() > 0 && core.get_height() > 0;
  const int64_t min_pg_overlap = std::max<int64_t>(1, 4 * dbu);

  auto expand_side = [&](size_t s, const SidePlan& side) -> std::vector<CellRun> {
    std::vector<CellRun> cells;
    for (const auto& run : side.runs) {
      if (run.role == Role::kFiller) {
        continue;
      }
      const int64_t w = masters.at(run.master).get_width();
      for (int32_t j = 0; j < run.count; ++j) {
        CellRun single = run;
        single.count = 1;
        single.offset = run.offset + j * w;
        if (single.name.empty() && single.instance_idx >= 0) {
          single.name = instances[single.instance_idx].get_name();
        }
        cells.push_back(std::move(single));
      }
    }
    // Annotate unnamed power runs with their planned normalized names so exclusions match across all passes.
    std::map<std::string, int32_t> power_seq;
    std::vector<size_t> order(cells.size());
    for (size_t k = 0; k < cells.size(); ++k) {
      order[k] = k;
    }
    if (kEdges[s].type == IOEdgeType::kTop || kEdges[s].type == IOEdgeType::kRight) {
      std::reverse(order.begin(), order.end());
    }
    for (size_t idx : order) {
      if (!cells[idx].name.empty()) {
        continue;
      }
      if (const auto* pm = powerMember(cells[idx].master); pm != nullptr) {
        const int32_t seq = power_seq[pm->prefix]++;
        cells[idx].name = "IO_POWER_" + pm->prefix + "_" + std::string(kEdges[s].name) + "_" + std::to_string(seq);
      }
    }
    return cells;
  };

  auto is_cell_bonded = [&](const CellRun& cell) -> bool {
    if (!_definition.bond_pads.hosts.contains(cell.master)) {
      return false;
    }
    if (isExcludedBondHost(cell.instance_idx, cell.name)) {
      return false;
    }
    if (cell.name.starts_with("IO_POWER_") && isExcludedBondHost(-1, cell.name.substr(9))) {
      return false;
    }
    return true;
  };

  // Validate consecutive power-package spacing (matching validateFileSide) on reconstructed cells + gaps.
  auto check_power_spacing = [&](const std::vector<CellRun>& cells, const std::vector<int64_t>& gaps) -> bool {
    const size_t n_members = _definition.power_members.size();
    if (n_members == 0) {
      return true;
    }
    size_t power_count = 0;
    int64_t previous_end = 0;
    int64_t cursor = 0;
    for (size_t k = 0; k < cells.size(); ++k) {
      const int64_t w = masters.at(cells[k].master).get_width();
      if (powerMember(cells[k].master) != nullptr) {
        if (power_count > 0 && power_count % n_members == 0 && cursor - previous_end > power_spacing) {
          return false;
        }
        ++power_count;
        previous_end = cursor + w;
      }
      cursor += w;
      if (k < gaps.size()) {
        cursor += gaps[k];
      }
    }
    return true;
  };

  auto append_exact_fillers = [&](std::vector<CellRun>& runs, int64_t& cursor, int64_t gap) -> bool {
    if (gap < 0) {
      return false;
    }
    if (gap == 0) {
      return true;
    }
    const auto [length, counts] = decompose_filler(gap);
    if (length != gap) {
      return false;
    }
    for (size_t j = 0; j < counts.size(); ++j) {
      if (counts[j] > 0) {
        runs.push_back({Role::kFiller, _definition.filler_masters[active_filler_indices[j]].master_name, cursor, static_cast<int32_t>(counts[j])});
        cursor += counts[j] * filler_widths[j];
      }
    }
    return true;
  };

  // Per-layer tangential PG rail spans [x0, x1] in master bbox-local coordinates (matching IOCoreTasks.hpp).
  auto core_pg_layer_spans = [&](const std::string& master_name) -> std::vector<std::pair<int64_t, int64_t>> {
    const auto& master = masters.at(master_name);
    const auto* member = powerMember(master_name);
    const auto& allowed_layers = _config.pg_io_core_connect.pin_layers;
    std::map<std::string, std::pair<int64_t, int64_t>> by_layer;
    for (const auto& shape : master.get_pg_pin_shapes()) {
      if (member != nullptr && !member->pin_name.empty() && shape.get_pin_name() != member->pin_name) {
        continue;
      }
      if (!db.get_routing_layer_name_to_idx_map().contains(shape.get_layer_name())) {
        continue;
      }
      if (!allowed_layers.empty() && std::ranges::find(allowed_layers, shape.get_layer_name()) == allowed_layers.end()) {
        continue;
      }
      auto [it, inserted] = by_layer.emplace(shape.get_layer_name(), std::pair<int64_t, int64_t>{shape.get_ll_x(), shape.get_ur_x()});
      if (!inserted) {
        it->second.first = std::min<int64_t>(it->second.first, shape.get_ll_x());
        it->second.second = std::max<int64_t>(it->second.second, shape.get_ur_x());
      }
    }
    std::vector<std::pair<int64_t, int64_t>> spans;
    spans.reserve(by_layer.size());
    for (const auto& [_, span] : by_layer) {
      if (span.first < span.second) {
        spans.push_back(span);
      }
    }
    if (spans.empty()) {
      spans.emplace_back(0, master.get_width());
    }
    return spans;
  };

  // Compute unmodified feasible leading shift window [pg_lo, pg_hi] so every selected core PG rail overlaps core tangentially.
  auto pg_lead_window = [&](size_t s, const std::vector<CellRun>& cells, const std::vector<int64_t>& gaps, int64_t slack) -> std::pair<int64_t, int64_t> {
    int64_t lo = 0;
    int64_t hi = slack;
    if (!check_pg_proj) {
      return {lo, hi};
    }
    const Edge& edge = kEdges[s];
    int64_t rel = 0;
    for (size_t k = 0; k < cells.size(); ++k) {
      const int64_t w = masters.at(cells[k].master).get_width();
      if (isCorePGMaster(cells[k].master)) {
        for (const auto& [px0, px1] : core_pg_layer_spans(cells[k].master)) {
          const int64_t pw = std::max<int64_t>(1, px1 - px0);
          const int64_t req = std::min<int64_t>(pw / 2, min_pg_overlap);
          const int64_t r0 = rel + px0;
          const int64_t r1 = rel + px1;
          int64_t cell_lo = 0;
          int64_t cell_hi = slack;
          switch (edge.type) {
            case IOEdgeType::kBottom:
              cell_lo = (int64_t{core.get_ll_x()} + req) - (int64_t{die.get_ll_x()} + corner + r1);
              cell_hi = (int64_t{core.get_ur_x()} - req) - (int64_t{die.get_ll_x()} + corner + r0);
              break;
            case IOEdgeType::kRight:
              cell_lo = (int64_t{core.get_ll_y()} + req) - (int64_t{die.get_ll_y()} + corner + r1);
              cell_hi = (int64_t{core.get_ur_y()} - req) - (int64_t{die.get_ll_y()} + corner + r0);
              break;
            case IOEdgeType::kTop:
              cell_lo = (int64_t{die.get_ur_x()} - corner - r1) - (int64_t{core.get_ur_x()} - req);
              cell_hi = (int64_t{die.get_ur_x()} - corner - r0) - (int64_t{core.get_ll_x()} + req);
              break;
            case IOEdgeType::kLeft:
              cell_lo = (int64_t{die.get_ur_y()} - corner - r1) - (int64_t{core.get_ur_y()} - req);
              cell_hi = (int64_t{die.get_ur_y()} - corner - r0) - (int64_t{core.get_ll_y()} + req);
              break;
            default:
              break;
          }
          lo = std::max(lo, cell_lo);
          hi = std::min(hi, cell_hi);
        }
      }
      rel += w;
      if (k < gaps.size()) {
        rel += gaps[k];
      }
    }
    return {lo, hi};
  };

  auto is_exact_gap = [&](int64_t gap) -> bool { return gap == 0 || (gap > 0 && decompose_filler(gap).first == gap); };

  // Build one side by finding the closest filler-exact (lead, trail) pair inside the feasible [lo, hi] window.
  auto build_side = [&](size_t s, const std::vector<CellRun>& cells, const std::vector<int64_t>& gaps, int64_t min_corner_reserve,
                        bool center_when_free, SidePlan& out) -> bool {
    int64_t span = 0;
    for (size_t k = 0; k < cells.size(); ++k) {
      span += masters.at(cells[k].master).get_width();
      if (k < gaps.size()) {
        span += gaps[k];
      }
    }
    const int64_t line_len = kEdges[s].length() - 2 * corner;
    const int64_t rem = line_len - span;
    if (rem < tails[s]) {
      return false;
    }
    const int64_t slack = rem - tails[s];
    const auto [pg_lo, pg_hi] = pg_lead_window(s, cells, gaps, slack);
    // Reject immediately if core-PG projection window is empty; never clamp an impossible interval.
    if (pg_lo > pg_hi || pg_hi < 0 || pg_lo > slack) {
      return false;
    }
    const int64_t hard_lo = std::max<int64_t>(0, pg_lo);
    const int64_t hard_hi = std::min<int64_t>(slack, pg_hi);
    int64_t lo = hard_lo;
    int64_t hi = hard_hi;
    if (min_corner_reserve > 0) {
      const int64_t r_lo = std::max(hard_lo, min_corner_reserve);
      const int64_t r_hi = std::min(hard_hi, slack - min_corner_reserve);
      if (r_lo <= r_hi) {
        lo = r_lo;
        hi = r_hi;
      }
    }
    int64_t desired = lo;
    if (desired_centers[s].has_value()) {
      desired = std::clamp<int64_t>(*desired_centers[s] - (corner + span / 2), lo, hi);
    } else if (center_when_free) {
      desired = std::clamp<int64_t>(slack / 2, lo, hi);
    }

    auto find_exact_lead = [&](int64_t w_lo, int64_t w_hi, int64_t target) -> std::optional<int64_t> {
      if (w_lo > w_hi) {
        return std::nullopt;
      }
      target = std::clamp(target, w_lo, w_hi);
      auto valid_lead = [&](int64_t cand) -> bool {
        if (cand < w_lo || cand > w_hi) {
          return false;
        }
        const int64_t trail = rem - cand;
        return trail >= tails[s] && is_exact_gap(cand) && is_exact_gap(trail);
      };
      if (valid_lead(target)) {
        return target;
      }
      const int64_t snapped = decompose_filler(target).first;
      if (valid_lead(snapped)) {
        return snapped;
      }
      const int64_t base = (target / filler_gcd) * filler_gcd;
      for (int64_t step = 0; step <= 64; ++step) {
        const int64_t delta = step * filler_gcd;
        if (valid_lead(base + delta)) {
          return base + delta;
        }
        if (step > 0 && valid_lead(base - delta)) {
          return base - delta;
        }
      }
      if (valid_lead(w_lo)) {
        return w_lo;
      }
      if (valid_lead(w_hi)) {
        return w_hi;
      }
      return std::nullopt;
    };

    auto chosen_lead = find_exact_lead(lo, hi, desired);
    if (!chosen_lead.has_value() && (lo != hard_lo || hi != hard_hi)) {
      chosen_lead = find_exact_lead(hard_lo, hard_hi, desired);
    }
    if (!chosen_lead.has_value()) {
      return false;
    }
    const int64_t lead = *chosen_lead;
    const int64_t trail = rem - lead;

    out = base_sides[s];
    out.runs.clear();
    out.active_span = span;
    int64_t cursor = corner;
    if (!append_exact_fillers(out.runs, cursor, lead)) {
      return false;
    }
    for (size_t k = 0; k < cells.size(); ++k) {
      CellRun cell = cells[k];
      cell.offset = cursor;
      out.runs.push_back(cell);
      cursor += masters.at(cell.master).get_width();
      if (k < gaps.size() && gaps[k] > 0) {
        if (!append_exact_fillers(out.runs, cursor, gaps[k])) {
          return false;
        }
      }
    }
    if (!append_exact_fillers(out.runs, cursor, trail)) {
      return false;
    }
    return cursor + corner == kEdges[s].length();
  };

  auto check_plan_pg_projection = [&](const std::array<SidePlan, 4>& sides) -> bool {
    if (!check_pg_proj) {
      return true;
    }
    for (size_t s = 0; s < 4; ++s) {
      const auto cells = expand_side(s, sides[s]);
      if (cells.empty()) {
        continue;
      }
      std::vector<int64_t> gaps(cells.size() > 1 ? cells.size() - 1 : 0, 0);
      for (size_t k = 0; k + 1 < cells.size(); ++k) {
        gaps[k] = cells[k + 1].offset - (cells[k].offset + masters.at(cells[k].master).get_width());
      }
      const int64_t actual_lead = cells.front().offset - corner;
      const int64_t line_len = kEdges[s].length() - 2 * corner;
      const int64_t span = (cells.back().offset + masters.at(cells.back().master).get_width()) - cells.front().offset;
      const int64_t slack = line_len - span - tails[s];
      const auto [pg_lo, pg_hi] = pg_lead_window(s, cells, gaps, slack);
      if (pg_lo > pg_hi || actual_lead < pg_lo || actual_lead > pg_hi) {
        return false;
      }
    }
    return true;
  };

  std::array<std::vector<CellRun>, 4> side_cells;
  for (size_t s = 0; s < 4; ++s) {
    side_cells[s] = expand_side(s, base_sides[s]);
  }

  BondPadSolution last_solution;
  bool has_last_solution = false;
  auto record_failure = [&](BondPadSolution&& sol) {
    if (!has_last_solution || (!last_solution.core_margin_violation && sol.core_margin_violation) || last_solution.error.empty()) {
      last_solution = std::move(sol);
      has_last_solution = true;
    }
  };

  // Track exact perimeter requirement per side across schemes so auto_resize gets true deficits.
  std::array<int64_t, 4> best_required_line{};
  for (size_t s = 0; s < 4; ++s) {
    best_required_line[s] = std::numeric_limits<int64_t>::max();
  }
  auto update_required_lines = [&](const std::array<int64_t, 4>& req_lines) {
    int64_t cur_max = 0;
    int64_t new_max = 0;
    for (size_t s = 0; s < 4; ++s) {
      cur_max = std::max(cur_max, best_required_line[s]);
      new_max = std::max(new_max, req_lines[s]);
    }
    if (new_max < cur_max) {
      best_required_line = req_lines;
    }
  };

  auto accept_plan = [&](std::array<SidePlan, 4>&& accepted) {
    plan.sides = std::move(accepted);
    for (size_t s = 0; s < 4; ++s) {
      const int64_t line_len = plan.capacity.sides[s].line_length;
      plan.capacity.sides[s].free_length = std::max<int64_t>(0, line_len - plan.sides[s].active_span);
      plan.capacity.sides[s].required_line = plan.sides[s].active_span + tails[s];
      plan.capacity.sides[s].deficit = 0;
    }
  };

  // Iterate all configured schemes in order (single_row -> staggered -> any additional custom schemes).
  for (const auto& scheme : _definition.bond_pads.schemes) {
    if (scheme.name == "single_row") {
      // Phase B1: Compact single_row (must also respect core PG projection).
      if (check_plan_pg_projection(plan.sides)) {
        auto sol = solveBondPadsForSidePlans(plan.sides, scheme.name);
        if (sol.valid) {
          return;
        }
        record_failure(std::move(sol));
      }
      // Phase B2: Spread bonded hosts for single_row when perimeter has slack & power spacing stays valid.
      if (_config.io_cell_bond_pad.spread_for_single_row) {
        std::array<SidePlan, 4> spread_sides;
        std::array<int64_t, 4> spread_req{};
        bool all_fit = true;
        bool spacing_ok = true;
        for (size_t s = 0; s < 4; ++s) {
          const auto& cells = side_cells[s];
          std::vector<int64_t> gaps(cells.size() > 1 ? cells.size() - 1 : 0, 0);
          int64_t cursor = 0;
          bool has_prev_bonded = false;
          int64_t prev_fp_max_x = std::numeric_limits<int64_t>::lowest();
          for (size_t k = 0; k < cells.size(); ++k) {
            const int64_t w = masters.at(cells[k].master).get_width();
            if (is_cell_bonded(cells[k])) {
              const std::string& kind = _definition.bond_pads.hosts.at(cells[k].master);
              const std::string& bp_name = scheme.variants.at(kind).front();
              const auto& fps = _definition.bond_pads.masters.at(bp_name).footprints;
              int64_t local_min_x = std::numeric_limits<int64_t>::max();
              int64_t local_max_x = std::numeric_limits<int64_t>::lowest();
              for (const auto& fp : fps) {
                local_min_x = std::min<int64_t>(local_min_x, fp.get_ll_x());
                local_max_x = std::max<int64_t>(local_max_x, fp.get_ur_x());
              }
              if (has_prev_bonded && k > 0) {
                const int64_t min_start = prev_fp_max_x + min_spacing - local_min_x;
                if (min_start > cursor) {
                  const int64_t need = decompose_filler(min_start - cursor).first;
                  gaps[k - 1] += need;
                  cursor += need;
                }
              }
              prev_fp_max_x = cursor + local_max_x;
              has_prev_bonded = true;
            }
            cursor += w;
          }
          spread_req[s] = cursor + tails[s];
          if (!check_power_spacing(cells, gaps)) {
            spacing_ok = false;
            all_fit = false;
            break;
          }
          if (!build_side(s, cells, gaps, 0, true, spread_sides[s])) {
            all_fit = false;
          }
        }
        if (spacing_ok) {
          update_required_lines(spread_req);
        }
        if (all_fit) {
          auto sol = solveBondPadsForSidePlans(spread_sides, scheme.name);
          if (sol.valid) {
            accept_plan(std::move(spread_sides));
            return;
          }
          record_failure(std::move(sol));
        }
      }
    } else if (scheme.name == "staggered") {
      // Phase C: Staggered with corner reserves, strict PG projection, and deduplicated single-pass OSC gaps.
      auto try_staggered = [&](bool center, int64_t corner_reserve, bool add_osc_gaps) -> bool {
        std::array<SidePlan, 4> cand;
        std::array<int64_t, 4> stag_req{};
        bool all_built = true;
        for (size_t s = 0; s < 4; ++s) {
          const auto& cells = side_cells[s];
          std::vector<int64_t> gaps(cells.size() > 1 ? cells.size() - 1 : 0, 0);
          if (add_osc_gaps && cells.size() >= 2) {
            // Single forward pass: allocate only the positive residual gap per conflicting pair (adjacent or 2-hop).
            auto fp_x_range = [&](const std::string& bp_name) -> std::pair<int64_t, int64_t> {
              int64_t mn = std::numeric_limits<int64_t>::max();
              int64_t mx = std::numeric_limits<int64_t>::lowest();
              for (const auto& fp : _definition.bond_pads.masters.at(bp_name).footprints) {
                mn = std::min<int64_t>(mn, fp.get_ll_x());
                mx = std::max<int64_t>(mx, fp.get_ur_x());
              }
              return {mn, mx};
            };
            for (size_t p = 0; p < cells.size(); ++p) {
              if (!is_cell_bonded(cells[p])) {
                continue;
              }
              const auto& vp = scheme.variants.at(_definition.bond_pads.hosts.at(cells[p].master));
              const int64_t wp = masters.at(cells[p].master).get_width();
              const auto [p_min_x, p_max_x] = fp_x_range(vp.front());
              for (size_t hop = 1; hop <= 2 && p + hop < cells.size(); ++hop) {
                const size_t q = p + hop;
                if (!is_cell_bonded(cells[q])) {
                  continue;
                }
                const auto& vq = scheme.variants.at(_definition.bond_pads.hosts.at(cells[q].master));
                const bool both_single = (vp.size() == 1 && vq.size() == 1);
                const bool one_single_2hop = (hop == 2 && (vp.size() == 1 || vq.size() == 1));
                if (!both_single && !one_single_2hop) {
                  continue;
                }
                const auto [q_min_x, q_max_x] = fp_x_range(vq.front());
                (void)q_max_x;
                int64_t existing_sep = 0;
                for (size_t m = p + 1; m < q; ++m) {
                  existing_sep += masters.at(cells[m].master).get_width();
                }
                for (size_t m = p; m < q; ++m) {
                  existing_sep += gaps[m];
                }
                const int64_t need_raw = (p_max_x - wp) + min_spacing - q_min_x - existing_sep;
                if (need_raw > 0) {
                  const int64_t add = decompose_filler(need_raw).first;
                  gaps[q - 1] += add;
                }
              }
            }
          }
          int64_t span = 0;
          for (size_t k = 0; k < cells.size(); ++k) {
            span += masters.at(cells[k].master).get_width();
            if (k < gaps.size()) {
              span += gaps[k];
            }
          }
          stag_req[s] = span + tails[s] + 2 * corner_reserve;
          if (!check_power_spacing(cells, gaps) || !build_side(s, cells, gaps, corner_reserve, center, cand[s])) {
            all_built = false;
          }
        }
        if (add_osc_gaps || corner_reserve > 0) {
          update_required_lines(stag_req);
        }
        if (!all_built) {
          return false;
        }
        auto sol = solveBondPadsForSidePlans(cand, scheme.name);
        if (sol.valid) {
          accept_plan(std::move(cand));
          return true;
        }
        record_failure(std::move(sol));
        return false;
      };

      const int64_t step10 = 10 * dbu;
      const int64_t step25 = 25 * dbu;
      const int64_t step40 = 40 * dbu;
      if (try_staggered(/*center=*/true, 0, /*add_osc_gaps=*/false) || try_staggered(/*center=*/false, 0, /*add_osc_gaps=*/false)
          || try_staggered(/*center=*/true, step10, /*add_osc_gaps=*/false) || try_staggered(/*center=*/true, step25, /*add_osc_gaps=*/false)
          || try_staggered(/*center=*/true, step40, /*add_osc_gaps=*/false) || try_staggered(/*center=*/true, step10, /*add_osc_gaps=*/true)
          || try_staggered(/*center=*/true, step40, /*add_osc_gaps=*/true)) {
        return;
      }
    } else {
      // Any additional user-configured scheme: evaluate consistently on compact and centered rings.
      if (check_plan_pg_projection(plan.sides)) {
        auto sol = solveBondPadsForSidePlans(plan.sides, scheme.name);
        if (sol.valid) {
          return;
        }
        record_failure(std::move(sol));
      }
      std::array<SidePlan, 4> centered;
      bool all_built = true;
      for (size_t s = 0; s < 4; ++s) {
        const auto& cells = side_cells[s];
        std::vector<int64_t> gaps(cells.size() > 1 ? cells.size() - 1 : 0, 0);
        if (!build_side(s, cells, gaps, 0, true, centered[s])) {
          all_built = false;
          break;
        }
      }
      if (all_built) {
        auto sol = solveBondPadsForSidePlans(centered, scheme.name);
        if (sol.valid) {
          accept_plan(std::move(centered));
          return;
        }
        record_failure(std::move(sol));
      }
    }
  }

  // Phase D: Separate verified core_margin failures (never blindly resize die) from genuine perimeter deficits.
  plan.capacity.fits = false;
  if (has_last_solution && last_solution.core_margin_violation) {
    plan.capacity.error = last_solution.error;
    return;
  }

  const int64_t fallback_reserve = std::max<int64_t>(20 * dbu, decompose_filler(20 * dbu).first);
  bool bumped = false;
  for (size_t s = 0; s < 4; ++s) {
    int64_t target_line = best_required_line[s];
    if (target_line == std::numeric_limits<int64_t>::max()) {
      target_line = base_sides[s].active_span + tails[s] + 2 * fallback_reserve;
    }
    const int64_t avail_line = plan.capacity.sides[s].line_length;
    if (target_line > avail_line || base_free[s] < tails[s] + 2 * fallback_reserve) {
      const int64_t need_line = std::max(target_line, base_sides[s].active_span + tails[s] + 2 * fallback_reserve);
      const int64_t need_dim = need_line + 2 * corner;
      plan.capacity.sides[s].required_line = std::max(plan.capacity.sides[s].required_line, need_line);
      plan.capacity.sides[s].deficit = std::max<int64_t>(0, need_line - avail_line);
      plan.capacity.sides[s].error = "Insufficient corner/bondpad clearance";
      plan.capacity.active_spans_fit = false;
      if (need_dim <= INT32_MAX) {
        auto& dim = kEdges[s].horizontal ? plan.capacity.required_die_width_dbu : plan.capacity.required_die_height_dbu;
        dim = std::max(dim, static_cast<int32_t>(need_dim));
        bumped = true;
      }
    }
  }
  if (!bumped) {
    plan.capacity.error = has_last_solution && !last_solution.error.empty() ? last_solution.error : "No legal bondpad assignment fits this IO ring.";
  }
}

void IOCellPlacer::placeBondPads()
{
  if (!_config.io_cell_bond_pad.enable) {
    return;
  }
  const BondPadSolution sol = solveBondPadsForPlacedHosts();
  if (!sol.valid) {
    FPLOG.error(Loc::current(), sol.error);
  }
  if (sol.assignments.empty()) {
    FPLOG.info(Loc::current(), "Bondpad placement enabled: 0 bondable IO hosts found.");
    return;
  }

  auto& db = FPDM.getDatabase();
  const auto& masters = db.get_cell_master_map();
  std::map<std::string, int32_t> counts;

  // Snapshot host coordinates/orientations before createPhysicalInstance may reallocate the instance vector.
  struct MaterializeSpec
  {
    std::string bond_name;
    std::string bond_master;
    int32_t x = 0;
    int32_t y = 0;
    PlacementOrientation orient = PlacementOrientation::kN;
  };
  std::vector<MaterializeSpec> specs;
  specs.reserve(sol.assignments.size());
  for (const auto& assignment : sol.assignments) {
    const auto& host = db.get_instance_list().at(assignment.host_instance_idx);
    specs.push_back(MaterializeSpec{"IO_BOND_" + host.get_name(), assignment.bond_master, host.get_x(), host.get_y(), host.get_orient()});
  }

  for (const auto& spec : specs) {
    const auto& master = masters.at(spec.bond_master);
    const int32_t placed_w = isRotated(spec.orient) ? master.get_height() : master.get_width();
    const int32_t placed_h = isRotated(spec.orient) ? master.get_width() : master.get_height();
    Instance& bond = createPhysicalInstance(spec.bond_name, spec.bond_master);
    bond.set_coord(spec.x, spec.y);
    bond.set_orient(spec.orient);
    bond.set_bounding_rect(spec.x, spec.y, spec.x + placed_w, spec.y + placed_h);
    bond.set_fixed(true);
    bond.set_placed(true);
    bond.set_delete_instance(false);
    bond.set_placement_updated(!bond.is_new_instance());
    ++counts[spec.bond_master];
  }

  std::ostringstream summary;
  summary << "Placed " << specs.size() << " bondpad(s) using scheme '" << sol.scheme_name << "' (";
  bool first = true;
  for (const auto& [mname, cnt] : counts) {
    if (!first) {
      summary << ", ";
    }
    first = false;
    summary << mname << "=" << cnt;
  }
  summary << ").";
  FPLOG.info(Loc::current(), summary.str());
}

}  // namespace ifp

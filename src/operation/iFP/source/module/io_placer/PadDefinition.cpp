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
#include <cctype>
#include <cmath>
#include <optional>
#include <tuple>

#include "DataManager.hpp"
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

bool IOCellPlacer::isSignalMaster(const std::string& master) const
{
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

}  // namespace ifp

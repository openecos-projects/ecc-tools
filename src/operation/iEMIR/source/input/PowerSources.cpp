// SPDX-License-Identifier: MulanPSL-2.0
#include "PowerSources.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>
#include <numeric>
#include <set>
#include <sstream>
#include <stdexcept>

namespace iemir {
namespace {

int32_t parseCoordinateDbu(const std::string& token, int32_t micron_dbu, const std::string& context)
{
  double value = 0.0;
  std::size_t end = 0;
  try {
    value = std::stod(token, &end);
  } catch (const std::exception&) {
    throw std::runtime_error(context + ": invalid coordinate: " + token);
  }
  const double dbu = std::round(value * static_cast<double>(micron_dbu));
  if (end != token.size() || !std::isfinite(value) || !std::isfinite(dbu)
      || dbu < std::numeric_limits<int32_t>::min() || dbu > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error(context + ": coordinate outside finite DBU range: " + token);
  }
  return static_cast<int32_t>(dbu);
}

PowerSource parsePlocRecord(const std::vector<std::string>& fields, int32_t micron_dbu, const std::string& context)
{
  if (fields.size() != 5) {
    throw std::runtime_error(context + ": expected five columns 'name x_um y_um layer net'");
  }
  PowerSource source;
  source.name = fields[0];
  source.location = {
      parseCoordinateDbu(fields[1], micron_dbu, context),
      parseCoordinateDbu(fields[2], micron_dbu, context),
  };
  source.layer_name = fields[3];
  source.net_name = fields[4];
  return source;
}

}  // namespace

std::vector<PowerSource> readPlocFiles(const std::vector<std::filesystem::path>& paths, int32_t micron_dbu)
{
  if (micron_dbu <= 0) {
    throw std::runtime_error("Invalid design units for supply contacts");
  }
  if (paths.empty()) {
    throw std::runtime_error("No supply contact files");
  }
  std::vector<PowerSource> sources;
  std::set<std::string> names;

  for (const auto& path : paths) {
    std::ifstream input(path);
    if (!input) {
      throw std::runtime_error("Cannot read supply contacts: " + path.string());
    }
    const std::size_t before = sources.size();
    std::string line;
    std::size_t line_number = 0;
    while (std::getline(input, line)) {
      ++line_number;
      if (const auto comment = line.find('#'); comment != std::string::npos) {
        line.erase(comment);
      }
      std::istringstream stream(line);
      std::vector<std::string> fields;
      for (std::string field; stream >> field;) {
        fields.push_back(std::move(field));
      }
      if (fields.empty()) {
        continue;
      }
      const std::string context = path.string() + ": line " + std::to_string(line_number);
      if (fields.size() == 1 && fields[0] == "*PLOC") {
        continue;
      }
      if (fields[0][0] == '*') {
        throw std::runtime_error(context + ": unsupported source section: " + fields[0]);
      }
      PowerSource source = parsePlocRecord(fields, micron_dbu, context);
      if (!names.insert(source.name).second) {
        throw std::runtime_error(context + ": duplicate supply source name: " + source.name);
      }
      sources.push_back(std::move(source));
    }
    if (input.bad()) {
      throw std::runtime_error("Failed while reading supply contacts: " + path.string());
    }
    if (sources.size() == before) {
      throw std::runtime_error(path.string() + ": no supply contacts");
    }
  }
  return sources;
}

void validatePowerSources(const std::vector<PowerSource>& sources, const Design& design)
{
  std::set<std::string> names;
  for (const auto& source : sources) {
    if (source.name.empty() || !names.insert(source.name).second) {
      throw std::runtime_error("Empty or duplicate supply source name: " + source.name);
    }
    if (source.net_name.empty()) {
      throw std::runtime_error("Supply source " + source.name + " must specify an explicit PG net");
    }
    if (design.findNet(source.net_name) == nullptr) {
      throw std::runtime_error("Supply source " + source.name + " refers to unknown PG net " + source.net_name);
    }
  }
}

namespace {

struct Rail
{
  PhysicalNet* net;
  Rect box;
  WireSegment wire;
};

bool overlaps(const Rect& a, const Rect& b)
{
  return a.low_x <= b.high_x && b.low_x <= a.high_x && a.low_y <= b.high_y && b.low_y <= a.high_y;
}

bool containsContact(const Design& design, const PinShape& pin, uint64_t pad_id, const PowerSource& contact)
{
  const auto [x, y] = contact.location;
  return pin.instance_id == pad_id && design.layerName(pin.layer_id) == contact.layer_name && pin.box.low_x <= x && x <= pin.box.high_x && pin.box.low_y <= y
         && y <= pin.box.high_y;
}

int32_t padLayer(const Design& design, const PhysicalNet& net, const PowerSource& source, const std::vector<PowerSource>& contacts)
{
  const auto pad_name = source.name.substr(0, source.name.size() - 5);
  const auto pad = design.instance_name_to_id.find(pad_name);
  if (pad == design.instance_name_to_id.end()) {
    throw std::runtime_error("IO rail requires a matching pad instance: " + pad_name);
  }
  const auto pin
      = std::find_if(net.pin_shapes.begin(), net.pin_shapes.end(), [&](const PinShape& p) { return containsContact(design, p, pad->second, source); });
  if (pin == net.pin_shapes.end()) {
    throw std::runtime_error("IO rail source is not on its own PG pin: " + source.name);
  }
  if (!net.wires.empty() || !net.vias.empty()) {
    const auto core = std::find_if(contacts.begin(), contacts.end(), [&](const auto& s) { return s.name == pad_name && s.net_name == net.name; });
    if (core == contacts.end() || std::none_of(net.pin_shapes.begin(), net.pin_shapes.end(), [&](const PinShape& p) {
          return p.pin_name == pin->pin_name && containsContact(design, p, pad->second, *core);
        })) {
      throw std::runtime_error("IO rail requires its original core contact on the same PG terminal: " + source.name);
    }
  }
  return pin->layer_id;
}

Rail makeRail(const Design& design, PhysicalNet& net, const PowerSource& source, int32_t layer, const std::array<double, 4>& coords)
{
  auto dbu = [&](double um) {
    const double value = um * design.micron_dbu;
    if (!std::isfinite(value) || value < INT32_MIN || value > INT32_MAX || std::abs(value - std::round(value)) > 1.e-6) {
      throw std::runtime_error("Off-grid IO rail coordinate for " + source.name);
    }
    return static_cast<int32_t>(std::round(value));
  };
  Rect box{dbu(coords[0]), dbu(coords[1]), dbu(coords[2]), dbu(coords[3])};
  const int64_t dx = static_cast<int64_t>(box.high_x) - box.low_x;
  const int64_t dy = static_cast<int64_t>(box.high_y) - box.low_y;
  const bool horizontal = dx > dy;
  const auto [x, y] = source.location;
  if (dx <= 0 || dy <= 0 || dx == dy || std::max(dx, dy) > INT32_MAX || x <= box.low_x || x >= box.high_x || y <= box.low_y || y >= box.high_y
      || (horizontal ? std::midpoint(box.low_y, box.high_y) != y : std::midpoint(box.low_x, box.high_x) != x)) {
    throw std::runtime_error("IO rail must be centred on its PLOC source: " + source.name);
  }
  const Point start = horizontal ? Point{box.low_x, y} : Point{x, box.low_y};
  const Point end = horizontal ? Point{box.high_x, y} : Point{x, box.high_y};
  return {&net, box, {layer, source.layer_name, start, end, static_cast<int32_t>(std::min(dx, dy)), true}};
}

void checkRailClearance(const Design& design, const Rail& rail, const std::string& name)
{
  const Rect& box = rail.box;
  for (const auto& other : design.nets) {
    for (const auto& wire : other.wires) {
      if (wire.layer_id != rail.wire.layer_id)
        continue;
      const int64_t half = (wire.width + 1LL) / 2;
      if (std::min(wire.start.x, wire.end.x) - half <= box.high_x && std::max(wire.start.x, wire.end.x) + half >= box.low_x
          && std::min(wire.start.y, wire.end.y) - half <= box.high_y && std::max(wire.start.y, wire.end.y) + half >= box.low_y) {
        throw std::runtime_error("IO rail " + name + " intersects existing routed metal on " + other.name);
      }
    }
    if (other.name == rail.net->name)
      continue;
    for (const auto& shape : other.pin_shapes) {
      if (shape.layer_id == rail.wire.layer_id && overlaps(box, shape.box)) {
        throw std::runtime_error("IO rail " + name + " touches a PG pin on " + other.name);
      }
    }
  }
}

}  // namespace

// Only the analysis copy receives these conductors. A PLOC point alone
// never creates a route or makes an unmapped load eligible for analysis.
void addIORailConductors(Design& design, const std::vector<PowerSource>& sources, const std::map<std::string, std::array<double, 4>>& boxes_um)
{
  std::vector<Rail> rails;
  for (const auto& [name, coords] : boxes_um) {
    const auto src = std::find_if(sources.begin(), sources.end(), [&](const auto& s) { return s.name == name; });
    if (src == sources.end() || !name.ends_with(":rail")) {
      throw std::runtime_error("IO rail requires a matching PLOC source named <pad>:rail: " + name);
    }
    auto net = std::find_if(design.nets.begin(), design.nets.end(), [&](const auto& n) { return n.name == src->net_name; });
    if (net == design.nets.end()) {
      throw std::runtime_error("Unknown IO rail net: " + src->net_name);
    }
    const Rail candidate = makeRail(design, *net, *src, padLayer(design, *net, *src, sources), coords);
    checkRailClearance(design, candidate, name);
    // Share one conductor between multiple pads on a run. Let GridBuilder
    // resolve same-net right-angle intersections, but reject parallel overlaps.
    bool duplicate = false;
    for (const auto& rail : rails) {
      if (rail.wire.layer_id != candidate.wire.layer_id || !overlaps(rail.box, candidate.box))
        continue;
      const bool horizontal = candidate.wire.start.y == candidate.wire.end.y;
      const bool other_horizontal = rail.wire.start.y == rail.wire.end.y;
      if (rail.net == candidate.net && horizontal != other_horizontal)
        continue;
      if (rail.net != candidate.net || rail.box != candidate.box) {
        throw std::runtime_error("Overlapping IO rail conductors for " + name);
      }
      duplicate = true;
    }
    if (!duplicate)
      rails.push_back(candidate);
  }
  for (const auto& rail : rails) {
    rail.net->wires.push_back(rail.wire);
  }
}

}  // namespace iemir

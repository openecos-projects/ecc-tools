// SPDX-License-Identifier: MulanPSL-2.0
#include "AntennaRepairEccdb.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <numeric>
#include <set>
#include <tuple>
#include <unordered_map>

#include "storage/tech/TechStore.h"
#include <utility>

#include "ACViolation.hpp"
#include "ARConfig.hpp"
#include "ARProgress.hpp"
#include "ARReporter.hpp"
#include "AntennaEccdb.h"
#include "DRCDesignSource.hpp"
#include "DRCInterface.hpp"
#include "adapters/idrc/DRCInterfaceEccdb.h"
#include "design/DesignStore.h"
#include "service/antenna/AntennaService.h"
#include "service/connectivity/ConnectivityService.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"
#include "service/geometry/RouteViaArray.h"
#include "service/instance/InstanceService.h"
#include "service/routing/RoutingService.h"

namespace eccdb::adapters {
namespace {

bool overlaps(Rect a, Rect b)
{
  return a.ll_x < b.ur_x && b.ll_x < a.ur_x && a.ll_y < b.ur_y && b.ll_y < a.ur_y;
}

bool contains(Rect outer, Rect inner)
{
  return outer.ll_x <= inner.ll_x && outer.ll_y <= inner.ll_y && outer.ur_x >= inner.ur_x && outer.ur_y >= inner.ur_y;
}

Point center(Rect a) { return {std::midpoint(a.ll_x, a.ur_x), std::midpoint(a.ll_y, a.ur_y)}; }

int64_t distance(Point a, Point b)
{
  return std::abs(int64_t{a.x} - b.x) + std::abs(int64_t{a.y} - b.y);
}

bool isSupply(LibraryMasterTermUse use)
{
  return use == LibraryMasterTermUse::kPower || use == LibraryMasterTermUse::kGround;
}

struct Diode
{
  LibraryCellMasterId master;
  LibraryMasterTermId signal;
  double diffusion = 0.0;
};

struct Site
{
  Point origin;
  DesignOrientation orientation;
};

using DrcViolations = std::multiset<std::tuple<std::string, bool, int32_t, int32_t, int32_t, int32_t, int32_t, std::set<int32_t>>>;

class DrcSession
{
 public:
  explicit DrcSession(DatabaseContext& context)
      : _source(makeDrcSource(context.design(), *context.technology(), *context.library()))
  {
    DRCI.setDesignSource(_source);
    try {
      const auto work = std::filesystem::path(MJDM.getConfig().ar_temp_directory_path) / "drc";
      DRCI.initDRC({{"-temp_directory_path", work.string()}, {"-thread_number", 1}}, true);
    } catch (...) {
      DRCI.abortDRC();
      DRCI.setDesignSource(nullptr);
      throw;
    }
  }

  ~DrcSession()
  {
    DRCI.abortDRC();
    DRCI.setDesignSource(nullptr);
  }

  DrcViolations violations() const
  {
    DrcViolations result;
    std::set<size_t> obstacles;
    const auto env = _source->environmentShapes(&obstacles);
    for (auto& item : DRCI.getViolationList(env, _source->resultShapes(), {}, {})) {
      result.emplace(item.violation_type, item.is_routing, item.layer_idx, item.ll_x, item.ll_y, item.ur_x, item.ur_y,
                     std::move(item.violation_net_set));
    }
    return result;
  }

 private:
  std::shared_ptr<idrc::DRCDesignSource> _source;
};

class Repair
{
 public:
  explicit Repair(DatabaseContext& context)
      : _context(context), _physical(context), _instances(context), _nets(context), _routing(context)
  {
  }

  imj::ARSummary run(const imj::ARConfig& config);

 private:
  std::vector<Diode> diodes(std::string_view selected) const;
  std::vector<Site> sites(const Diode& diode, Point anchor, int64_t radius) const;
  std::vector<Rect> goals(DesignNetId net, TechRoutingLayerId layer) const;
  DesignNetId supplyFor(const LibraryMasterTerm& term, Point origin) const;
  TechRoutingLayerId landingLayer(TechLayerId violation) const;
  std::optional<imj::ARPlacedDiode> insert(const Diode& diode, const Site& site, DesignNetId net, TechRoutingLayerId layer,
      const std::vector<const imj::ACViolation*>& before, int64_t radius,
      const DrcSession& drc, const DrcViolations& baseline);
  std::vector<imj::ACViolation> check(imj::ARSummary* receipt = nullptr) const;

  DatabaseContext& _context;
  PhysicalDesignService _physical;
  InstanceService _instances;
  ConnectivityService _nets;
  RoutingService _routing;
  size_t _serial = 0;
};

std::vector<imj::ACViolation> Repair::check(imj::ARSummary* receipt) const
{
  imj::MJConfigMap options;
  std::vector<imj::ACViolation> result;
  const auto coverage = imj::checkAntennaEccdb(_context, options, &result);
  if (receipt) {
    receipt->checked = coverage.checked;
    receipt->coverage_complete = coverage.coverage_complete;
    receipt->signal_net_count = coverage.net_count;
    receipt->rule_layer_count = coverage.rule_layer_count;
  }
  return result;
}

std::vector<Diode> Repair::diodes(std::string_view selected) const
{
  std::set<std::string> names;
  std::string token;
  for (const char c : selected) {
    if (c == ',' || std::isspace(static_cast<unsigned char>(c))) {
      if (!token.empty()) names.insert(std::exchange(token, {}));
    } else {
      token.push_back(c);
    }
  }
  if (!token.empty()) names.insert(std::move(token));
  std::vector<Diode> result;
  const AntennaService antenna(_context);
  _physical.forEachMaster([&](auto id, const auto& master) {
    if (master.width == 0 || master.height == 0 || master.origin_x || master.origin_y || master.core_filler
        || master.type == LibraryCellMasterType::kCoreTieHigh || master.type == LibraryCellMasterType::kCoreTieLow
        || master.type >= LibraryCellMasterType::kEndcap) return;
    if ((!names.empty() && !names.contains(master.name))
        || (names.empty() && master.type != LibraryCellMasterType::kCore && master.type != LibraryCellMasterType::kCoreAntennaCell)) return;
    LibraryMasterTermId signal;
    for (const auto term : master.terms) {
      if (isSupply(_physical.masterTerm(term).use)) continue;
      if (signal) return;
      signal = term;
    }
    if (!signal || _physical.masterPorts(signal).empty()) return;
    const auto direction = _physical.masterTerm(signal).direction;
    if (direction != LibraryMasterTermDirection::kInput && direction != LibraryMasterTermDirection::kInOut) return;
    const auto* pin = antenna.masterTermAntenna(signal);
    if (!pin) return;
    double diffusion = 0;
    bool gate = false;
    const auto visit = [&](const auto& value) {
      if (value.metric == AntennaMetric::kDiffArea) diffusion = std::max(diffusion, value.value);
      if (value.metric == AntennaMetric::kGateArea && value.value > 0) gate = true;
    };
    for (const auto& value : pin->values) visit(value);
    for (const auto& value : pin->layer_values) visit(value);
    if (const auto* model = antenna.masterTermAntennaModel(signal, "OXIDE1")) {
      for (const auto& value : model->values) visit(value);
      for (const auto& value : model->layer_values) visit(value);
    }
    if (!gate && diffusion > 0) result.push_back({id, signal, diffusion});
  });
  std::ranges::sort(result, [&](const Diode& a, const Diode& b) {
    return std::tuple{-a.diffusion, _physical.master(a.master).name} < std::tuple{-b.diffusion, _physical.master(b.master).name};
  });
  return result;
}

std::vector<Site> Repair::sites(const Diode& diode, Point anchor, int64_t radius) const
{
  std::vector<Site> result;
  const auto& master = _physical.master(diode.master);
  const auto& design = _context.design();
  const auto& constraints = design.constraintStorage();
  const auto die = _physical.dieBounds();
  std::vector<Rect> blockages;
  for (const auto id : constraints.blockages()) {
    const auto& blockage = constraints.blockage(id);
    if (blockage.kind != DesignBlockageKind::kPlacement || (blockage.flags & DesignBlockageFlag::kSoft)) continue;
    blockages.insert(blockages.end(), blockage.geometry.rects.begin(), blockage.geometry.rects.end());
  }
  _physical.forEachRow([&](auto, const DesignRow& row) {
    if (master.site && *master.site != row.site) return;
    const auto& site = _physical.site(row.site);
    if (isQuarterTurnOrientation(row.orientation) || site.width <= 0 || master.height != static_cast<uint32_t>(site.height)) return;
    const int32_t step = row.step_x > 0 ? row.step_x : site.width;
    if (master.width % step != 0 || row.repeat_count_x < master.width / step) return;
    const int64_t first = std::max<int64_t>(0, (int64_t{anchor.x} - radius - row.origin.x) / step);
    const int64_t last = std::min<int64_t>(row.repeat_count_x - master.width / step, (int64_t{anchor.x} + radius - row.origin.x) / step);
    for (uint32_t row_index = 0; row_index < std::max(row.repeat_count_y, 1u); ++row_index) {
      const int64_t y = int64_t{row.origin.y} + int64_t{row_index} * row.step_y;
      if (y < die.ll_y || y + master.height > die.ur_y || std::abs(y - anchor.y) > radius) continue;
      for (int64_t column = first; column <= last; ++column) {
        const int64_t x = int64_t{row.origin.x} + column * step;
        if (x < die.ll_x || x + master.width > die.ur_x) continue;
        const Point origin{static_cast<int32_t>(x), static_cast<int32_t>(y)};
        if (distance(origin, anchor) > radius) continue;
        const Rect bounds{origin.x, origin.y, static_cast<int32_t>(x + master.width), static_cast<int32_t>(y + master.height)};
        if (std::ranges::any_of(blockages, [&](auto blockage) { return overlaps(blockage, bounds); })) continue;
        const auto neighbors = design.instanceIndex().queryInstances(bounds);
        if (std::ranges::any_of(neighbors, [&](auto id) {
          const auto box = placedInstanceBounds(design.libraryRegistry(), _physical.instance(id));
          return box && overlaps(*box, bounds);
        })) continue;
        result.push_back({origin, row.orientation});
      }
    }
  });
  std::ranges::sort(result, [&](const auto& a, const auto& b) {
    return std::tuple{distance(a.origin, anchor), a.origin.x, a.origin.y}
           < std::tuple{distance(b.origin, anchor), b.origin.x, b.origin.y};
  });
  return result;
}

std::vector<Rect> Repair::goals(DesignNetId net, TechRoutingLayerId layer) const
{
  std::vector<Rect> result;
  const PhysicalGeometryVisitor visitor{.rectangle = [&](const auto& value) {
    if (value.layer.entity() == layer.entity()) result.push_back(value.rectangle);
  }};
  _physical.forEachNetPin(net, {
    .instance_pin = [&](auto id, const auto& term, const auto&, const auto&) {
      if (_physical.isPlaced(term.instance)) _physical.forEachPlacedInstancePinGeometry(id, visitor);
    },
    .io_pin = [&](auto id, const auto&) { _physical.forEachIoPinGeometry(id, visitor); }
  });
  _physical.design().routingStorage().forEachNetWireShape(net, [&](auto, const auto&, auto id, const auto& shape, const auto*) {
    if (const auto* via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      forEachRouteViaPlacement(*via, [&](const auto& placement) {
        if (placement.tech_via) _physical.forEachTechViaGeometry(placement.tech_via, placement.origin, placement.orientation, visitor);
        else _physical.forEachDesignViaGeometry(placement.design_via, placement.origin, placement.orientation, visitor);
      });
    } else if (shape.layer == layer && (std::holds_alternative<DesignRouteSegment>(shape.geometry)
                                 || std::holds_alternative<DesignRoutePatch>(shape.geometry))) {
      result.push_back(_physical.design().routingStorage().shapeBoundingBox(id));
    }
  });
  return result;
}

DesignNetId Repair::supplyFor(const LibraryMasterTerm& term, Point origin) const
{
  const auto use = term.use == LibraryMasterTermUse::kPower ? DesignSignalUse::kPower : DesignSignalUse::kGround;
  DesignNetId exact, closest, fallback;
  int64_t best = INT64_MAX;
  _physical.forEachSpecialNet([&](auto id, const DesignNet& net) {
    if (net.use != use) return;
    if (net.name == term.name) exact = id;
    if (!fallback || net.name < _physical.design().netlistStorage().net(fallback).name) fallback = id;
    _physical.forEachNetPin(id, {.instance_pin = [&](auto, const auto& pin, const auto& inst, const auto& master_term) {
      if (master_term.use != term.use || !_physical.isPlaced(pin.instance)) return;
      const auto cost = distance(origin, inst.origin);
      if (cost < best || (cost == best && net.name < _physical.design().netlistStorage().net(closest).name)) {
        best = cost;
        closest = id;
      }
    }});
  });
  return closest ? closest : exact ? exact : fallback;
}

TechRoutingLayerId Repair::landingLayer(TechLayerId violation) const
{
  if (!violation) return {};
  const auto kind = _physical.layerKind(violation);
  if (kind == GeometryLayerKind::kRouting) return TechRoutingLayerId{violation.entity()};
  if (kind != GeometryLayerKind::kCut) return {};
  const auto& stack = _physical.tech().layerSequence();
  const auto cut = std::ranges::find(stack, violation);
  for (auto layer = cut; layer != stack.begin();) {
    --layer;
    if (_physical.layerKind(*layer) == GeometryLayerKind::kRouting) return TechRoutingLayerId{layer->entity()};
  }
  // The first cut can connect into the lowest routing layer.
  for (auto layer = cut; layer != stack.end(); ++layer) {
    if (_physical.layerKind(*layer) == GeometryLayerKind::kRouting) return TechRoutingLayerId{layer->entity()};
  }
  return {};
}

std::optional<imj::ARPlacedDiode> Repair::insert(const Diode& diode, const Site& site, DesignNetId net, TechRoutingLayerId layer,
    const std::vector<const imj::ACViolation*>& before, int64_t radius,
    const DrcSession& drc, const DrcViolations& baseline)
{
  const auto& netlist = _physical.design().netlistStorage();
  std::string name;
  do {
    name = "__antenna_diode_" + std::to_string(_serial++);
  } while (netlist.findInstance(name));
  const auto instance = _instances.create({.name = name, .master = diode.master, .origin = site.origin,
                                            .orientation = site.orientation, .placement_status = DesignPlacementStatus::kPlaced,
                                            .source = DesignInstanceSource::kDist});
  DesignWireId wire;
  const auto rollback = [&] {
    if (wire) static_cast<void>(_routing.destroyWire(std::exchange(wire, {})));
    static_cast<void>(_instances.destroy(instance));
  };
  try {
    const auto pin = netlist.findInstanceTerm(instance, diode.signal);
    for (const auto term : _physical.instanceTerms(instance)) {
      const auto& master_term = _physical.masterTerm(_physical.instanceTerm(term).master_term);
      if (!isSupply(master_term.use)) continue;
      const auto supply = supplyFor(master_term, site.origin);
      if (!supply) {
        rollback();
        return std::nullopt;
      }
      _nets.connect(term, supply);
    }

    struct Candidate
    {
      TechRoutingLayerId layer;
      Point begin;
      Point end;
    };
    std::unordered_map<uint64_t, std::vector<Rect>> landing;
    std::vector<Candidate> endpoints;
    _physical.forEachPlacedInstancePinGeometry(pin, {.rectangle = [&](const auto& value) {
      if (_physical.layerKind(value.layer) != GeometryLayerKind::kRouting) return;
      const auto pin_layer = TechRoutingLayerId{value.layer.entity()};
      const auto [entry, inserted] = landing.try_emplace(pin_layer.packed());
      if (inserted) entry->second = goals(net, pin_layer);
      const auto begin = center(value.rectangle);
      for (const auto& goal : entry->second) {
        const Point end{std::clamp(begin.x, goal.ll_x, goal.ur_x), std::clamp(begin.y, goal.ll_y, goal.ur_y)};
        if (distance(begin, end) <= radius) endpoints.push_back({pin_layer, begin, end});
      }
    }});
    std::ranges::sort(endpoints, [&](const auto& a, const auto& b) {
      return std::tuple{a.layer != layer, distance(a.begin, a.end)}
             < std::tuple{b.layer != layer, distance(b.begin, b.end)};
    });

    _nets.connect(pin, net);
    for (const auto& [pin_layer, begin, end] : endpoints) {
      for (const auto bend : {Point{begin.x, end.y}, Point{end.x, begin.y}}) {
        int segments = 0;
        for (const auto& [a, b] : std::array{std::pair{begin, bend}, std::pair{bend, end}}) {
          if (a.x == b.x && a.y == b.y) continue;
          if (!wire) wire = _routing.createWire({.net = net});
          static_cast<void>(_routing.createShape(wire, {.wire = wire, .layer = pin_layer,
              .geometry = DesignRouteSegment{.begin = {.position = a}, .end = {.position = b}}}));
          ++segments;
        }
        bool inside = true;
        if (wire) {
          _physical.design().routingStorage().forEachShape(wire, [&](auto id, const auto&, const auto*) {
            inside &= contains(_physical.dieBounds(), _physical.design().routingStorage().shapeBoundingBox(id));
          });
        }
        if (inside) {
          auto after = check();
          std::erase_if(after, [&](const auto& value) { return value.net_name != before.front()->net_name; });
          if (imj::isNetRepairProgress(before, after)) {
            const auto violations = drc.violations();
            if (std::includes(baseline.begin(), baseline.end(), violations.begin(), violations.end())) {
              const auto& target = *before.front();
              return imj::ARPlacedDiode{.instance_name = name, .master_name = _physical.master(diode.master).name,
                  .net_name = target.net_name,
                  .target_pin = target.instance_name.empty() ? target.pin_name : target.instance_name + "/" + target.pin_name,
                  .x_dbu = site.origin.x, .y_dbu = site.origin.y, .wire_segments_added = segments};
            }
          }
        }
        if (wire) static_cast<void>(_routing.destroyWire(std::exchange(wire, {})));
      }
    }
  } catch (...) {
    rollback();
    throw;
  }
  rollback();
  return std::nullopt;
}

imj::ARSummary Repair::run(const imj::ARConfig& config)
{
  imj::ARSummary summary;
  auto violations = check(&summary);
  summary.violations_before = violations.size();
  summary.violations_after = summary.violations_before;
  const auto masters = diodes(config.explicit_diode);
  std::set<std::string> repaired, used;
  if (!masters.empty() && !violations.empty()) {
    const auto radius = static_cast<int64_t>(std::min<double>(INT32_MAX, config.search_radius_um * _physical.databaseUnitsPerMicron()));
    const DrcSession drc(_context);
    const auto baseline = drc.violations();
    for (int iteration = 0; iteration < config.max_iter && !violations.empty(); ++iteration) {
      ++summary.iterations;
      std::map<std::string, std::vector<const imj::ACViolation*>> by_net;
      for (const auto& item : violations) by_net[item.net_name].push_back(&item);
      bool progress = false;
      for (const auto& [name, net_violations] : by_net) {
        const auto id = _physical.design().netlistStorage().findRegularNet(name);
        bool done = false;
        std::set<std::string> checked_layers;
        for (const auto* issue : net_violations) {
          if (done || !checked_layers.insert(issue->layer_name).second) continue;
          const auto layer = landingLayer(_physical.tech().findLayer(issue->layer_name));
          if (!layer) continue;
          const auto dbu = _physical.databaseUnitsPerMicron();
          const Point anchor{static_cast<int32_t>(std::llround((issue->lx + issue->hx) * dbu / 2)),
                             static_cast<int32_t>(std::llround((issue->ly + issue->hy) * dbu / 2))};
          for (const auto& diode : masters) {
            if (done) break;
            for (const auto& site : sites(diode, anchor, radius)) {
              auto placement = insert(diode, site, id, layer, net_violations, radius, drc, baseline);
              if (!placement) continue;
              used.insert(placement->master_name);
              repaired.insert(name);
              summary.placed_diodes.push_back(std::move(*placement));
              done = progress = true;
              break;
            }
          }
        }
      }
      if (!progress) break;
      violations = check(&summary);
    }
  }
  summary.diodes_inserted = summary.placed_diodes.size();
  summary.violations_after = violations.size();
  std::set<std::string> remaining;
  for (const auto& item : violations) remaining.insert(item.net_name);
  summary.nets_unrepaired = remaining.size();
  summary.nets_repaired = std::ranges::count_if(repaired, [&](const auto& net) { return !remaining.contains(net); });
  summary.diode_masters_used.assign(used.begin(), used.end());
  return summary;
}

}  // namespace

bool repairMjAntenna(DatabaseContext& context, imj::MJConfigMap& config)
{
  const auto options = imj::parseARConfig(config);
  if (!options.valid || !context.technology() || !context.library()) return false;
  const auto summary = Repair(context).run(options);
  return imj::writeRepairOutputs(summary, options.report_path, options.step_json_path);
}

}  // namespace eccdb::adapters

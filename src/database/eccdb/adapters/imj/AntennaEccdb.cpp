// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Beijing Institute of Open Source Chip

#include "AntennaEccdb.h"

#include <algorithm>
#include <any>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "AntennaDisplay.h"
#include "MJInterface.hpp"
#include "MJHeader.hpp"
#include "Utility.hpp"
#include "ReplayCapture.h"
#include "AntennaKernel.hpp"
#include "ACModel.hpp"
#include "ACViolationType.hpp"
#include "context/DatabaseContext.h"
#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "adapters/common/PolygonRectDecomposer.h"
#include "service/antenna/AntennaService.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/routing/storage/DesignRoutingStorage.h"
#include "library/master_term/model/MasterTermComponents.h"
#include "tech/TechStore.h"
#include "tech/routing_layer/model/RoutingLayerComponents.h"

namespace imj {
namespace {

[[nodiscard]] bool isSignalNet(eccdb::DesignSignalUse use) noexcept
{
  return use != eccdb::DesignSignalUse::kPower && use != eccdb::DesignSignalUse::kGround;
}

[[nodiscard]] std::string violationTypeName(ACViolationType type)
{
  switch (type) {
    case ACViolationType::kAntennaPar: return "PAR";
    case ACViolationType::kAntennaDiffPar: return "DiffPAR";
    case ACViolationType::kAntennaCar: return "CAR";
    case ACViolationType::kAntennaDiffCar: return "DiffCAR";
    case ACViolationType::kAntennaPsr: return "PSR";
    case ACViolationType::kAntennaDiffPsr: return "DiffPSR";
    case ACViolationType::kAntennaCsr: return "CSR";
    case ACViolationType::kAntennaDiffCsr: return "DiffCSR";
    case ACViolationType::kAntennaCutPar: return "CutPAR";
    case ACViolationType::kAntennaCutCar: return "CutCAR";
    case ACViolationType::kAntennaDiffCutPar: return "DiffCutPAR";
    case ACViolationType::kAntennaDiffCutCar: return "DiffCutCAR";
    case ACViolationType::kNone: return "None";
  }
  return "Unknown";
}

struct PinAntennaInfo
{
  struct Areas {
    double gate = 0.0;
    double diffusion = 0.0;

    [[nodiscard]] bool empty() const
    {
      return Utility::equalDoubleByError(gate, 0.0, MJ_ERROR) && Utility::equalDoubleByError(diffusion, 0.0, MJ_ERROR);
    }
  };
  Areas base;
  std::map<int, Areas> qualified;
  bool has_gate_annotation = false;
  bool has_diff_annotation = false;
  struct PartialArea {
    eccdb::AntennaMetric metric = eccdb::AntennaMetric::kUnknown;
    std::string layer;
    double value = 0.0;
  };
  std::vector<PartialArea> partial_areas;
};

void appendPinValues(PinAntennaInfo& output, const eccdb::PhysicalDesignService& physical,
                     std::set<std::string>& gaps, NativeAntennaSummary& summary,
                     const std::vector<eccdb::AntennaValue>& values,
                     const std::vector<eccdb::AntennaLayerValue>& layer_values)
{
  const auto consume = [&](eccdb::AntennaMetric metric, const std::string& layer, double value) {
    switch (metric) {
      case eccdb::AntennaMetric::kGateArea:
      case eccdb::AntennaMetric::kDiffArea: {
        auto* areas = &output.base;
        if (!layer.empty()) {
          const auto id = physical.tech().findLayer(layer);
          const auto order = id ? physical.layerPosition(id) : std::nullopt;
          if (!order) {
            gaps.insert("unknown gate/diffusion antenna layer " + layer);
            return;
          }
          areas = &output.qualified[static_cast<int>(*order)];
        }
        if (metric == eccdb::AntennaMetric::kGateArea) {
          areas->gate += value;
          output.has_gate_annotation = true;
        } else {
          areas->diffusion += value;
          output.has_diff_annotation = true;
        }
        break;
      }
      // These cumulative ratios are not terminal areas. Preserve iDB's
      // signoff scope while making the unmodeled inputs visible.
      case eccdb::AntennaMetric::kMaxAreaCar: ++summary.unmodeled_max_area_car_count; break;
      case eccdb::AntennaMetric::kMaxSideAreaCar: ++summary.unmodeled_max_side_area_car_count; break;
      case eccdb::AntennaMetric::kMaxCutCar: ++summary.unmodeled_max_cut_car_count; break;
      case eccdb::AntennaMetric::kPartialMetalArea:
      case eccdb::AntennaMetric::kPartialMetalSideArea:
      case eccdb::AntennaMetric::kPartialCutArea:
        output.partial_areas.push_back({.metric = metric, .layer = std::string{layer}, .value = value});
        break;
      default: break;
    }
  };
  for (const auto& value : values) {
    consume(value.metric, {}, value.value);
  }
  for (const auto& value : layer_values) {
    consume(value.metric, value.layer, value.value);
  }
}

template <typename PinAntenna>
[[nodiscard]] PinAntennaInfo readPinAntenna(const PinAntenna* antenna,
                                             const eccdb::AntennaModel* selected_model,
                                             const eccdb::PhysicalDesignService& physical,
                                             std::set<std::string>& gaps,
                                             NativeAntennaSummary& summary,
                                             std::string_view owner)
{
  PinAntennaInfo result;
  if (antenna == nullptr) {
    return result;
  }
  appendPinValues(result, physical, gaps, summary, antenna->values, antenna->layer_values);

  if (selected_model != nullptr) {
    appendPinValues(result, physical, gaps, summary, selected_model->values, selected_model->layer_values);
    if (antenna->models.size() > 1u) {
      summary.unsupported_oxide_model_count += antenna->models.size() - 1u;
      summary.coverage_diagnostics.push_back("multiple ANTENNAMODEL entries on " + std::string{owner}
                                             + "; native checker selected the OXIDE1 model");
    }
  } else if (!antenna->models.empty()) {
    summary.unsupported_oxide_model_count += antenna->models.size();
    summary.coverage_diagnostics.push_back("no OXIDE1 ANTENNAMODEL entry on " + std::string{owner});
  }
  return result;
}

template <typename Value>
void setRuleValue(ACAntennaRule& rule, const Value& value)
{
  switch (value.metric) {
    case eccdb::AntennaMetric::kAreaRatio: rule.area_ratio = value.value; break;
    case eccdb::AntennaMetric::kCumAreaRatio: rule.cum_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kAreaFactor:
    case eccdb::AntennaMetric::kCutAreaFactor:
      rule.area_factor = value.value;
      rule.area_factor_diffuse_only = (value.flags & eccdb::AntennaValueFlag::kDiffuseOnly) != 0u;
      break;
    case eccdb::AntennaMetric::kSideAreaRatio: rule.side_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kCumSideAreaRatio: rule.cum_side_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kSideAreaFactor:
      rule.side_area_factor = value.value;
      rule.side_area_factor_diffuse_only = (value.flags & eccdb::AntennaValueFlag::kDiffuseOnly) != 0u;
      break;
    case eccdb::AntennaMetric::kGatePlusDiff: rule.gate_plus_diff = value.value; break;
    case eccdb::AntennaMetric::kAreaMinusDiff: rule.area_minus_diff = value.value; break;
    case eccdb::AntennaMetric::kDiffAreaRatio: rule.diff_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kCumDiffAreaRatio: rule.cum_diff_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kDiffSideAreaRatio: rule.diff_side_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kCumDiffSideAreaRatio: rule.cum_diff_side_area_ratio = value.value; break;
    case eccdb::AntennaMetric::kCumRoutingPlusCut: rule.cum_routing_plus_cut = value.value != 0.0; break;
    default: break;
  }
}

void setRulePwl(ACAntennaRule& rule, const eccdb::AntennaPwl& pwl)
{
  std::vector<std::pair<double, double>> points;
  points.reserve(pwl.points.size());
  for (const auto& point : pwl.points) {
    points.emplace_back(point.x, point.y);
  }
  switch (pwl.metric) {
    case eccdb::AntennaMetric::kDiffAreaRatioPwl: rule.diff_area_ratio_pwl = std::move(points); break;
    case eccdb::AntennaMetric::kCumDiffAreaRatioPwl: rule.cum_diff_area_ratio_pwl = std::move(points); break;
    case eccdb::AntennaMetric::kDiffSideAreaRatioPwl: rule.diff_side_area_ratio_pwl = std::move(points); break;
    case eccdb::AntennaMetric::kCumDiffSideAreaRatioPwl: rule.cum_diff_side_area_ratio_pwl = std::move(points); break;
    case eccdb::AntennaMetric::kAreaDiffReducePwl: rule.area_diff_reduce_pwl = std::move(points); break;
    default: break;
  }
}

[[nodiscard]] bool modelHasRules(const eccdb::AntennaModel& model)
{
  return !model.values.empty() || !model.layer_values.empty() || !model.pwls.empty();
}

void appendLayerRule(ACModel& model,
                     const eccdb::PhysicalDesignService& physical,
                     eccdb::AntennaService& antenna,
                     eccdb::TechLayerId layer,
                     bool routing,
                     double thickness_um,
                     NativeAntennaSummary& summary)
{
  const auto* layer_antenna = antenna.layerAntenna(layer);
  const auto* selected_model = antenna.layerAntennaModel(layer, "OXIDE1");
  if (selected_model == nullptr || !modelHasRules(*selected_model)) {
    return;
  }
  ACAntennaRule rule;
  rule.layer_name = physical.layerInfo(layer).name;
  rule.layer_order = static_cast<int>(physical.layerPosition(layer).value_or(0u));
  rule.is_routing = routing;
  rule.thickness_um = thickness_um;
  for (const auto& value : selected_model->values) {
    setRuleValue(rule, value);
  }
  for (const auto& value : selected_model->layer_values) {
    setRuleValue(rule, value);
  }
  for (const auto& pwl : selected_model->pwls) {
    setRulePwl(rule, pwl);
  }
  model.get_rule_list().push_back(std::move(rule));
  if (layer_antenna != nullptr && layer_antenna->models.size() > 1u) {
    summary.unsupported_oxide_model_count += layer_antenna->models.size() - 1u;
    summary.coverage_diagnostics.push_back("multiple antenna oxide models on technology layer " + physical.layerInfo(layer).name
                                           + "; selected the OXIDE1 model");
  }
}

struct NetGraphBuilder
{
  const eccdb::PhysicalDesignService& physical;
  NativeAntennaSummary& summary;
  const std::set<int>& conductive_masterslice_layers;
  std::set<std::string>& pin_gaps;
  AntennaGraphInput graph;
  int next_pin_id = 0;
  bool saw_pin = false;
  bool saw_gate_annotation = false;
  bool saw_terminal_antenna_info = false;
  bool saw_route_geometry = false;
  std::set<int> observed_layers;

  [[nodiscard]] int layerOrder(eccdb::TechLayerId layer)
  {
    const auto position = physical.layerPosition(layer);
    return position.has_value() ? static_cast<int>(*position) : -1;
  }

  [[nodiscard]] int addTerminal(const PinAntennaInfo::Areas& areas, std::string_view pin_name,
                                std::string_view instance_name, int pin_id = -1, int layer_order = -1)
  {
    if (areas.empty()) return -1;
    const int id = static_cast<int>(graph.nodes.size());
    graph.nodes.push_back({.id = id,
                           .gate_area = areas.gate,
                           .diff_area = areas.diffusion,
                           .provides_diff = !Utility::equalDoubleByError(areas.diffusion, 0.0, MJ_ERROR),
                           .pin_id = pin_id,
                           .layer_order = layer_order,
                           .pin_name = std::string{pin_name},
                           .instance_name = std::string{instance_name}});
    saw_terminal_antenna_info = true;
    return id;
  }

  [[nodiscard]] int addConductor(eccdb::TechLayerId layer,
                                 std::vector<eccdb::Rect> rectangles,
                                 double declared_area = 0.0,
                                 bool side = false)
  {
    const int order = layerOrder(layer);
    if (order < 0) {
      ++summary.conductors_out_of_range;
      return -1;
    }
    const auto kind = physical.layerKind(layer);
    const bool masterslice = conductive_masterslice_layers.contains(order);
    if (kind != eccdb::GeometryLayerKind::kRouting && kind != eccdb::GeometryLayerKind::kCut && !masterslice) {
      ++summary.skipped_segments;
      ++summary.unsupported_route_shape_count;
      return -1;
    }
    if (rectangles.empty() && declared_area <= 0.0) {
      return -1;
    }
    const int id = static_cast<int>(graph.nodes.size());
    AntennaGraphNode node;
    node.id = id;
    node.time = order;
    node.is_conductor = true;
    node.is_routing = kind == eccdb::GeometryLayerKind::kRouting || masterslice;
    node.is_cut = kind == eccdb::GeometryLayerKind::kCut;
    node.is_side = side;
    node.declared_area = declared_area;
    node.shapes.reserve(rectangles.size());
    for (const auto& rectangle : rectangles) {
      node.shapes.push_back({.layer_order = order,
                             .rectangle = {.ll_x = rectangle.ll_x,
                                           .ll_y = rectangle.ll_y,
                                           .ur_x = rectangle.ur_x,
                                           .ur_y = rectangle.ur_y}});
    }
    graph.nodes.push_back(std::move(node));
    observed_layers.insert(order);
    return id;
  }

  void connect(int first, int second, int time)
  {
    if (first >= 0 && second >= 0 && first != second && time >= 0) {
      graph.edges.push_back({.first = first, .second = second, .time = time});
    }
  }

  void appendVia(eccdb::TechViaMasterId tech_via,
                 eccdb::DesignViaId design_via,
                 eccdb::Point origin,
                 eccdb::DesignOrientation orientation,
                 int attachment)
  {
    struct LayerRects {
      eccdb::TechLayerId layer;
      std::vector<eccdb::Rect> rectangles;
    };
    std::vector<LayerRects> by_layer;
    const auto collect = [&](const eccdb::PhysicalLayerRect& rectangle) {
      auto found = std::find_if(by_layer.begin(), by_layer.end(), [&](const auto& item) {
        return item.layer.entity() == rectangle.layer.entity();
      });
      if (found == by_layer.end()) {
        found = by_layer.emplace(by_layer.end(), LayerRects{.layer = rectangle.layer});
      }
      found->rectangles.push_back(rectangle.rectangle);
    };
    const eccdb::PhysicalGeometryVisitor visitor{.rectangle = collect};
    if (tech_via) {
      physical.forEachTechViaGeometry(tech_via, origin, orientation, visitor);
    } else if (design_via) {
      physical.forEachDesignViaGeometry(design_via, origin, orientation, visitor);
    } else {
      ++summary.skipped_segments;
      ++summary.unsupported_route_shape_count;
      return;
    }
    std::vector<std::pair<int, int>> nodes;
    nodes.reserve(by_layer.size());
    for (auto& item : by_layer) {
      const int node = addConductor(item.layer, std::move(item.rectangles));
      if (node >= 0) {
        nodes.emplace_back(layerOrder(item.layer), node);
        connect(attachment, node, layerOrder(item.layer));
      }
    }
    std::sort(nodes.begin(), nodes.end());
    for (size_t index = 1; index < nodes.size(); ++index) {
      connect(nodes[index - 1].second, nodes[index].second, nodes[index].first);
    }
    if (!nodes.empty()) {
      ++summary.via_geometry_count;
    }
  }

  template <typename GeometryFunction>
  void appendPinGeometry(GeometryFunction&& visit_geometry, int attachment)
  {
    const auto append_rectangle = [&](const eccdb::PhysicalLayerRect& rectangle) {
      const int node = addConductor(rectangle.layer, {rectangle.rectangle});
      connect(attachment, node, layerOrder(rectangle.layer));
    };
    const auto append_polygon = [&](const eccdb::PhysicalLayerPolygon& polygon) {
      const auto rectangles = eccdb::decomposePolygonToRectangles(polygon.points);
      if (rectangles.empty() && !polygon.points.empty()) {
        ++summary.unsupported_polygon_count;
      }
      const int node = addConductor(polygon.layer, rectangles);
      connect(attachment, node, layerOrder(polygon.layer));
    };
    const auto append_via = [&](const eccdb::PhysicalViaPlacement& via) {
      appendVia(via.tech_via, via.design_via, via.origin, via.orientation, attachment);
    };
    // Shapes in a single LEF PORT are internally connected as their layers
    // become active. Different PORTs must remain independent until joined.
    int first = static_cast<int>(graph.nodes.size());
    const auto finish_port = [&] {
      const int end = static_cast<int>(graph.nodes.size());
      if (attachment < 0 && first < end) {
        int earliest = first;
        for (int node = first + 1; node < end; ++node) {
          if (graph.nodes[node].time < graph.nodes[earliest].time) earliest = node;
        }
        for (int node = first; node < end; ++node) connect(earliest, node, graph.nodes[node].time);
      }
      first = end;
    };
    visit_geometry(eccdb::PhysicalGeometryVisitor{.rectangle = append_rectangle, .polygon = append_polygon, .via = append_via},
                   finish_port);
  }

  template <typename GeometryFunction>
  void appendPin(const PinAntennaInfo& info, std::string_view pin_name, std::string_view instance_name,
                 GeometryFunction&& visit_geometry)
  {
    saw_pin = true;
    saw_gate_annotation |= info.has_gate_annotation;
    const int pin_id = next_pin_id++;
    const int gate = addTerminal(info.base, pin_name, instance_name);
    const int begin = static_cast<int>(graph.nodes.size());
    appendPinGeometry(visit_geometry, gate);
    const int end = static_cast<int>(graph.nodes.size());

    // Each exposed shape can be in a separate component. ACUnionFind keeps
    // the highest active gate and diffusion orders independently per pin,
    // including when a later via joins two ports of the same pin.
    const auto attach = [&](int anchor, int time) {
      for (const auto& [order, areas] : info.qualified) {
        connect(addTerminal(areas, pin_name, instance_name, pin_id, order), anchor, std::max(time, order));
      }
    };
    if (!info.qualified.empty()) {
      for (int node = begin; node < end; ++node) attach(node, graph.nodes[node].time);
      if (begin == end) {
        if (gate >= 0) attach(gate, 0);
        else pin_gaps.insert("layer-qualified antenna pin has no port geometry");
      }
    }

    for (const auto& partial : info.partial_areas) {
      const auto layer = physical.tech().findLayer(partial.layer);
      const int order = layer ? layerOrder(layer) : -1;
      if (order < 0 || (gate < 0 && begin == end)) {
        ++summary.partial_areas_dropped;
        continue;
      }
      // Prefer the unqualified gate, then an exposed shape on this layer,
      // the nearest lower one, or the first reachable upper one.
      int anchor = gate;
      int anchor_order = order;
      if (gate < 0) {
        for (int node = begin; node < end; ++node) {
          const int candidate = graph.nodes[node].time;
          if (anchor < 0 || (candidate <= order && (anchor_order > order || candidate > anchor_order))
              || (candidate > order && candidate < anchor_order)) {
            anchor = node;
            anchor_order = candidate;
          }
        }
      }
      const bool side = partial.metric == eccdb::AntennaMetric::kPartialMetalSideArea;
      const int node = addConductor(layer, {}, partial.value, side);
      if (node < 0) continue;
      connect(anchor, node, std::max(order, anchor_order));
      if (anchor_order > order) {
        // Internal metal can exist before the first PORT. Use the latest
        // reached value, or the first value exposed up to that PORT.
        int gate_order = -1, diff_order = -1;
        for (const auto& [stage, areas] : info.qualified) {
          if (stage > anchor_order) break;
          if (!Utility::equalDoubleByError(areas.gate, 0.0, MJ_ERROR) && (stage <= order || gate_order < 0)) gate_order = stage;
          if (!Utility::equalDoubleByError(areas.diffusion, 0.0, MJ_ERROR) && (stage <= order || diff_order < 0)) diff_order = stage;
        }
        if (gate_order >= 0) {
          const auto area = info.qualified.at(gate_order).gate;
          connect(addTerminal({.gate = area}, pin_name, instance_name, pin_id, gate_order), node, order);
        }
        if (diff_order >= 0) {
          const auto area = info.qualified.at(diff_order).diffusion;
          connect(addTerminal({.diffusion = area}, pin_name, instance_name, pin_id, diff_order), node, order);
        }
      }
    }
  }
};

void appendWireGeometry(NetGraphBuilder& builder,
                        const eccdb::PhysicalDesignService& physical,
                        eccdb::DesignRouteShapeId id,
                        const eccdb::DesignRouteShape& shape)
{
  const auto node_count_before = builder.graph.nodes.size();
  std::visit(
      [&](const auto& geometry) {
        using Geometry = std::remove_cvref_t<decltype(geometry)>;
        if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteSegment>) {
          if (geometry.begin.position.x != geometry.end.position.x && geometry.begin.position.y != geometry.end.position.y) {
            ++builder.summary.skipped_segments;
            ++builder.summary.unsupported_route_shape_count;
            return;
          }
          static_cast<void>(builder.addConductor(eccdb::TechLayerId{shape.layer.entity()},
                                                  {physical.design().routingStorage().shapeBoundingBox(id)}));
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRoutePatch>) {
          static_cast<void>(builder.addConductor(eccdb::TechLayerId{shape.layer.entity()}, {geometry.rectangle}));
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRouteVia>) {
          const auto& via = geometry.via;
          const uint32_t rows = std::max(1u, via.rows);
          const uint32_t columns = std::max(1u, via.columns);
          for (uint32_t row = 0; row < rows; ++row) {
            for (uint32_t column = 0; column < columns; ++column) {
              builder.appendVia(via.tech_via, via.design_via,
                                {.x = geometry.origin.position.x + static_cast<int32_t>(column) * via.step_x,
                                 .y = geometry.origin.position.y + static_cast<int32_t>(row) * via.step_y},
                                via.orientation, -1);
            }
          }
        } else if constexpr (std::is_same_v<Geometry, eccdb::DesignRoutePoint>) {
          // A lone DEF point has no metal and cannot contribute antenna area.
        }
      },
      shape.geometry);
  // Pin and wire geometry share addConductor(). A physical PORT must remain
  // available to the connectivity graph, but only a wire shape that actually
  // materialized a conductor makes this net routed for coverage accounting.
  builder.saw_route_geometry = builder.saw_route_geometry || builder.graph.nodes.size() > node_count_before;
}

void appendViolationStrings(NativeAntennaSummary& summary, std::vector<ACViolation>& violations)
{
  std::sort(violations.begin(), violations.end(), [](const auto& lhs, const auto& rhs) {
    return std::tie(lhs.net_name, lhs.layer_name, lhs.type, lhs.ratio, lhs.threshold, lhs.lx, lhs.ly, lhs.hx, lhs.hy)
           < std::tie(rhs.net_name, rhs.layer_name, rhs.type, rhs.ratio, rhs.threshold, rhs.lx, rhs.ly, rhs.hx, rhs.hy);
  });
  summary.violation_count = violations.size();
  for (size_t index = 0; index < violations.size(); ++index) {
    const auto& violation = violations[index];
    std::ostringstream text;
    text << violation.net_name << ':' << violation.layer_name << ' ' << violationTypeName(violation.type)
         << " ratio=" << violation.ratio << " threshold=" << violation.threshold << " bbox=(" << violation.lx << ','
         << violation.ly << "," << violation.hx << ',' << violation.hy << ')';
    summary.violations.push_back(text.str());
  }
}

void maybeWriteReport(const NativeAntennaSummary& summary, const std::map<std::string, std::any>& config)
{
  const auto found = config.find("-antenna_report_file");
  if (found == config.end()) {
    return;
  }
  const auto* path = std::any_cast<std::string>(&found->second);
  if (path == nullptr || path->empty()) {
    throw std::invalid_argument("iMJ antenna option '-antenna_report_file' must be a non-empty string");
  }
  std::ofstream report(*path);
  if (!report) {
    throw std::runtime_error("cannot open iMJ antenna report: " + *path);
  }
  report << "checked=" << summary.checked << " coverage_complete=" << summary.coverage_complete << '\n';
  report << "net_count=" << summary.net_count << " connected_net_count=" << summary.connected_net_count
         << " wire_count=" << summary.wire_count << " violation_count=" << summary.violation_count << '\n';
  for (const auto& diagnostic : summary.coverage_diagnostics) {
    report << "coverage: " << diagnostic << '\n';
  }
  for (const auto& violation : summary.violations) {
    report << violation << '\n';
  }
}

}  // namespace

NativeAntennaSummary checkAntennaEccdb(eccdb::DatabaseContext& context, std::map<std::string, std::any>& config, std::vector<ACViolation>* details)
{
  if (context.technology() == nullptr || context.library() == nullptr) {
    throw std::logic_error("iMJ EccDB antenna checking requires Technology and Library stores");
  }

  ecc::replay::analysisPhase("antenna_check_started", "check antenna");
  eccdb::PhysicalDesignService physical(context);
  eccdb::AntennaService antenna(context);
  ACModel model;
  model.get_micron_dbu() = physical.databaseUnitsPerMicron();
  NativeAntennaSummary summary;
  if (details) details->clear();
  const auto report = [&](std::span<const ACViolation> violations) {
    ecc::replay::analysisPhase("antenna_check_completed", "check antenna");
    maybeWriteReport(summary, config);
    if (const auto path = config.find("-antenna_report_file"); path != config.end()) {
      summary.report_path = std::any_cast<std::string>(path->second);
    }
    writeAntennaDisplay(config, model.get_micron_dbu(), violations);
    ecc::replay::analysisPhase("antenna_report_completed", "check antenna");
  };

  std::vector<double> routing_thickness(physical.tech().layerSequence().size());
  physical.forEachRoutingLayer([&](eccdb::TechRoutingLayerId layer,
                                   uint32_t position,
                                   uint32_t,
                                   const eccdb::TechLayerInfo&,
                                   const eccdb::TechRoutingLayer& routing) {
    const double thickness = static_cast<double>(routing.thickness) / std::max(1, model.get_micron_dbu());
    routing_thickness[position] = std::max(0.0, thickness);
    appendLayerRule(model, physical, antenna, eccdb::TechLayerId{layer.entity()}, true, thickness, summary);
  });
  physical.forEachCutLayer([&](eccdb::TechCutLayerId layer, uint32_t, const eccdb::TechLayerInfo&, const eccdb::TechCutLayer&) {
    appendLayerRule(model, physical, antenna, eccdb::TechLayerId{layer.entity()}, false, 0.0, summary);
  });
  std::set<int> conductive_masterslice_layers;
  physical.forEachMastersliceLayer([&](eccdb::TechMastersliceLayerId layer,
                                       uint32_t position,
                                       const eccdb::TechLayerInfo&,
                                       const eccdb::TechMastersliceLayer&) {
    const auto previous_count = model.get_rule_list().size();
    appendLayerRule(model, physical, antenna, eccdb::TechLayerId{layer.entity()}, true, 0.0, summary);
    if (model.get_rule_list().size() != previous_count) {
      conductive_masterslice_layers.insert(static_cast<int>(position));
    }
  });
  AntennaKernel::initializeRuleIndex(model);
  // Sidewall area depends on thickness even where there is no local rule.
  model.get_thickness_by_order() = std::move(routing_thickness);
  summary.rule_layer_count = model.get_rule_list().size();
  if (model.get_rule_list().empty()) {
    summary.coverage_diagnostics.push_back("technology LEF contains no supported antenna layer rule; no antenna ratios were evaluated");
    report({});
    return summary;
  }

  std::vector<ACViolation> violations;
  std::set<int> covered_layers;
  std::set<int> missing_rule_layers;
  std::set<std::string> pin_gaps;
  uint64_t signal_nets = 0;
  physical.forEachRegularNet([&](eccdb::DesignNetId net_id, const eccdb::DesignNet& net) {
    if (!isSignalNet(net.use)) {
      return;
    }
    ++signal_nets;
    ++summary.net_count;
    NetGraphBuilder builder{.physical = physical,
                            .summary = summary,
                            .conductive_masterslice_layers = conductive_masterslice_layers,
                            .pin_gaps = pin_gaps,
                            .graph = {.net_name = net.name}};

    physical.forEachNetPin(net_id, {
        .instance_pin = [&](eccdb::DesignInstanceTermId term_id, const eccdb::DesignInstanceTerm& term,
                            const eccdb::DesignInstance& instance, const eccdb::LibraryMasterTerm& master_term) {
          const auto info = readPinAntenna(antenna.masterTermAntenna(term.master_term),
                                           antenna.masterTermAntennaModel(term.master_term, "OXIDE1"),
                                           physical, pin_gaps, summary, master_term.name);
          if (!info.has_gate_annotation && !info.has_diff_annotation) ++summary.pins_missing_antenna_info;
          if (info.has_gate_annotation) ++summary.pins_with_gate_area;
          builder.appendPin(info, master_term.name, instance.name, [&](const auto& visitor, const auto& finish_port) {
            for (const auto port : master_term.ports) {
              physical.forEachPlacedInstanceMasterPinGeometry(term_id, port, visitor);
              finish_port();
            }
          });
        },
        .io_pin = [&](eccdb::DesignBlockTermId term_id, const eccdb::DesignBlockTerm& term) {
          const auto info = readPinAntenna(antenna.blockTermAntenna(term_id), antenna.blockTermAntennaModel(term_id, "OXIDE1"),
                                           physical, pin_gaps, summary, term.name);
          builder.appendPin(info, term.name, {}, [&](const auto& visitor, const auto& finish_port) {
            physical.design().netlistStorage().forEachBlockPin(term_id, [&](eccdb::DesignBlockPinId pin, const auto&) {
              physical.forEachBlockPinGeometry(pin, visitor);
              finish_port();
            });
          });
        }});

    summary.wire_count += physical.design().routingStorage().wireIds(net_id).size();
    physical.design().routingStorage().forEachNetWireShape(net_id, [&](eccdb::DesignWireId,
                                             const eccdb::DesignWire&,
                                             eccdb::DesignRouteShapeId shape_id,
                                             const eccdb::DesignRouteShape& shape,
                                             const eccdb::DesignRouteShapeAttributes*) {
      appendWireGeometry(builder, physical, shape_id, shape);
    });

    if (builder.saw_pin) {
      ++summary.connected_net_count;
    }
    if (builder.saw_route_geometry && !builder.saw_gate_annotation) {
      ++summary.nets_without_gate;
    }
    if (builder.saw_route_geometry && !builder.saw_terminal_antenna_info) {
      ++summary.nets_without_terminal_antenna_info;
    }
    for (const int layer : builder.observed_layers) {
      bool has_rule = false;
      if (layer >= 0 && static_cast<size_t>(layer) < model.get_rule_map().size()) {
        has_rule = !model.get_rule_map()[static_cast<size_t>(layer)].empty();
      }
      (has_rule ? covered_layers : missing_rule_layers).insert(layer);
    }
    AntennaKernel::checkNet(model, builder.graph, violations);
  });
  model.get_signal_net_cnt() = static_cast<int64_t>(signal_nets);

  summary.covered_rule_layer_count = covered_layers.size();
  summary.skipped_rule_layer_count = missing_rule_layers.size();
  for (const int layer : missing_rule_layers) {
    summary.coverage_diagnostics.push_back("routed geometry on technology layer position " + std::to_string(layer)
                                           + " has no antenna rule");
  }
  const auto kernel_summary = AntennaKernel::summary(model);
  // Pin metadata and route conversion are counted during EccDB graph
  // construction. The graph kernel contributes the per-component result.
  summary.components_without_gate = kernel_summary.components_without_gate;
  if (summary.skipped_segments != 0u || summary.conductors_out_of_range != 0u || summary.partial_areas_dropped != 0u) {
    summary.coverage_diagnostics.push_back("native antenna graph dropped unsupported geometry or layer-qualified antenna metadata");
  }
  if (summary.components_without_gate != 0u) {
    summary.coverage_diagnostics.push_back(std::to_string(summary.components_without_gate)
                                           + " conductor components had no connected gate at their layer-event evaluation time"
                                             " (diagnostic only; final net coverage uses nets_without_terminal_antenna_info)");
  }
  if (summary.nets_without_gate != 0u) {
    summary.coverage_diagnostics.push_back(std::to_string(summary.nets_without_gate)
                                           + " routed nets have no explicit ANTENNAGATEAREA"
                                             " (diagnostic; diffusion-only terminal metadata remains valid)");
  }
  if (summary.pins_missing_antenna_info != 0u) {
    summary.coverage_diagnostics.push_back(std::to_string(summary.pins_missing_antenna_info)
                                           + " instance pins have no antenna gate/diffusion annotation");
  }
  const auto report_unmodeled = [&](const char* metric, uint64_t count) {
    if (count != 0u) {
      summary.coverage_diagnostics.push_back(std::to_string(count) + " " + metric
                                             + " pin annotations were not evaluated (outside the iDB check scope)");
    }
  };
  report_unmodeled("ANTENNAMAXAREACAR", summary.unmodeled_max_area_car_count);
  report_unmodeled("ANTENNAMAXSIDEAREACAR", summary.unmodeled_max_side_area_car_count);
  report_unmodeled("ANTENNAMAXCUTCAR", summary.unmodeled_max_cut_car_count);
  appendViolationStrings(summary, violations);
  summary.checked = true;
  summary.coverage_diagnostics.insert(summary.coverage_diagnostics.end(), pin_gaps.begin(), pin_gaps.end());
  summary.coverage_complete = pin_gaps.empty() && summary.net_count != 0u && summary.skipped_rule_layer_count == 0u
                              && summary.unsupported_polygon_count == 0u && summary.unsupported_route_shape_count == 0u
                              && summary.pins_missing_antenna_info == 0u && summary.nets_without_terminal_antenna_info == 0u
                              && summary.skipped_segments == 0u && summary.conductors_out_of_range == 0u
                              && summary.partial_areas_dropped == 0u && summary.unsupported_oxide_model_count == 0u;
  if (summary.net_count == 0u) {
    summary.coverage_diagnostics.push_back("design contains no signal net; antenna rules were loaded but no net was evaluated");
  }
  if (!summary.coverage_complete && summary.coverage_diagnostics.empty()) {
    summary.coverage_diagnostics.push_back("antenna graph did not establish complete gate/routing coverage");
  }
  report(violations);
  if (details) *details = std::move(violations);
  return summary;
}

}  // namespace imj

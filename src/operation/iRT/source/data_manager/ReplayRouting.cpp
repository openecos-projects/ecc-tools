#include "ReplayRouting.hpp"

#include "DataManager.hpp"
#include "ReplayCapture.h"
#include "ReplayShapeDiff.hpp"

namespace irt {
namespace {
using namespace replay;
using Segments = std::span<const Segment<LayerCoord>>;
using Patches = std::span<const EXTLayerRect>;

struct DetailedCache
{
  NetCache nets;
  std::vector<CompactShapeId> violations;
};

void hashRect(ShapeHash& hash, const PlanarRect& rect)
{
  hash.addInt(rect.get_ll_x());
  hash.addInt(rect.get_ll_y());
  hash.addInt(rect.get_ur_x());
  hash.addInt(rect.get_ur_y());
}

uint64_t computeNetRawDigest(std::string_view name, Segments segments, Patches patches)
{
  ShapeHash hash;
  hash.addString(name);
  hash.addUint(segments.size());
  for (const auto& segment : segments) {
    hashCoord(hash, segment.get_first());
    hashCoord(hash, segment.get_second());
    const auto& via = segment.get_via_master_idx();
    hash.addInt(via.get_below_layer_idx());
    hash.addInt(via.get_via_idx());
  }
  hash.addUint(patches.size());
  for (const auto& patch : patches) {
    hashRect(hash, patch.get_real_rect());
    hash.addInt(patch.get_layer_idx());
  }
  return hash.finish();
}

const std::string& layerName(int32_t layer, bool routing)
{
  auto& db = RTDM.getDatabase();
  return routing ? db.get_routing_layer_list().at(layer).get_layer_name() : db.get_cut_layer_list().at(layer).get_layer_name();
}

Json bbox(const PlanarRect& rect)
{
  return {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
}

struct DetailedShape
{
  CompactShapeId id;
  PlanarRect rect;
  std::string_view layer, master;
};

struct DetailedScratch
{
  std::vector<NetShape> expanded;
  std::vector<DetailedShape> shapes;

  void update(int32_t net, Segments segments, Patches patches, const NetEntry* old, Changes& changes)
  {
    auto& db = RTDM.getDatabase();
    const auto& name = db.get_net_list().at(net).get_net_name();
    const auto digest = computeNetRawDigest(name, segments, patches);
    if (old && old->raw_digest == digest)
      return;

    shapes.clear();
    ShapeHash identity;
    identity.addInt(net);  // Keep coincident shapes of identically named nets independent.
    identity.addString(name);
    auto put = [&](Kind kind, const PlanarRect& rect, int32_t layer_idx, std::string_view master) {
      const auto& layer = layerName(layer_idx, kind != Kind::kVia);
      auto hash = identity;
      hash.addUint(static_cast<uint8_t>(kind));
      hash.addString(layer);
      hashRect(hash, rect);
      hash.addString(master);
      shapes.push_back({{hash.finish(), 0, kind}, rect, layer, master});
    };
    for (const auto& segment : segments) {
      std::string_view master;
      if (segment.hasValidViaMaster()) {
        const auto& index = segment.get_via_master_idx();
        master = db.get_layer_via_master_list().at(index.get_below_layer_idx()).at(index.get_via_idx()).get_via_name();
      }
      RTDM.getNetDetailedShapeList(net, segment, expanded);
      for (const auto& shape : expanded)
        put(shape.get_is_routing() ? Kind::kWire : Kind::kVia, shape, shape.get_layer_idx(), master);
    }
    for (const auto& patch : patches)
      put(Kind::kPatch, patch.get_real_rect(), patch.get_layer_idx(), {});

    const auto render = [&](const DetailedShape& shape) {
      const auto kind = shape.id.kind == Kind::kWire ? "wire" : shape.id.kind == Kind::kVia ? "via" : "route_patch";
      Json object = {{"kind", kind}, {"name", name}, {"layer", shape.layer}, {"bbox", bbox(shape.rect)}};
      if (!shape.master.empty())
        object["via_master"] = shape.master;
      return object;
    };
    std::span<const CompactShapeId> previous;
    if (old)
      previous = old->shapes;
    changes.updates.emplace_hint(changes.updates.end(), net, NetEntry{digest, changes.diff(previous, shapes, render)});
  }
};

std::vector<CompactShapeId> diffViolations(const std::vector<Violation>* violations, const DetailedCache& cache, Changes& changes)
{
  struct Marker
  {
    CompactShapeId id;
    const Violation* violation;
  };
  std::vector<Marker> markers;
  if (violations) {
    markers.reserve(violations->size());
    for (const auto& violation : *violations) {
      const auto& shape = violation.get_violation_shape();
      ShapeHash hash;
      hash.addString("route_violation");
      hash.addString(layerName(shape.get_layer_idx(), violation.get_is_routing()));
      hash.addString(GetViolationTypeName()(violation.get_violation_type()));
      hashRect(hash, shape.get_real_rect());
      hash.addUint(violation.get_violation_net_set().size());
      for (auto net : violation.get_violation_net_set())
        hash.addInt(net);
      hash.addInt(violation.get_required_size());
      hash.addBool(violation.get_is_routing());
      hash.addString("DBU");
      markers.push_back({{hash.finish(), 0, Kind::kViolation}, &violation});
    }
  }
  return changes.diff(cache.violations, markers, [](const Marker& marker) {
    const auto& violation = *marker.violation;
    const auto& shape = violation.get_violation_shape();
    return Json{{"kind", "route_violation"},
                {"layer", layerName(shape.get_layer_idx(), violation.get_is_routing())},
                {"name", GetViolationTypeName()(violation.get_violation_type())},
                {"bbox", bbox(shape.get_real_rect())},
                {"net_ids", violation.get_violation_net_set()},
                {"required_size", violation.get_required_size()},
                {"is_routing", violation.get_is_routing()},
                {"units", "DBU"}};
  });
}
}  // namespace

void captureReplayRouting(std::string_view phase, const std::map<int32_t, std::vector<Segment<LayerCoord>>>& routes,
                          const std::map<int32_t, std::vector<EXTLayerRect>>& patches, int iteration, int violations,
                          const std::vector<Violation>* violation_shapes, nlohmann::json extras)
{
  ecc::replay::guarded([&] {
    std::lock_guard lock(replay::producer_mutex);
    const auto session = ecc::replay::routingSession("detailed");
    auto cache = session.cache ? std::static_pointer_cast<DetailedCache>(session.cache) : std::make_shared<DetailedCache>();
    replay::Changes changes;
    DetailedScratch scratch;
    // Walk all three sorted maps once, including patch-only and vanished nets.
    auto route = routes.begin();
    auto patch = patches.begin();
    auto old = cache->nets.cbegin();
    while (route != routes.end() || patch != patches.end()) {
      const bool route_first = patch == patches.end() || (route != routes.end() && route->first <= patch->first);
      const auto net = route_first ? route->first : patch->first;
      Segments segments;
      Patches rectangles;
      if (route_first)
        segments = (route++)->second;
      if (patch != patches.end() && patch->first == net)
        rectangles = (patch++)->second;
      while (old != cache->nets.cend() && old->first < net) {
        changes.eraseNet(old->first, old->second);
        ++old;
      }
      const NetEntry* previous = nullptr;
      if (old != cache->nets.cend() && old->first == net)
        previous = &(old++)->second;
      scratch.update(net, segments, rectangles, previous, changes);
    }
    for (; old != cache->nets.cend(); ++old)
      changes.eraseNet(old->first, old->second);
    auto markers = diffViolations(violation_shapes, *cache, changes);
    auto metrics = extras.is_null() ? nlohmann::json::object() : std::move(extras);
    metrics["iteration"] = iteration;
    metrics["routed_nets"] = routes.size();
    if (violations >= 0)
      metrics["violations"] = violations;
    const auto committed = ecc::replay::commitRoutingSample("detailed", session.epoch, std::string(phase), "run routing",
                                                            std::move(changes.objects), std::move(changes.remove),
                                                            session.cache ? "patch" : "routing", "algorithm_state", std::move(metrics), false, cache);
    if (committed.has_value()) {
      changes.apply(cache->nets);
      cache->violations = std::move(markers);
    }
  });
}
}  // namespace irt

#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>

#include "DataManager.hpp"
#include "GlobalRouter.hpp"
#include "RTInterface.hpp"
#include "ReplayCapture.h"
#include "ReplayRouting.hpp"
#include "ReplayRoutingDelta.h"
#include "ReplayShapeKey.h"
#include "Utility.hpp"

namespace irt {
using Json = nlohmann::json;
namespace fs = std::filesystem;
using Routes = std::map<int32_t, std::vector<Segment<LayerCoord>>>;
using Patches = std::map<int32_t, std::vector<EXTLayerRect>>;

struct GlobalRouterTestAccess
{
  GlobalRouter router;
  GRGridGraph& grid = router.grid_graph_;
  std::vector<GRNet>& nets = router.net_list_;
  void capture(std::string_view phase) { router.captureReplay(phase, {{"pass", 42}}); }
  void resume(const fs::path& directory)
  {
    RTInterface::saveBaseGRCheckpoint(directory, router);
    for (auto& net : nets)
      net.set_tree({});
    grid.clearRoutingDemand(1);
    RTInterface::loadBaseGRCheckpoint(directory, router);
  }
};

static void initDatabase()
{
  DataManager::initInst();
  auto& db = RTDM.getDatabase();
  db.get_net_list().resize(10);
  for (int i : {1, 4, 9}) {
    auto& net = db.get_net_list()[i];
    net.set_net_idx(i);
    net.set_net_name("net-" + std::to_string(i));
  }
  for (int i = 0; i < 3; ++i) {
    auto& layer = db.get_routing_layer_list().emplace_back();
    layer.set_layer_name("M" + std::to_string(i + 1));
    layer.set_min_width(4);
  }
  db.get_cut_layer_list().emplace_back().set_layer_name("V1");
  auto& masters = db.get_layer_via_master_list().emplace_back();
  for (const auto* name : {"via-A", "via-B"}) {
    auto& via = masters.emplace_back();
    via.set_via_name(name);
    via.set_below_enclosure({-2, -2, 2, 2, 0});
    via.set_above_enclosure({-2, -2, 2, 2, 1});
    via.set_cut_layer_idx(0);
    via.set_cut_shape_list({{-1, -1, 1, 1}});
  }
  std::vector<int32_t> cells{0, 10, 20, 30};
  db.get_gcell_axis().set_x_grid_list(Utility::makeScaleGridList(cells));
  db.get_gcell_axis().set_y_grid_list(Utility::makeScaleGridList(cells));
}

// Independent full observations use the pre-incremental JSON identities and
// the legacy transport. Native routing keys may differ; values and duplicate
// multiplicity must agree after applying every frame.
struct Frames
{
  fs::path directory;
  std::string producer;
  size_t sequence = 0;
  Json scene, reference;
  ecc::replay::RoutingDelta delta;

  explicit Frames(fs::path root) : directory(std::move(root)) {}

  void blockRename() const { assert(fs::create_directory(nextPath())); }
  void unblockRename() const
  {
    assert(fs::is_regular_file(directory / "error.json"));
    assert(!fs::exists(nextPath().string() + ".tmp"));
    assert(fs::remove(nextPath()));
  }

  fs::path nextPath() const { return directory / (producer + "-" + std::to_string(sequence) + ".json"); }

  static void apply(Json& scene, const Json& frame)
  {
    if (frame.at("scope") == "routing") {
      assert(!frame.contains("remove"));
      scene = frame.at("objects");
    } else {
      for (const auto& key : frame.at("remove"))
        assert(scene.erase(key.get<std::string>()) == 1);
      scene.update(frame.at("objects"));
    }
  }

  static auto values(const Json& objects)
  {
    std::multiset<std::string> result;
    for (const auto& object : objects)
      result.insert(object.dump());
    return result;
  }

  Json check(std::string_view phase, bool baseline, const Json& full)
  {
    if (producer.empty()) {
      for (const auto& file : fs::directory_iterator(directory)) {
        if (file.path().filename() == "error.json")
          continue;
        const auto frame = Json::parse(std::ifstream(file.path()));
        if (frame.at("phase") == phase && frame.at("sequence") == 0)
          producer = frame.at("producer").get<std::string>();
      }
      assert(!producer.empty());
    }
    auto frame = Json::parse(std::ifstream(nextPath()));
    assert(frame.at("phase") == phase && frame.at("sequence") == sequence);
    assert(frame.at("scope") == (baseline ? "routing" : "patch"));
    ++sequence;
    apply(scene, frame);
    if (baseline)
      delta.reset();
    Json legacy = {{"scope", "routing"}, {"objects", full}};
    auto next = delta.prepare(legacy);
    delta.commit(next);
    apply(reference, legacy);
    assert(reference == full && values(scene) == values(reference));
    return frame;
  }
};

static Json box(const PlanarRect& rect)
{
  return {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
}

static Json fullDetailed(const Routes& routes, const Patches& patches, const std::vector<Violation>* violations)
{
  Json objects = Json::object();
  auto& db = RTDM.getDatabase();
  ecc::replay::ShapeKeys keys;
  auto layer = [&](int index, bool routing) {
    return routing ? db.get_routing_layer_list().at(index).get_layer_name() : db.get_cut_layer_list().at(index).get_layer_name();
  };
  auto put = [&](int net, const LayerRect& rect, const std::string& kind, const std::string& via) {
    Json object = {{"kind", kind}, {"name", db.get_net_list().at(net).get_net_name()},
                   {"layer", layer(rect.get_layer_idx(), kind != "via")}, {"bbox", box(rect)}};
    if (!via.empty())
      object["via_master"] = via;
    objects[keys.next("rt:" + kind + ":", object.dump())] = std::move(object);
  };
  for (const auto& [net, segments] : routes) {
    for (auto segment : segments) {
      std::string via;
      if (segment.hasValidViaMaster()) {
        const auto& idx = segment.get_via_master_idx();
        via = db.get_layer_via_master_list().at(idx.get_below_layer_idx()).at(idx.get_via_idx()).get_via_name();
      }
      for (const auto& rect : RTDM.getNetDetailedShapeList(net, segment))
        put(net, rect, rect.get_is_routing() ? "wire" : "via", via);
    }
  }
  for (const auto& [net, rectangles] : patches)
    for (const auto& rect : rectangles)
      put(net, LayerRect(rect.get_real_rect(), rect.get_layer_idx()), "route_patch", "");
  if (violations) {
    for (const auto& violation : *violations) {
      const auto& shape = violation.get_violation_shape();
      Json object = {{"kind", "route_violation"}, {"layer", layer(shape.get_layer_idx(), violation.get_is_routing())},
                     {"name", GetViolationTypeName()(violation.get_violation_type())}, {"bbox", box(shape.get_real_rect())},
                     {"net_ids", violation.get_violation_net_set()}, {"required_size", violation.get_required_size()},
                     {"is_routing", violation.get_is_routing()}, {"units", "DBU"}};
      objects[keys.next("violation:", object.dump())] = std::move(object);
    }
  }
  return objects;
}

static Json fullGlobal(const GlobalRouterTestAccess& gr, Json& metrics)
{
  auto& db = RTDM.getDatabase();
  auto& layers = db.get_routing_layer_list();
  auto& axis = db.get_gcell_axis();
  Json objects = Json::object();
  ecc::replay::ShapeKeys keys;
  for (const auto& net : gr.nets) {
    auto put = [&](LayerCoord a, LayerCoord b) {
      const auto first = RTUTIL.getRealRectByGCell(a.get_x(), a.get_y(), axis).getMidPoint();
      const auto second = RTUTIL.getRealRectByGCell(b.get_x(), b.get_y(), axis).getMidPoint();
      const auto x1 = first.get_x(), y1 = first.get_y(), x2 = second.get_x(), y2 = second.get_y();
      Json object = {{"kind", "guide"}, {"name", net.get_origin_net()->get_net_name()},
                     {"layer", layers.at(a.get_layer_idx()).get_layer_name()},
                     {"bbox", {std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)}},
                     {"segment", {{"begin", {x1, y1}}, {"end", {x2, y2}}, {"width", 0}}},
                     {"target_layer", layers.at(b.get_layer_idx()).get_layer_name()}};
      objects[keys.next("guide:", object.dump())] = std::move(object);
    };
    for (const auto& wire : net.get_tree().wire_list)
      put(wire.first, wire.second);
    for (const auto& via : net.get_tree().via_list)
      put(LayerCoord(via.coord, via.bottom_layer_idx), LayerCoord(via.coord, via.top_layer_idx));
  }
  double demand = 0, supply = 0, overflow = 0;
  for (int z = gr.grid.getBottomLayerIdx(); z <= gr.grid.getTopLayerIdx(); ++z) {
    for (int x = 0; x < gr.grid.getXSize(); ++x) {
      for (int y = 0; y < gr.grid.getYSize(); ++y) {
        if (!gr.grid.hasWireEdge({x, y, z}))
          continue;
        const auto& edge = gr.grid.getWireEdge({x, y, z});
        demand += edge.getDemand();
        supply += edge.getUsableSupply();
        overflow += edge.getOverflow();
        if (edge.getDemand() == 0 && edge.getOverflow() == 0)
          continue;
        objects["congestion:" + std::to_string(z) + ":" + std::to_string(x) + ":" + std::to_string(y)]
            = {{"kind", "route_congestion"}, {"layer", layers.at(z).get_layer_name()},
               {"bbox", box(RTUTIL.getRealRectByGCell(x, y, axis))}, {"demand", edge.getDemand()},
               {"capacity", edge.getUsableSupply()}, {"overflow", edge.getOverflow()},
               {"direction", gr.grid.isHorizontalLayer(z) ? "horizontal" : "vertical"},
               {"blocked", edge.getUsableSupply() <= 0}, {"units", "tracks"}};
      }
    }
  }
  metrics = {{"pass", 42}, {"demand", demand}, {"capacity", supply}, {"overflow", overflow}};
  return objects;
}

static Json global(Frames& frames, GlobalRouterTestAccess& gr, const char* phase, bool baseline = false)
{
  gr.capture(phase);
  Json metrics;
  auto frame = frames.check(phase, baseline, fullGlobal(gr, metrics));
  assert(frame.at("metrics") == metrics);
  return frame;
}

static void testGlobal(Frames& frames, GlobalRouterTestAccess& gr)
{
  gr.grid.init({3, 3, 3, 0, 2, {true, false, true}});
  for (int i : {9, 1})
    gr.nets.emplace_back().initFromPins(&RTDM.getDatabase().get_net_list()[i], false, {}, gr.grid);
  GRTree tree;
  tree.wire_list.push_back({{0, 0, 0}, {2, 0, 0}});
  tree.via_list.push_back({{2, 0}, 0, 1});
  gr.nets.front().set_tree(tree);
  gr.nets.back().set_tree(tree);
  auto& busy = gr.grid.getWireEdge({0, 0, 0});
  busy.supply = 3;
  busy.routing_demand = 4.5;
  auto& idle = gr.grid.getWireEdge({1, 1, 1});
  idle.supply = 9;
  idle.blocked_demand = 1;
  idle.reserved_supply = 2;
  gr.grid.getWireEdge({1, 1, 2}).routing_demand = 0.25;
  auto first = global(frames, gr, "patternRoute", true);
  assert(first.at("metrics").at("capacity") == 9.0 && first.at("objects").size() == 6);
  std::swap(gr.nets.front(), gr.nets.back());
  gr.capture("global_reroute_accepted");
  assert(!fs::exists(frames.nextPath()));
  std::swap(tree.wire_list.front().first, tree.wire_list.front().second);
  gr.nets.front().set_tree(tree);
  auto reversed = global(frames, gr, "reversed");
  assert(reversed.at("objects").size() == 1 && reversed.at("remove").size() == 1);
  tree.via_list.front().top_layer_idx = 2;
  gr.nets.front().set_tree(tree);
  busy.supply = 5;
  frames.blockRename();
  gr.capture("blocked");
  frames.unblockRename();
  auto retry = global(frames, gr, "global-retry");
  assert(retry.at("objects").size() == 2 && retry.at("remove").size() == 1);
  busy.routing_demand = 0;
  auto cleared = global(frames, gr, "cleared");
  assert(cleared.at("remove") == Json::array({"congestion:0:0:0"}));
  gr.nets.pop_back();
  assert(global(frames, gr, "removed-net").at("remove").size() == 2);
  gr.nets.front().get_origin_net()->set_net_name("renamed");
  const auto renamed = global(frames, gr, "renamed-guide");
  assert(renamed.at("objects").size() == 2 && renamed.at("remove").size() == 2);
  idle.supply = 12;
  gr.capture("idle-capacity-only");
  assert(!fs::exists(frames.nextPath()));
  auto complete = global(frames, gr, "global_route_complete");
  assert(complete.at("objects").empty() && complete.at("remove").empty());
}

static void testDetailed(Frames& frames)
{
  Routes routes;
  routes[1] = {{{0, 0, 0}, {20, 0, 0}}, {{0, 0, 0}, {20, 0, 0}}};
  routes[9] = {{{10, 10, 0}, {10, 10, 1}, ViaMasterIdx(0, 0)}};
  Patches patches;
  EXTLayerRect patch;
  patch.set_real_rect({2, 3, 4, 6});
  patch.set_layer_idx(0);
  patches[4] = {patch, patch};
  std::vector<Violation> violations;
  auto capture = [&](const char* phase, size_t expected_expansions, bool baseline = false) {
    auto* markers = violations.empty() ? nullptr : &violations;
    replay_shape_expansions = 0;
    captureReplayRouting(phase, routes, patches, 5, violations.size(), markers, {{"pass", 17}});
    assert(replay_shape_expansions == expected_expansions);
    auto frame = frames.check(phase, baseline, fullDetailed(routes, patches, markers));
    assert(frame.at("metrics") == Json({{"iteration", 5}, {"routed_nets", routes.size()}, {"violations", violations.size()}, {"pass", 17}}));
    return frame;
  };
  std::weak_ptr<void> old_gr = ecc::replay::routingSession("global").cache;
  assert(!old_gr.expired());
  assert(capture("track_assignment_complete", 3, true).at("objects").size() == 7);
  assert(old_gr.expired());
  assert(capture("detailed_route_iteration", 0).at("objects").empty());
  routes.at(9).front().set_via_master_idx(ViaMasterIdx(0, 1));
  auto changed = capture("via-master-only", 1);
  assert(changed.at("remove").size() == 3 && changed.at("objects").size() == 3);
  for (const auto& object : changed.at("objects"))
    assert(object.at("via_master") == "via-B");
  patches[1] = {patch};
  capture("added-patch", 2);
  patches[1].front().set_grid_rect({3, 4, 5, 6});
  capture("grid-only", 0);
  patches[1].front().get_real_rect().set_ll_x(1);
  capture("real-rect", 2);
  patches[4].pop_back();
  routes[1].pop_back();
  auto duplicates = capture("fewer-duplicates", 1);
  assert(duplicates.at("objects").empty() && duplicates.at("remove").size() == 2);
  for (const auto& id : duplicates.at("remove"))
    assert(id.get<std::string>().ends_with(":1"));
  auto& marker = violations.emplace_back();
  marker.set_violation_type(ViolationType::kMetalShort);
  marker.set_violation_shape(patch);
  marker.set_violation_net_set({1, 4});
  marker.set_required_size(5);
  marker.set_is_routing(true);
  capture("only-violation", 0);
  marker.set_required_size(6);
  capture("required-size", 0);
  marker.set_violation_net_set({9});
  capture("net-ids", 0);
  marker.set_is_routing(false);
  capture("cut-violation", 0);
  marker.set_violation_type(ViolationType::kCutShort);
  capture("violation-type", 0);
  marker.get_violation_shape().get_real_rect().set_ur_y(8);
  capture("violation-rect", 0);
  violations.clear();
  patches.erase(4);
  routes.erase(9);
  routes[1].front().get_second().set_x(40);
  frames.blockRename();
  captureReplayRouting("blocked", routes, patches);
  frames.unblockRename();
  auto retry = capture("detailed-retry", 1);
  assert(retry.at("remove").size() == 6 && retry.at("objects").size() == 1);
  RTDM.getDatabase().get_net_list()[1].set_net_name("reassigned");
  assert(capture("renamed-detailed", 1).at("objects").size() == 2);
  routes.clear();
  assert(capture("patch-only", 0).at("remove").size() == 1);
  patches.clear();
  assert(capture("detailed_route_final", 0).at("remove").size() == 1);
  assert(frames.scene.empty());
}

static void testLifetime(Frames& frames, GlobalRouterTestAccess& gr)
{
  std::weak_ptr<void> detailed = ecc::replay::routingSession("detailed").cache;
  assert(!detailed.expired());
  global(frames, gr, "patternRoute", true);
  assert(detailed.expired());
  auto before = frames.scene;
  ecc::replay::reset();
  assert(!ecc::replay::routingSession("global").cache);
  gr.resume(frames.directory.parent_path() / "checkpoint");
  Frames resumed(frames.directory);
  // A resumed run skips patternRoute: completion itself must be a baseline.
  global(resumed, gr, "global_route_complete", true);
  assert(resumed.scene == before && resumed.producer != frames.producer);
  Routes routes;
  routes[1] = {{{0, 0, 0}, {10, 0, 0}}};
  captureReplayRouting("before-reinit", routes, {});
  resumed.check("before-reinit", true, fullDetailed(routes, {}, nullptr));
  std::weak_ptr<void> old = ecc::replay::routingSession("detailed").cache;
  DataManager::destroyInst();
  assert(old.expired());
  initDatabase();
  RTDM.getDatabase().get_net_list()[1].set_net_name("reassigned");
  RTDM.getDatabase().get_routing_layer_list()[0].set_min_width(10);
  replay_shape_expansions = 0;
  captureReplayRouting("after-reinit", routes, {});
  assert(replay_shape_expansions == 1);
  resumed.check("after-reinit", true, fullDetailed(routes, {}, nullptr));
  DataManager::initInst();
  assert(!ecc::replay::routingSession("detailed").cache);
}
}  // namespace irt

int main()
{
  using namespace irt;
  auto root = (fs::temp_directory_path() / "ecc-replay-incremental-XXXXXX").string();
  assert(mkdtemp(root.data()));
  Frames frames(fs::path(root) / "capture");
  setenv("ECC_REPLAY_CAPTURE_DIR", frames.directory.c_str(), 1);
  initDatabase();
  GlobalRouterTestAccess gr;
  testGlobal(frames, gr);
  testDetailed(frames);
  testLifetime(frames, gr);
  DataManager::destroyInst();
  ecc::replay::reset();
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  fs::remove_all(root);
}

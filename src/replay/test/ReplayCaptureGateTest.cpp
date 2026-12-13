#include <array>
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

#include "design/DesignStore.h"
#include "geometry/PhysicalDesignService.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"
#include "ReplayCapture.h"
#include "ReplayRoutingDelta.h"

static void test_shape_keys_and_layers()
{
  using namespace eccdb;
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design(tech.techRegistry(), library.libraryRegistry());
  const auto metal = tech.createRoutingLayer({.name = "M1"}, {.width = 10});
  const auto cut = tech.createCutLayer({.name = "V1"}, {.width = 2});
  for (const auto layer : {TechLayerId{metal.entity()}, TechLayerId{cut.entity()}}) {
    (void) design.fillStorage().createFill({.layer = layer, .geometry = {.rects = {{1, 2, 3, 4}, {1, 2, 3, 4}}}});
  }
  const auto master = library.cellMasterStorage().createCellMaster(
      {.name = "M", .type = LibraryCellMasterType::kBlock, .width = 10, .height = 20});
  const auto id = design.netlistStorage().createInstance({.name = "u", .master = master, .origin = {40, 50},
      .orientation = DesignOrientation::kFE, .placement_status = DesignPlacementStatus::kFixed,
      .flags = DesignInstanceFlag::kHasHalo, .halo = {1, 2, 3, 4}});
  const PhysicalDesignService service(tech, library, design);
  const auto scene = ecc::replay::geometry(service);
  assert(scene == ecc::replay::geometry(service));
  using Json = nlohmann::json;
  auto visited = Json::object();
  ecc::replay::visitGeometry(service, [&](std::string key, Json object) {
    assert(!visited.contains(key));
    visited[std::move(key)] = std::move(object);
  });
  assert(visited == scene);
  assert(scene.at("inst:u") == ecc::replay::instance(service, id));
  assert(scene.at("inst:u") == Json({{"kind", "macro"}, {"name", "u"}, {"master", "M"}, {"bbox", {40, 50, 60, 60}},
                                    {"orient", 6}, {"fixed", true}, {"placed", true}, {"pins", Json::object()}}));
  assert(scene.at("halo:u").at("bbox") == Json::array({39, 48, 63, 64}));
  std::map<std::string, int> counts;
  for (auto it = scene.begin(); it != scene.end(); ++it) {
    if (it.value().at("kind") == "fill") {
      assert(it.key().starts_with("g:fill:"));
      assert(it.key().size() == std::string("g:fill:").size() + 16 + 2);
      ++counts[it.value().at("layer").get<std::string>()];
    }
  }
  assert(counts.size() == 2 && counts["M1"] == 2 && counts["V1"] == 2);
}

static void test_instance_pin_positions_and_vias()
{
  using namespace eccdb;
  using Json = nlohmann::json;
  TechStore tech;
  LibraryStore library{tech.techRegistry()};
  DesignStore design(tech.techRegistry(), library.libraryRegistry());
  const auto m1 = tech.createRoutingLayer({.name = "M1"}, {.width = 10});
  const auto v1 = tech.createCutLayer({.name = "V1"}, {.width = 2});
  const auto m2 = tech.createRoutingLayer({.name = "M2"}, {.width = 10});
  const auto via = tech.viaMasterStorage().createFixedViaMaster({.name = "VIA12"}, {.bottom_layer = m1,
                                                                                    .bottom_geometry = {.rects = {{-2, -1, 2, 1}}},
                                                                                    .cut_layer = v1,
                                                                                    .cut_geometry = {.rects = {{-1, -1, 1, 1}}},
                                                                                    .top_layer = m2,
                                                                                    .top_geometry = {.rects = {{-3, -2, 3, 2}}}});
  const auto master = library.cellMasterStorage().createCellMaster({.name = "M", .width = 20, .height = 30});
  auto& terms = library.masterTermStorage();
  auto& ports = library.masterPortStorage();
  const auto a = terms.createMasterTerm(master, {.name = "A"});
  const auto y = terms.createMasterTerm(master, {.name = "Y"});
  (void) terms.createMasterTerm(master, {.name = "EMPTY"});
  (void) ports.createMasterPort(a, {.layer_clauses = {{.layer = TechLayerId{m1.entity()}, .geometry = {.rects = {{2, 4, 6, 8}}}}}});
  (void) ports.createMasterPort(
      y, {.layer_clauses = {{.layer = TechLayerId{m1.entity()},
                             .geometry = {.rects = {{1, 2, 5, 6}}, .polygons = {{.points = {{2, 1}, {8, 1}, {2, 3}}}}}}}});
  (void) ports.createMasterPort(y, {.vias = {{.via = via, .origin = {8, 11}}}});
  auto& netlist = design.netlistStorage();
  const auto north
      = netlist.createInstance({.name = "north", .master = master, .origin = {40, 50}, .placement_status = DesignPlacementStatus::kPlaced});
  const auto flipped = netlist.createInstance({.name = "flipped",
                                               .master = master,
                                               .origin = {100, 200},
                                               .orientation = DesignOrientation::kFE,
                                               .placement_status = DesignPlacementStatus::kPlaced});
  const auto unplaced = netlist.createInstance({.name = "unplaced", .master = master});
  const PhysicalDesignService service(tech, library, design);
  const auto scene = ecc::replay::geometry(service);
  const auto check = [&](const char* key, DesignInstanceId id, Json a, Json y, Json empty) {
    const auto& captured = scene.at(key);
    assert(captured == ecc::replay::instance(service, id));
    assert(captured.at("pins").at("A").at("position") == a);
    assert(captured.at("pins").at("Y").at("position") == y);
    assert(captured.at("pins").at("EMPTY").at("position") == empty);
  };
  check("inst:north", north, {44, 56}, {43, 52}, {40, 50});
  check("inst:flipped", flipped, {124, 216}, {128, 217}, {100, 200});
  check("inst:unplaced", unplaced, {0, 0}, {0, 0}, {0, 0});

  using Bbox = std::array<int32_t, 4>;
  std::map<std::string, std::multiset<Bbox>> via_boxes;
  for (const auto& object : scene) {
    if (object.at("kind") != "via")
      continue;
    assert(object.at("name") == "Y" && object.at("net_kind") == "pin");
    via_boxes[object.at("layer").get<std::string>()].insert(object.at("bbox").get<Bbox>());
  }
  const decltype(via_boxes) expected{{"M1", {{46, 60, 50, 62}, {118, 210, 120, 214}}},
                                     {"V1", {{47, 60, 49, 62}, {118, 211, 120, 213}}},
                                     {"M2", {{45, 59, 51, 63}, {117, 209, 121, 215}}}};
  assert(via_boxes == expected);
}

int main()
{
  test_shape_keys_and_layers();
  test_instance_pin_positions_and_vias();
  // The payload represents expensive geometry traversal/allocation. Off must
  // never enter it, even if accidentally wired at a hot algorithm boundary.
  using Json = nlohmann::json;
  ecc::replay::RoutingDelta delta;
  const Json first = {{"wire:a", {{"bbox", {0, 0, 10, 1}}}}, {"via:a", {{"master", "VIA12"}}}};
  const Json changed = {{"wire:b", {{"bbox", {0, 0, 20, 1}}}}, {"via:a", {{"master", "VIA12"}}}};
  Json restored;
  for (const auto& objects : {first, changed, first}) {
    Json frame = {{"scope", "routing"}, {"objects", objects}};
    auto next = delta.prepare(frame);
    delta.commit(next);
    if (frame["scope"] == "routing")
      restored = frame["objects"];
    else {
      for (const auto& key : frame["remove"])
        restored.erase(key.get<std::string>());
      restored.update(frame["objects"]);
    }
    assert(restored == objects);
  }
  delta.reset();
  Json new_attempt = {{"scope", "routing"}, {"objects", changed}};
  auto next = delta.prepare(new_attempt);
  delta.commit(next);
  assert(new_attempt == Json({{"scope", "routing"}, {"objects", changed}}));
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  size_t calls = 0;
  for (int i = 0; i < 10000; ++i)
    ecc::replay::guarded([&] {
      ++calls;
      throw std::runtime_error("must not run");
    });
  assert(calls == 0);
  setenv("ECC_REPLAY_CAPTURE_DIR", "", 1);
  ecc::replay::guarded([&] { ++calls; });
  assert(calls == 0);
  auto directory = std::filesystem::temp_directory_path() / "ecc-replay-gate-XXXXXX";
  auto name = directory.string();
  assert(mkdtemp(name.data()));
  setenv("ECC_REPLAY_CAPTURE_DIR", name.c_str(), 1);
  ecc::replay::guarded([&] {
    ++calls;
    ecc::replay::sample("route_test", "run routing", nlohmann::json::object(), "patch");
  });
  assert(calls == 1);
  size_t samples = 0;
  for (const auto& file : std::filesystem::directory_iterator(name)) {
    std::ifstream stream(file.path());
    const auto frame = nlohmann::json::parse(stream);
    assert(frame.at("phase") == "route_test");
    ++samples;
  }
  assert(samples == 1);
  for (const char* anchor : {"", "invalid", "2ns"}) {
    auto root = std::filesystem::path(name) / (std::string("offset-") + anchor);
    setenv("ECC_REPLAY_CAPTURE_DIR", root.c_str(), 1);
    setenv("ECC_REPLAY_OFFSET_NS", anchor, 1);
    ecc::replay::sample("first", "route", first, "routing");
    auto initial = std::filesystem::directory_iterator(root)->path();
    auto baseline = Json::parse(std::ifstream(initial));
    auto producer = baseline.at("producer").get<std::string>();
    assert(!producer.empty() && initial.filename() == producer + "-0.json");
    assert(baseline.at("sequence") == 0 && baseline.at("objects") == first);
    ecc::replay::sample("unchanged", "route", first, "routing", "algorithm_state", Json::object(), true);
    auto retry = root / (producer + "-1.json");
    std::filesystem::create_directory(retry);  // Fail at rename after writing the entire frame.
    ecc::replay::sample("blocked", "route", changed, "routing");
    assert(std::filesystem::exists(root / "error.json"));
    assert(!std::filesystem::exists(retry.string() + ".tmp"));
    std::filesystem::remove(retry);
    ecc::replay::sample("retry", "route", changed, "routing");
    auto patch = Json::parse(std::ifstream(retry));
    assert(patch.at("sequence") == 1 && patch.at("scope") == "patch");
    assert(patch.at("objects") == Json({{"wire:b", changed.at("wire:b")}}));
    assert(patch.at("remove") == Json::array({"wire:a"}));
  }
  const auto repeated = std::filesystem::path(name) / "same-directory";
  setenv("ECC_REPLAY_CAPTURE_DIR", repeated.c_str(), 1);
  setenv("ECC_REPLAY_OFFSET_NS", "-9223372036854775808", 1);
  ecc::replay::sample("negative", "route", first, "routing");
  ecc::replay::sample("continued", "route", changed, "routing");
  ecc::replay::reset();
  ecc::replay::sample("reset", "route", first, "routing");
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  assert(!ecc::replay::enabled());
  setenv("ECC_REPLAY_CAPTURE_DIR", repeated.c_str(), 1);
  ecc::replay::sample("re-enabled", "route", first, "routing");
  setenv("ECC_REPLAY_OFFSET_NS", "9223372036854775807", 1);
  ecc::replay::sample("offset-change", "route", first, "routing");

  std::map<std::string, Json> runs;
  for (const auto& file : std::filesystem::directory_iterator(repeated)) {
    auto frame = Json::parse(std::ifstream(file.path()));
    runs.emplace(frame.at("phase").get<std::string>(), std::move(frame));
  }
  assert(runs.size() == 5);
  for (const auto* phase : {"negative", "reset", "re-enabled", "offset-change"}) {
    const auto& frame = runs.at(phase);
    assert(frame.at("sequence") == 0 && frame.at("scope") == "routing");
    assert(frame.at("objects") == first && frame.at("elapsed_ns").get<int64_t>() >= 0);
  }
  assert(runs.at("continued").at("sequence") == 1 && runs.at("continued").at("scope") == "patch");
  assert(runs.at("offset-change").at("elapsed_ns") == INT64_MAX);
  ecc::replay::reset();
  unsetenv("ECC_REPLAY_OFFSET_NS");
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  std::filesystem::remove_all(name);
}

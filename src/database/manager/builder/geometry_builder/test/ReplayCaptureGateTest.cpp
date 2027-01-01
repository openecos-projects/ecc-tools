#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

#include "IdbDesign.h"
#include "IdbViaMaster.h"
#include "IdbVias.h"
#include "ReplayShapeKey.h"
#include "ReplayCapture.h"
#include "ReplayRoutingDelta.h"

static void test_shape_keys_and_layers()
{
  idb::IdbViaMaster master;
  idb::IdbLayout layout;
  layout.initDie(0, 0, 1000, 800);
  idb::IdbDesign design(&layout);
  auto* metal = layout.get_layers()->set_layer("M1", "ROUTING");
  auto* cut = layout.get_layers()->set_layer("V1", "CUT");
  assert(metal->get_id() == cut->get_id());
  for (auto* layer : {metal, cut}) {
    auto* fill = design.get_fill_list()->add_fill_layer(layer);
    fill->add_rect(1, 2, 3, 4);
    fill->add_rect(1, 2, 3, 4);
  }

  auto* top = layout.get_layers()->set_layer("M2", "ROUTING");
  master.set_name("VIA12");
  master.set_type_fixed();
  for (auto* layer : {metal, cut, top}) {
    auto* fixed = master.add_fixed(layer->get_name());
    fixed->set_layer(layer);
    fixed->add_rect(-2, -2, 2, 2);
  }
  master.set_via_shape();
  auto* net = design.get_net_list()->add_net("n\"\\\nvia");
  auto* segment = net->get_wire_list()->add_wire()->add_segment();
  segment->set_layer(metal);
  segment->set_layer_name("M1");
  segment->set_is_via(true);
  auto* via = new idb::IdbVia();
  via->set_instance_reference(&master);
  via->set_coordinate(100, 200);
  segment->set_via(via);
  auto* grid = layout.get_track_grid_list()->add_track_grid();
  grid->get_track()->set_direction(idb::IdbTrackDirection::kDirectionX);
  grid->get_track()->set_start(100);
  grid->get_track()->set_pitch(200);
  grid->get_track()->set_width(2);
  grid->set_track_number(1);
  grid->add_layer_list(metal);

  const auto scene = ecc::replay::geometry(design, layout);
  // Precomputed FNV-1a of the sorted compact JSON (not native field hashes).
  for (const auto* hash : {"9586ab0c901eb22b", "17ed59934a9e103c"}) {
    const auto prefix = std::string("g:fill:") + hash;
    assert(scene.at(prefix + ":0") == scene.at(prefix + ":1"));
  }
  for (const auto* hash : {"5bbed2e796e24846", "5b9e775c395ee465", "0d76dd0164553657"}) {
    const auto& object = scene.at(std::string("g:via:") + hash + ":0");
    assert(object.at("net_kind") == "signal" && object.at("name") == net->get_net_name());
  }
  assert(scene.at("g:track_grid:800fe3ac79d9505c:0").at("segment").at("width") == 2);
  assert(scene == ecc::replay::geometry(design, layout));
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

static void test_native_hash()
{
  const auto digest = [](double value, std::string_view left, std::string_view right) {
    ecc::replay::ShapeHash hash;
    hash.addInt(-4);
    hash.addUint(UINT64_MAX);
    hash.addBool(false);
    hash.addDouble(value);
    hash.addString(left);
    hash.addString(right);
    return hash.finish();
  };
  auto hash = digest(0.0, "a", "bc");
  assert(hash == digest(-0.0, "a", "bc"));
  assert(hash != digest(0.0, "ab", "c"));
  assert(hash != digest(0.25, "a", "bc"));
  ecc::replay::ShapeKeys keys;
  keys.reserve(2);
  assert(keys.next("guide:", uint64_t{0xab}) == "guide:00000000000000ab:0");
  assert(keys.next("guide:", uint64_t{0xab}) == ecc::replay::ShapeKeys::format("guide:", 0xab, 1));
}

static void test_routing_session(const std::filesystem::path& root)
{
  using namespace ecc::replay;
  using Json = nlohmann::json;
  namespace fs = std::filesystem;
  setenv("ECC_REPLAY_CAPTURE_DIR", root.c_str(), 1);
  const Json objects = {{"rt:1", 1}};
  std::weak_ptr<void> retained;
  const auto baseline = [&](const char* producer) {
    auto cache = std::make_shared<int>(12);
    auto epoch = commitRoutingSample(producer, 0, "base", "route", objects, Json::array(), "routing", "algorithm_state", Json::object(),
                                     true, cache);
    assert(epoch && *epoch && routingSession(producer).epoch == *epoch && routingSession(producer).cache == cache);
    retained = cache;
    return *epoch;
  };
  const auto patch = [&](const char* producer, uint64_t epoch, bool skip) {
    return commitRoutingSample(producer, epoch, "patch", "route", Json::object(), skip ? Json::array() : Json::array({"rt:1"}),
                               "patch", "algorithm_state", Json::object(), skip);
  };
  const auto epoch = baseline("global");
  assert(!routingSession("detailed").cache);
  const auto first = fs::directory_iterator(root)->path();
  const auto tag = Json::parse(std::ifstream(first)).at("producer").get<std::string>();
  auto path = [&](int seq) { return root / (tag + "-" + std::to_string(seq) + ".json"); };
  assert(patch("global", epoch, true) == epoch && !fs::exists(path(1)));
  fs::create_directory(path(1));
  assert(!commitRoutingSample("detailed", 0, "failed", "route", objects, Json::array(), "routing"));
  assert(fs::exists(root / "error.json") && !fs::exists(path(1).string() + ".tmp"));
  assert(!retained.expired() && routingSession("global").epoch == epoch);
  fs::remove(path(1));
  assert(patch("global", epoch, false) == epoch);
  assert(Json::parse(std::ifstream(path(1))).at("remove") == Json::array({"rt:1"}));
  auto previous = retained;
  const auto next = baseline("detailed");
  assert(next > epoch && previous.expired());
  assert(!patch("detailed", 0, true) && !patch("detailed", epoch, true) && !patch("global", next, true));
  assert(!fs::exists(path(3)) && !retained.expired());
  fs::create_directory(path(3));
  sample("failed-legacy", "route", objects, "routing");
  assert(!retained.expired());
  fs::remove(path(3));
  sample("legacy", "route", objects, "routing");
  assert(retained.expired() && !routingSession("detailed").epoch);
  sample("legacy-next", "route", objects, "routing");
  assert(Json::parse(std::ifstream(path(3))).at("scope") == "routing");
  assert(Json::parse(std::ifstream(path(4))).at("scope") == "patch");
  baseline("global");
  sample("legacy-again", "route", objects, "routing");
  assert(retained.expired() && Json::parse(std::ifstream(path(6))).at("scope") == "routing");
  baseline("global");
  analysisPhase("analysis", "route");
  assert(retained.expired());
  baseline("global");
  invalidateRoutingCache();
  assert(retained.expired() && !routingSession("global").epoch);
  baseline("global");
  setenv("ECC_REPLAY_OFFSET_NS", "123", 1);
  assert(!routingSession("global").epoch && retained.expired());
  baseline("global");
  setenv("ECC_REPLAY_CAPTURE_DIR", (root / "other").c_str(), 1);
  assert(!routingSession("global").epoch && retained.expired());
  baseline("global");
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  assert(!enabled() && retained.expired());
  setenv("ECC_REPLAY_CAPTURE_DIR", root.c_str(), 1);
  baseline("global");
  reset();
  assert(retained.expired() && fs::exists(root / "error.json"));  // Retry never makes this attempt publishable.
}

int main()
{
  test_native_hash();
  test_shape_keys_and_layers();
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
  test_routing_session(std::filesystem::path(name) / "routing-session");
  ecc::replay::reset();
  unsetenv("ECC_REPLAY_OFFSET_NS");
  unsetenv("ECC_REPLAY_CAPTURE_DIR");
  std::filesystem::remove_all(name);
}

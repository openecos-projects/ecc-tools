// SPDX-License-Identifier: MulanPSL-2.0
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>
#include <thread>
#include <atomic>

#include "DataManager.hpp"

namespace {
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

void checkSessionNames()
{
  using namespace ista;
  DataManager::initInst();
  auto& db = STADM.getDatabase();
  require(&STADM.getStringTable() == &db.strings() && &db.strings() == &db.graph().strings(), "session name storage is split");
  auto& pin = db.network().pins()["U:A"];
  pin.set_pin_name("A");
  pin.set_full_name("U:A");
  pin.set_instance_name("U");
  pin.set_net_name("net");
  require(pin.get_pin_name(db.strings()) == "A" && pin.get_full_name(db.strings()) == "U:A"
              && pin.get_instance_name(db.strings()) == "U" && pin.get_net_name(db.strings()) == "net",
          "session setters bypassed the database table");
  const auto retained = db.network();
  db = Database{};
  auto& next = db.network().pins()["V:Y"];
  next.set_pin_name(db.strings(), "Y");
  next.set_full_name(db.strings(), "V:Y");
  next.set_instance_name(db.strings(), "V");
  next.set_net_name(db.strings(), "out");
  require(next.get_pin_name() == "Y" && next.get_full_name() == "V:Y" && next.get_instance_name() == "V" && next.get_net_name() == "out",
          "session getters used stale IDs after database replacement");
  DataManager::destroyInst();
  const auto& old = retained.pins().at("U:A");
  require(old.get_pin_name(retained.strings()) == "A", "retained network lost its names");
  bool rejected = false;
  try {
    old.get_pin_name();
  } catch (const std::logic_error&) {
    rejected = true;
  }
  require(rejected, "session getter accepted a destroyed session");
  DataManager::initInst();
  require(STADM.getStringTable().size() == 1, "names leaked into the next session");
  DataManager::destroyInst();
}
}

int main()
{
  using namespace ista;
  static_assert(std::is_trivially_copyable_v<Pin> && std::is_trivially_destructible_v<Pin>);
  static_assert(sizeof(StringId) == 4);
  checkSessionNames();
  StringTable strings;
  require(strings.get({}).empty(), "zero ID is not empty");
  const std::string long_name = std::string(300, 'x') + ":Y";
  const auto id = strings.intern(long_name);
  const auto* address = &strings.get(id);
  const auto* bytes = strings.get(id).data();
  const std::string buffer = long_name + "suffix";
  require(strings.intern(std::string_view(buffer.data(), long_name.size())) == id, "substring lookup duplicated a name");
  for (int index = 0; index < 20000; ++index)
    strings.intern("new_" + std::to_string(index));
  require(&strings.get(id) == address && strings.get(id).data() == bytes, "string/index growth invalidated resolved names");
  // Published IDs remain readable while multiple workers intern new tags.
  std::atomic<bool> failed{false};
  std::vector<std::thread> workers;
  for (int worker = 0; worker < 4; ++worker)
    workers.emplace_back([&, worker] {
      for (int i = 0; i < 6000; ++i) {
        auto name = "worker_" + std::to_string(worker) + "_" + std::to_string(i);
        auto added = strings.intern(name);
        if (strings.get(added) != name || strings.get(id) != long_name || strings.intern(long_name) != id)
          failed.store(true);
      }
    });
  for (auto& worker : workers) worker.join();
  require(!failed.load(), "parallel append changed a published string or duplicated its ID");
  auto string_copy = strings;
  strings.intern("only_original");
  require(string_copy.get(id) == long_name, "copied string table changed ID meaning");
  bool rejected = false;
  try {
    strings.get(StringId{0xffffffff});
  } catch (const std::out_of_range&) {
    rejected = true;
  }
  require(rejected, "invalid string ID was accepted");
  auto owned = std::make_shared<StringTable>();
  NameMap<int> index(owned);
  std::map<std::string, int> reference;
  for (int i = 0; i < 1000; ++i) {
    auto temporary = std::string(100, 'q') + std::to_string(i);
    index[temporary] = i;
    reference[temporary] = i;
  }
  auto borrowed_copy = index;
  owned.reset();
  auto expected = reference.begin();
  for (const auto& [name, value] : borrowed_copy) {
    require(name == expected->first && value == expected->second, "shared name index changed lexical order or retained temporary bytes");
    require(borrowed_copy.find(name)->second == value, "shared name lookup changed");
    ++expected;
  }
  require(expected == reference.end(), "name index dropped entries");
  Database database;
  Pin pin;
  pin.set_pin_name(database.strings(), "Y");
  pin.set_full_name(database.strings(), long_name);
  pin.set_instance_name(database.strings(), std::string(300, 'x'));
  pin.set_net_name(database.strings(), "net");
  database.network().pins()[long_name] = pin;
  Arc arc;
  arc.deriveArcName();
  arc.set_owner_name(database.strings(), "net");
  arc.set_source_pin(database.strings(), long_name);
  arc.set_sink_pin(database.strings(), "out");
  require(pin.get_full_name_id() == arc.get_source_pin_id(), "Network and Graph duplicated a shared name");
  require(arc.get_arc_name(database.strings()) == "net:" + long_name + "->out", "derived arc name changed");
  Arc custom = arc;
  custom.set_arc_name(database.strings(), "custom");
  require(custom.get_arc_name(database.strings()) == "custom", "explicit arc name was replaced by derived text");
  custom.set_arc_name(database.strings(), "");
  require(custom.get_arc_name(database.strings()).empty(), "explicit empty arc name changed");
  arc.setLibertyArcId(database.strings(), LibertyArcId{"long_library_master_name", 3});
  database.graph().arcs().push_back(arc);
  auto& point = database.graph().points()[long_name];
  point.setDefaultClock(database.strings(), "clk");
  auto& state = point.get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise]["tag"];
  state.set_start_point(database.strings(), long_name);
  state.set_predecessor(database.strings(), "previous");
  state.set_path_state_tag(database.strings(), "tag");
  auto& vertex = database.graph().vertices().emplace_back();
  vertex.set_pin_name(database.strings(), long_name);
  vertex.set_timing_point(&point);
  Database copy = database;
  database = Database();
  require(copy.network().pins().at(long_name).get_full_name(copy.strings()) == long_name, "database copy borrowed destroyed string storage");
  require(copy.graph().arcs()[0].get_source_pin(copy.graph().strings()) == long_name, "graph copy lost string storage");
  Graph graph_copy = copy.graph();
  Network network_copy = copy.network();
  copy = Database();
  require(graph_copy.vertices()[0].get_pin_name() == long_name, "vertex name borrowed a destroyed owner");
  require(graph_copy.points().at(long_name).defaultClock() == "clk", "TimingPoint lost indexed clock");
  require(graph_copy.points().at(long_name).get_path_state_map().at(AnalysisType::kMax).at(PathSourceType::kInput).at(TransType::kRise).at("tag").get_start_point() == long_name,
          "path state lost indexed names after owner copy");
  require(graph_copy.arcs()[0].get_source_pin(graph_copy.strings()) == long_name, "standalone Graph copy lost name ownership");
  const auto binding = graph_copy.arcs()[0].libertyArcId(graph_copy.strings());
  require(binding && binding->cell == "long_library_master_name" && binding->index == 3, "Liberty binding lost its interned cell name");
  require(network_copy.pins().at(long_name).get_net_name(network_copy.strings()) == "net", "standalone Network copy lost name ownership");
  const auto old_id = network_copy.pins().at(long_name).get_net_name_id();
  network_copy.pins().at(long_name).set_net_name(network_copy.strings(), "changed");
  require(network_copy.strings().get(old_id) == "net", "name mutation changed an existing ID");
  std::vector<Pin> pins(10000, pin);
  require(pins[9999].get_full_name_id() == pin.get_full_name_id(), "flat Pin copy changed IDs");
}

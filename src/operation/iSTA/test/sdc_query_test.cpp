// SPDX-License-Identifier: MulanPSL-2.0
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "query/ObjectCatalog.hpp"
#include "query/ObjectQuery.hpp"
#if __has_include(<tcl8.6/tcl.h>)
#include <tcl8.6/tcl.h>
#else
#include <tcl.h>
#endif

namespace {

void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}

ista::Database makeLargeDesign(int blocks, int cells_per_block)
{
  ista::Database db;
  auto& net = db.network();
  net.setName("large_query_design");
  for (int b = 0; b < blocks; ++b) {
    const std::string blk = "u_blk_" + std::to_string(b);
    for (int c = 0; c < cells_per_block; ++c) {
      const bool seq = (c % 4 == 0);
      const std::string inst_name = blk + "/u_cell_" + std::to_string(c);
      auto& inst = net.instances()[inst_name];
      inst.set_instance_name(inst_name);
      inst.set_cell_name(seq ? "DFFX1" : "AND2X1");
      inst.set_is_sequential(seq);
      const std::vector<std::string> ports = seq ? std::vector<std::string>{"CK", "D", "Q"} : std::vector<std::string>{"A", "B", "Y"};
      for (const auto& port : ports) {
        const std::string full = inst_name + ":" + port;
        auto& pin = net.pins()[full];
        pin.set_full_name(db.strings(), full);
        pin.set_pin_name(db.strings(), port);
        pin.set_instance_name(db.strings(), inst_name);
        pin.set_direction((port == "Q" || port == "Y") ? ista::PinDirection::kOutput : ista::PinDirection::kInput);
        inst.get_pin_name_list().push_back(full);
      }
      const std::string net_name = blk + "/n_" + std::to_string(c);
      auto& wire = net.nets()[net_name];
      wire.set_net_name(net_name);
      wire.set_load_pin_list({inst_name + ":" + ports[0]});
    }
  }
  auto& clk = db.sdc().get_clock_map()["sys_clk"];
  clk.set_clock_name("sys_clk");
  clk.set_period(10.0);
  return db;
}

void testCatalogCachingAndInvalidation(Tcl_Interp* interp)
{
  using namespace ista::sdc;
  auto db = makeLargeDesign(25, 40);  // 1,000 instances, 3,000 pins, 1,000 nets.

  ObjectQueryOptions hier;
  hier.hierarchical = true;
  const auto first_ck = findObjects(interp, db, {"*/CK"}, QueryObjectType::kPin, hier);
  require(first_ck.size() == 250, "expected 250 sequential CK pins");
  const auto builds_after_first = catalogBuildCount(db);
  require(builds_after_first == 1, "expected exactly 1 pin catalog build");

  // 100 repeated wildcard/hierarchical queries must reuse the cached catalog.
  for (int i = 0; i < 100; ++i) {
    const std::string pat = "u_blk_" + std::to_string(i % 25) + "/u_cell_*/CK";
    const auto matched = findObjects(interp, db, {pat}, QueryObjectType::kPin);
    require(matched.size() == 10, "wildcard pin query result count changed");
  }
  require(catalogBuildCount(db) == builds_after_first, "wildcard pin queries rebuilt cached ObjectCatalog");

  // Adding a clock must be immediately visible without invalidating cached pins.
  auto& clk2 = db.sdc().get_clock_map()["aux_clk"];
  clk2.set_clock_name("aux_clk");
  clk2.set_period(5.0);
  require(findObjects(interp, db, {"*clk"}, QueryObjectType::kClock) == std::vector<std::string>{"aux_clk", "sys_clk"},
          "clock query missed newly added clock");
  require(findObjects(interp, db, {"u_blk_0/u_cell_*/CK"}, QueryObjectType::kPin).size() == 10,
          "pin query failed after clock addition");
  require(catalogBuildCount(db) == builds_after_first, "clock mutation unnecessarily invalidated cached pin catalog");

  // Filtered query evaluates attributes lazily from live Database state.
  ObjectQueryOptions seq_filter;
  seq_filter.filter = "is_sequential == true";
  const auto seq_cells = findObjects(interp, db, {"u_blk_0/*"}, QueryObjectType::kCell, seq_filter);
  require(seq_cells.size() == 10, "filtered cell query count mismatch");
  const auto builds_after_cells = catalogBuildCount(db);
  // In-place attribute mutation must be reflected immediately on live lookup.
  db.network().instances().at("u_blk_0/u_cell_1").set_is_sequential(true);
  const auto seq_cells_updated = findObjects(interp, db, {"u_blk_0/*"}, QueryObjectType::kCell, seq_filter);
  require(seq_cells_updated.size() == 11, "lazy attribute lookup missed in-place instance attribute update");
  require(catalogBuildCount(db) == builds_after_cells, "in-place attribute query unnecessarily rebuilt cell catalog");

  // Structural netlist mutation must automatically invalidate and rebuild cache.
  auto& added_inst = db.network().instances()["u_blk_0/u_added"];
  added_inst.set_instance_name("u_blk_0/u_added");
  added_inst.set_cell_name("DFFX1");
  added_inst.set_is_sequential(true);
  auto& added_pin = db.network().pins()["u_blk_0/u_added:CK"];
  added_pin.set_full_name(db.strings(), "u_blk_0/u_added:CK");
  added_pin.set_pin_name(db.strings(), "CK");
  added_pin.set_instance_name(db.strings(), "u_blk_0/u_added");
  added_pin.set_direction(ista::PinDirection::kInput);
  const auto updated_ck = findObjects(interp, db, {"u_blk_0/u_*/CK"}, QueryObjectType::kPin);
  require(updated_ck.size() == 11, "pin catalog cache failed to invalidate on netlist mutation");
  require(catalogBuildCount(db) > builds_after_cells, "netlist mutation did not trigger catalog rebuild");

  // Database copy must not share mutable cache state with original.
  ista::Database copied = db;
  auto& copy_pin = copied.network().pins()["u_blk_0/u_copy_only:CK"];
  copy_pin.set_full_name(copied.strings(), "u_blk_0/u_copy_only:CK");
  copy_pin.set_pin_name(copied.strings(), "CK");
  copy_pin.set_instance_name(copied.strings(), "u_blk_0/u_copy_only");
  copy_pin.set_direction(ista::PinDirection::kInput);
  copied.network().instances()["u_blk_0/u_copy_only"].set_instance_name("u_blk_0/u_copy_only");
  require(findObjects(interp, copied, {"u_blk_0/u_*/CK"}, QueryObjectType::kPin).size() == 12,
          "copied database query missed copy-only pin");
  require(findObjects(interp, db, {"u_blk_0/u_*/CK"}, QueryObjectType::kPin).size() == 11,
          "mutating copied database polluted original query cache");
}

void benchmarkQueries(Tcl_Interp* interp, int blocks, int cells_per_block, int queries)
{
  using namespace ista::sdc;
  auto db = makeLargeDesign(blocks, cells_per_block);
  const auto start = std::chrono::steady_clock::now();
  std::size_t total_matches = 0;
  for (int q = 0; q < queries; ++q) {
    const std::string pat = "u_blk_" + std::to_string(q % blocks) + "/u_cell_*/CK";
    total_matches += findObjects(interp, db, {pat}, QueryObjectType::kPin).size();
  }
  const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  std::cout << "pins=" << db.network().pins().size() << " queries=" << queries << " matches=" << total_matches
            << " builds=" << catalogBuildCount(db) << " seconds=" << elapsed << '\n';
}

}  // namespace

int main(int argc, char** argv)
{
  Tcl_FindExecutable(argv[0]);
  std::unique_ptr<Tcl_Interp, decltype(&Tcl_DeleteInterp)> interpreter(Tcl_CreateInterp(), Tcl_DeleteInterp);
  auto* interp = interpreter.get();
  if (argc == 5 && std::string(argv[1]) == "--bench") {
    benchmarkQueries(interp, std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]));
    return 0;
  }
  ista::Database db;
  for (const auto* name : {"bus[0]", "DATA", "dout"}) {
    auto& pin = db.network().pins()[name];
    pin.set_is_port(true);
    pin.set_pin_name(db.strings(), name);
    pin.set_direction(ista::PinDirection::kInput);
  }
  using namespace ista::sdc;
  if (findObjects(interp, db, {"bus[0]"}, QueryObjectType::kPort) != std::vector<std::string>{"bus[0]"})
    throw std::runtime_error("literal bus fallback changed");
  ObjectQueryOptions options;
  options.regexp = true;
  options.nocase = true;
  options.filter = "direction == in && name =~ d.*";
  if (findObjects(interp, db, {"d.*"}, QueryObjectType::kPort, options) != std::vector<std::string>{"DATA", "dout"})
    throw std::runtime_error("Tcl regexp/filter semantics changed");
  if (parseObjectPatterns(interp, "{bus[0]} DATA", false) != std::vector<std::string>{"bus[0]", "DATA"})
    throw std::runtime_error("Tcl list parsing changed");
  auto& network = db.network();
  network.nets()["DATA"].set_net_name("DATA");
  network.nets()["port_net"].set_pin_name_list({"DATA"});
  network.pins().at("DATA").set_net_name(network.strings(), "port_net");
  network.nets()["output_net"].set_pin_name_list({"dout"});
  network.pins().at("dout").set_net_name(network.strings(), "output_net");
  ObjectQueryOptions exact;
  exact.exact = true;
  const std::vector<std::string> expected_nets{"DATA", "output_net"};
  if (findObjects(interp, db, {"output_net", "DATA", "output_net"}, QueryObjectType::kNet, exact) != expected_nets)
    throw std::runtime_error("canonical exact net queries changed precedence, order or deduplication");
  if (findObjects(interp, db, {"dout", "DATA", "missing", "dout"}, QueryObjectType::kNet, exact) != expected_nets)
    throw std::runtime_error("exact net queries did not merge port aliases and canonical names");
  exact.filter = "full_name == port_net";
  if (!findObjects(interp, db, {"DATA"}, QueryObjectType::kNet, exact).empty())
    throw std::runtime_error("filtered exact net queries fell back to a shadowed port alias");
  auto& cell = db.liberty().get_cell_map()["pad"];
  cell.set_library_name("io");
  auto& port = cell.get_port_map()["PAD"];
  port.set_is_input(true);
  port.set_is_output(true);
  ObjectQueryOptions inout;
  inout.filter = "direction == inout";
  if (findObjects(interp, db, {"*"}, QueryObjectType::kLibPin, inout) != std::vector<std::string>{"io/pad/PAD"})
    throw std::runtime_error("library bidirectional pin was reported as input-only");
  bool rejected = false;
  try {
    findObjects(interp, db, {"["}, QueryObjectType::kPort, true);
  } catch (const std::invalid_argument&) {
    rejected = true;
  }
  if (!rejected)
    throw std::runtime_error("invalid regexp accepted");

  testCatalogCachingAndInvalidation(interp);
}

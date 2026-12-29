// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <thread>

#include "adapters/place/PlaceSession.h"
#include "binary/v3/BinaryV3Archive.h"
#include "connectivity/ConnectivityService.h"
#include "def/DefDesignExporter.h"
#include "def/DefDesignImporter.h"
#include "instance/InstanceService.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "session/ChipSession.h"
#include "verilog/VerilogNetlistExporter.h"

namespace {
using namespace eccdb;

template <class T>
const auto& column(const std::shared_ptr<PlaceTable>& table, const char* name)
{
  return std::get<std::vector<T>>(table->columns.at(name).data);
}

struct ChangeObserver final : DatabaseObserver
{
  void beforeChange(const DatabaseChange&) noexcept override { ++before; }
  void afterChange(const DatabaseChange& change) noexcept override
  {
    ++after;
    domains = change.domains;
  }

  DatabaseChangeDomain domains = DatabaseChangeDomain::kNone;

  unsigned before = 0;
  unsigned after = 0;
};

// Timing tests use a compatible pair of Liberty cells.
struct BufferLibrary
{
  std::filesystem::path path;
  ~BufferLibrary() { std::filesystem::remove_all(path); }
};

void writeBufferLibrary(BufferLibrary& scratch, std::string_view extra_cells = {})
{
  auto pattern = (std::filesystem::temp_directory_path() / "place-timing-test-XXXXXX").string();
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  scratch.path = pattern;
  const auto liberty = scratch.path / "buffers.lib";
  {
    std::ofstream output(liberty);
    ASSERT_TRUE(output);
    output << R"(library (buffers) {
  delay_model : table_lookup;
  time_unit : "1ns";
  capacitive_load_unit (1, pf);
  nom_voltage : 1;
)";
    for (const auto* cell : {"BUF1", "BUF2"}) {
      output << "  cell (" << cell << R"() {
    pin (A) { direction : input; capacitance : 0.02; }
    pin (Y) {
      direction : output;
      function : "A";
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_rise (scalar) { values ("0.1"); }
        cell_fall (scalar) { values ("0.1"); }
        rise_transition (scalar) { values ("0.04"); }
        fall_transition (scalar) { values ("0.04"); }
      }
    }
  }
)";
    }
    output << extra_cells << "}\n";
  }
}

class PlaceSessionTest : public testing::Test
{
 protected:
  void SetUp() override
  {
    db = std::make_shared<ChipSession>();
    db->design().globalStorage().setInfo({.name = "place_fixture", .database_units_per_micron = 1000});
    site = db->library().siteStorage().createSite({.name = "site", .width = 100, .height = 200});
    small = makeMaster("BUF1", 100);
    large = makeMaster("BUF2", 200);
    bad = makeMaster("INCOMPATIBLE", 300, LibraryMasterTermDirection::kInOut);
    auto& floorplan = db->design().floorplanStorage();
    floorplan.setCoreArea({.boundary = {{0, 0}, {12000, 12000}}});
    for (int y = 11800; y >= 0; y -= 200) {
      static_cast<void>(floorplan.createRow({.name = "row_" + std::to_string(y),
                                             .site = site,
                                             .origin = {0, y},
                                             .orientation = y % 400 ? DesignOrientation::kFS : DesignOrientation::kN,
                                             .repeat_count_x = 120,
                                             .step_x = 100}));
    }
    auto instances = InstanceService(db->context());
    driver = instances.create({.name = "driver", .master = small, .origin = {0, 0}, .placement_status = DesignPlacementStatus::kPlaced});
    sink = instances.create({.name = "sink", .master = small, .origin = {400, 0}, .placement_status = DesignPlacementStatus::kPlaced});
    auto connectivity = ConnectivityService(db->context());
    signal = connectivity.createNet({.name = "signal", .use = DesignSignalUse::kSignal});
    const auto& netlist = db->design().netlistStorage();
    connectivity.connect(netlist.findInstanceTerm(driver, "Y"), signal);
    connectivity.connect(netlist.findInstanceTerm(sink, "A"), signal);
    ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(buffers, R"(
  cell (BUF_PG) {
    pin (A) { direction : input; }
    pin (Y) { direction : output; function : "A"; }
  }
)"));
    paths = {(buffers.path / "buffers.lib").string()};
    session = std::make_unique<PlaceSession>(db, PlaceOptions{.liberty_paths = paths});
  }

  LibraryCellMasterId makeMaster(const std::string& name, int32_t width,
                                 LibraryMasterTermDirection output = LibraryMasterTermDirection::kOutput)
  {
    auto& library = db->library();
    const auto id = library.cellMasterStorage().createCellMaster(
        {.name = name, .type = LibraryCellMasterType::kCore, .site = site, .width = static_cast<uint32_t>(width), .height = 200});
    auto& terms = library.masterTermStorage();
    static_cast<void>(terms.createMasterTerm(id, {.name = "A", .direction = LibraryMasterTermDirection::kInput}));
    static_cast<void>(terms.createMasterTerm(id, {.name = "Y", .direction = output}));
    return id;
  }

  BufferLibrary buffers;
  std::vector<std::string> paths;
  std::shared_ptr<ChipSession> db;
  std::unique_ptr<PlaceSession> session;
  LibrarySiteId site;
  LibraryCellMasterId small, large, bad;
  DesignInstanceId driver, sink;
  DesignNetId signal;
};

TEST_F(PlaceSessionTest, PlacementUsesRowsAndPublishesOneRevision)
{
  const auto before = session->physicalTable();
  EXPECT_EQ(before->strings.at("node_names"), (std::vector<std::string>{"driver", "sink"}));
  EXPECT_EQ(column<int32_t>(before, "flat_net2pin_map"), (std::vector<int32_t>{0, 1}));
  const auto revision = db->context().revision();
  const std::array x{100.0, 500.0}, y{11800.0, 200.0};
  EXPECT_EQ(session->applyPlacement(x, y, "row"), 2);
  EXPECT_EQ(db->context().revision(), revision + 1);
  const auto& driver_inst = db->design().netlistStorage().instance(driver);
  const auto& sink_inst = db->design().netlistStorage().instance(sink);
  EXPECT_EQ(driver_inst.origin, (Point{100, 11800}));
  EXPECT_EQ(sink_inst.origin, (Point{500, 200}));
  EXPECT_EQ(driver_inst.orientation, DesignOrientation::kFS);
  EXPECT_EQ(sink_inst.orientation, DesignOrientation::kFS);
  EXPECT_EQ(column<float>(before, "node_x"), (std::vector<float>{0, 400}));
  EXPECT_EQ(column<float>(session->physicalTable(), "node_x"), (std::vector<float>{100, 500}));
}

TEST_F(PlaceSessionTest, GlobalWritebackUsesIntegerDbuAndTheNextRowOrientation)
{
  // Placement is still continuous when the early router requests a snapshot.
  const std::array x{100.75, -2.75}, y{100.75, 11801.75};
  ASSERT_EQ(session->applyPlacement(x, y, "global"), 2);
  const auto& netlist = db->design().netlistStorage();
  EXPECT_EQ(netlist.instance(driver).origin, (Point{100, 100}));
  EXPECT_EQ(netlist.instance(sink).origin, (Point{-2, 11801}));
  EXPECT_EQ(netlist.instance(driver).orientation, DesignOrientation::kFS);
  EXPECT_EQ(netlist.instance(sink).orientation, DesignOrientation::kFS);

  // Truncate before looking up the row. The masked sink keeps its prior orientation.
  const std::array<uint8_t, 2> mask{1, 0};
  ASSERT_EQ(session->applyPlacement(x, std::array{400.9, 0.0}, "global", mask), 1);
  EXPECT_EQ(netlist.instance(driver).origin, (Point{100, 400}));
  EXPECT_EQ(netlist.instance(driver).orientation, DesignOrientation::kN);
  EXPECT_EQ(netlist.instance(sink).orientation, DesignOrientation::kFS);

  ASSERT_EQ(session->applyPlacement(x, y, "row"), 2);
  EXPECT_EQ(netlist.instance(driver).origin, (Point{101, 101}));
  EXPECT_EQ(netlist.instance(driver).orientation, DesignOrientation::kN);
}

TEST_F(PlaceSessionTest, GlobalWritebackKeepsMovableBlocksAndPadsInPlaceOrder)
{
  auto create = [&](const char* name, LibraryCellMasterType type) {
    const auto master = db->library().cellMasterStorage().createCellMaster(
        {.name = name, .type = type, .site = site, .width = 300, .height = 400});
    return InstanceService(db->context()).create({.name = name, .master = master, .orientation = DesignOrientation::kFN,
                                                   .placement_status = DesignPlacementStatus::kUnplaced});
  };
  const auto ram = create("ram", LibraryCellMasterType::kBlock);
  const auto pad = create("pad", LibraryCellMasterType::kPad);
  const auto tail = create("tail", LibraryCellMasterType::kCore);
  const auto before = session->physicalTable();
  const std::array x{100.0, 500.0, 1000.0, 2000.0, 3000.0}, y{0.0, 0.0, 200.0, 200.0, 200.0};
  ASSERT_EQ(session->applyPlacement(x, y, "global"), 5);
  const auto& netlist = db->design().netlistStorage();
  EXPECT_EQ(netlist.instance(ram).orientation, DesignOrientation::kFN);
  EXPECT_EQ(netlist.instance(pad).orientation, DesignOrientation::kFN);
  EXPECT_EQ(session->physicalTable(true)->strings.at("node_names"), before->strings.at("node_names"));

  const std::array next{200.0, 600.0, 1100.0, 2100.0, 3100.0};
  EXPECT_EQ(session->applyPlacement(next, y, "global"), 5);
  EXPECT_EQ(netlist.instance(ram).origin, (Point{1100, 200}));
  EXPECT_EQ(netlist.instance(pad).origin, (Point{2100, 200}));
  EXPECT_EQ(netlist.instance(tail).origin, (Point{3100, 200}));

  EXPECT_EQ(session->applyPlacement(x, y, "macro"), 1);
  EXPECT_EQ(netlist.instance(ram).origin, (Point{1000, 200}));
  EXPECT_EQ(netlist.instance(pad).origin, (Point{2100, 200}));
  EXPECT_EQ(session->applyPlacement(next, y, "row"), 5);
  EXPECT_EQ(netlist.instance(ram).orientation, DesignOrientation::kFN);
  EXPECT_EQ(netlist.instance(pad).orientation, DesignOrientation::kFN);

  // A new placement session sees already placed macros as obstacles.
  EXPECT_EQ(std::get<int32_t>(PlaceSession(db).physicalTable()->scalars.at("num_terminals")), 2);
  InstanceService(db->context()).place(ram, {1200, 200}, DesignOrientation::kN, DesignPlacementStatus::kFixed);
  EXPECT_EQ(std::get<int32_t>(session->physicalTable()->scalars.at("num_terminals")), 1);
}

TEST_F(PlaceSessionTest, GlobalWritebackSkipsStandardCellsWithoutRows)
{
  static_cast<void>(db->design().floorplanStorage().replaceRows({}));
  const std::array x{100.0, 500.0}, y{100.0, 200.0};
  EXPECT_EQ(session->applyPlacement(x, y, "global"), 0);
  EXPECT_EQ(db->design().netlistStorage().instance(driver).origin, (Point{0, 0}));
}

TEST_F(PlaceSessionTest, NodePinOrderDoesNotRenumberPinsAcrossRebuilds)
{
  ConnectivityService connectivity(db->context());
  const auto input = connectivity.createNet({.name = "input", .use = DesignSignalUse::kSignal});
  ASSERT_TRUE(connectivity.createBlockTerm({.name = "unused", .direction = DesignBlockTermDirection::kInput}));
  const auto port = connectivity.createBlockTerm({.name = "in", .direction = DesignBlockTermDirection::kInput});
  connectivity.connect(port, input);
  const auto& netlist = db->design().netlistStorage();
  connectivity.connect(netlist.findInstanceTerm(driver, "A"), input);

  // The master declares A before Y, but the signal net exported Y first.
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .liberty_paths = paths});
  const auto table = carrier.physicalTable();
  const auto native = session->physicalTable();
  EXPECT_EQ(column<int32_t>(native, "flat_node2pin_map"), (std::vector<int32_t>{2, 0, 1, 3}));
  EXPECT_EQ(native->strings.at("pin_names"), table->strings.at("pin_names"));
  for (const auto* name : {"flat_node2pin_start_map", "pin2node_map", "flat_net2pin_map", "pin2net_map"})
    EXPECT_EQ(column<int32_t>(native, name), column<int32_t>(table, name));
  EXPECT_EQ(table->strings.at("pin_names"), (std::vector<std::string>{"driver:Y", "sink:A", "driver:A", "in"}));
  EXPECT_EQ(column<int32_t>(table, "pin2node_map"), (std::vector<int32_t>{0, 1, 0, 3}));
  EXPECT_EQ(column<int32_t>(table, "flat_node2pin_map"), (std::vector<int32_t>{0, 2, 1, 3}));
  EXPECT_EQ(column<int32_t>(table, "flat_node2pin_start_map"), (std::vector<int32_t>{0, 2, 3, 3, 4}));
  EXPECT_EQ(column<int32_t>(table, "flat_net2pin_map"), (std::vector<int32_t>{0, 1, 3, 2}));

  connectivity.disconnect(netlist.findInstanceTerm(sink, "A"));
  const auto rebuilt = carrier.physicalTable();
  EXPECT_EQ(column<int32_t>(session->physicalTable(), "flat_node2pin_map"), (std::vector<int32_t>{1, 0, 2}));
  EXPECT_EQ(column<int32_t>(rebuilt, "flat_node2pin_map"), (std::vector<int32_t>{0, 1, 2}));
  EXPECT_EQ(column<int32_t>(rebuilt, "flat_node2pin_start_map"), (std::vector<int32_t>{0, 2, 2, 2, 3}));
}

TEST_F(PlaceSessionTest, TimingCarrierReordersSignalPinsOnlyAfterSuccessfulSizing)
{
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .liberty_paths = paths});
  const auto& netlist = db->design().netlistStorage();
  const auto pin = netlist.findInstanceTerm(driver, "Y");
  const auto initial = carrier.physicalTable();
  ASSERT_EQ(initial->strings.at("pin_names"), (std::vector<std::string>{"driver:Y", "sink:A"}));
  const std::array nodes{0, 1};
  const std::array<std::string, 2> rejected{"BUF2", "INCOMPATIBLE"};
  EXPECT_THROW(carrier.applySizing(nodes, rejected), std::invalid_argument);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), pin);

  const std::array<int32_t, 1> changed{0};
  const std::array<std::string, 1> masters{"BUF2"};
  EXPECT_EQ(carrier.applySizing(changed, masters), 1);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), pin);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), initial->strings.at("pin_names"));
  EXPECT_EQ(netlist.instanceTerm(pin).net, signal);
  const auto updated = carrier.physicalTable();
  EXPECT_EQ(updated->strings.at("pin_names"), (std::vector<std::string>{"sink:A", "driver:Y"}));
  EXPECT_EQ(column<int32_t>(updated, "flat_net2pin_map"), (std::vector<int32_t>{1, 0}));
  EXPECT_EQ(initial->strings.at("pin_names").front(), "driver:Y");
}

TEST_F(PlaceSessionTest, CarrierSizingPreservesSeparateSpecialNetConnections)
{
  auto connectivity = ConnectivityService(db->context());
  const auto supply = connectivity.createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true);
  const auto& netlist = db->design().netlistStorage();
  const auto pin = netlist.findInstanceTerm(driver, "A");
  connectivity.connect(pin, supply);
  ASSERT_FALSE(netlist.instanceTerm(pin).net);
  ASSERT_EQ(netlist.instanceTerm(pin).special_net, supply);

  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .liberty_paths = paths});
  const std::array<int32_t, 1> nodes{0};
  const std::array<std::string, 1> masters{"BUF2"};
  ASSERT_EQ(carrier.applySizing(nodes, masters), 1);
  EXPECT_EQ(netlist.instanceTerm(pin).special_net, supply);
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), (std::vector<std::string>{"sink:A", "driver:Y"}));
}

TEST_F(PlaceSessionTest, RebuiltCarrierKeepsHighFanoutOrderPrivateAcrossRepeatedSwaps)
{
  const auto& netlist = db->design().netlistStorage();
  InstanceService instances(db->context());
  ConnectivityService connectivity(db->context());
  for (int i = 0; i < 64; ++i) {
    auto leaf = instances.create({.name = "leaf" + std::to_string(i), .master = small});
    connectivity.connect(netlist.findInstanceTerm(leaf, "A"), signal);
  }
  // Two pins of one cell share the same net. Preserve the old terminal order
  // of both pins while leaving the other 65 connections in place.
  connectivity.connect(netlist.findInstanceTerm(sink, "Y"), signal);
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .liberty_paths = paths});
  const auto initial = carrier.physicalTable();
  const auto& names = initial->strings.at("node_names");
  const auto find_node = [&](const auto& name) { return static_cast<int32_t>(std::ranges::find(names, name) - names.begin()); };
  const std::array nodes{find_node("sink"), find_node("leaf0")};
  const std::array<std::string, 2> changed{"BUF2", "BUF2"};
  ASSERT_EQ(carrier.applySizing(nodes, changed), nodes.size());
  auto expected = initial->strings.at("pin_names");
  for (const auto* name : {"sink:A", "sink:Y", "leaf0:A"}) {
    ASSERT_EQ(std::erase(expected, name), 1u);
    expected.emplace_back(name);
  }
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), expected);
  const std::array<int32_t, 1> undo_node{nodes.front()};
  const std::array<std::string, 1> undo_master{"BUF1"};
  ASSERT_EQ(carrier.applySizing(undo_node, undo_master), 1);
  std::rotate(expected.end() - 3, expected.end() - 1, expected.end());
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), expected);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), initial->strings.at("pin_names"));
  EXPECT_EQ(netlist.instanceTerms(signal).size(), 67u);
}

TEST_F(PlaceSessionTest, TimingCarrierKeepsConnectionOrderWhenSplittingHighFanoutNets)
{
  const auto& netlist = db->design().netlistStorage();
  InstanceService instances(db->context());
  ConnectivityService connectivity(db->context());
  PlaceBufferAction parent{.action_id = "parent",
                           .source_net = "signal",
                           .instance_name = "parent",
                           .net_name = "branch",
                           .master = "BUF1",
                           .input_pin = "A",
                           .output_pin = "Y"};
  for (int i = 0; i < 70; ++i) {
    const auto name = "leaf" + std::to_string(i);
    const auto leaf = instances.create({.name = name, .master = small});
    connectivity.connect(netlist.findInstanceTerm(leaf, "A"), signal);
    if (i < 35)
      parent.sink_pins.push_back(name + ":A");
  }
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .liberty_paths = paths});
  const std::array<int32_t, 1> nodes{1};
  const std::array<std::string, 1> masters{"BUF2"};
  ASSERT_EQ(carrier.applySizing(nodes, masters), 1);
  auto child = parent;
  child.parent_action_id = "parent";
  child.action_id = "child";
  child.instance_name = "child";
  child.net_name = "subbranch";
  child.sink_pins = {"leaf0:A"};
  auto sibling = parent;
  sibling.action_id = "sibling";
  sibling.instance_name = "sibling";
  sibling.net_name = "other";
  sibling.sink_pins = {"leaf35:A"};
  const auto original = carrier.physicalTable();
  const auto native = session->physicalTable();
  const std::array actions{child, parent, sibling};
  ASSERT_EQ(carrier.applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), 3);

  std::vector<std::string> expected{"driver:Y"};
  for (int i = 36; i < 70; ++i)
    expected.push_back("leaf" + std::to_string(i) + ":A");
  expected.insert(expected.end(), {"sink:A", "parent:A", "sibling:A", "parent:Y"});
  for (int i = 1; i < 35; ++i)
    expected.push_back("leaf" + std::to_string(i) + ":A");
  expected.insert(expected.end(), {"child:A", "child:Y", "leaf0:A", "sibling:Y", "leaf35:A"});
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), expected);

  const std::array<std::string, 3> names{"parent", "sibling", "child"};
  ASSERT_EQ(carrier.removeBufferActions(names), names.size());
  EXPECT_EQ(carrier.physicalTable()->strings, original->strings);
  EXPECT_EQ(session->physicalTable()->strings, native->strings);
}

TEST_F(PlaceSessionTest, BufferRemovalKeepsPostSplitSizingPrivateUntilGlobalWriteback)
{
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .publish_pin_order = true, .liberty_paths = paths});
  const std::array actions{PlaceBufferAction{.action_id = "b0",
                                              .source_net = "signal",
                                              .instance_name = "b0",
                                              .net_name = "branch",
                                              .master = "BUF1",
                                              .input_pin = "A",
                                              .output_pin = "Y",
                                              .sink_pins = {"sink:A"}}};
  ASSERT_EQ(carrier.applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), 1u);
  ASSERT_EQ(carrier.applySizing(std::array{0}, std::array<std::string, 1>{"BUF2"}), 1u);
  ASSERT_EQ(carrier.removeBufferActions(std::array<std::string, 1>{"b0"}), 1u);
  const std::vector<std::string> sized{"sink:A", "driver:Y"};
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), sized);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), (std::vector<std::string>{"driver:Y", "sink:A"}));
  ASSERT_EQ(carrier.applyPlacement(std::array{0.0, 400.0}, std::array{0.0, 0.0}, "global"), 2u);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), sized);
}

TEST_F(PlaceSessionTest, InvalidSizingPreservesMasterConnectivityAndRevision)
{
  const auto revision = db->context().revision();
  const auto& netlist = db->design().netlistStorage();
  const auto pin = netlist.findInstanceTerm(driver, "Y");
  const std::array nodes{0, 1};
  const std::array<std::string, 2> rejected{"BUF2", "INCOMPATIBLE"};
  EXPECT_THROW(session->applySizing(nodes, rejected), std::invalid_argument);
  EXPECT_EQ(db->context().revision(), revision);
  EXPECT_EQ(netlist.instance(driver).master, small);
  EXPECT_EQ(netlist.findInstanceTerm(driver, "Y"), pin);
  EXPECT_EQ(netlist.instanceTerm(pin).net, signal);
  const std::array<std::string, 2> valid{"BUF2", "BUF2"};
  EXPECT_EQ(session->applySizing(nodes, valid), 2);
  EXPECT_EQ(db->context().revision(), revision + 1);
  EXPECT_EQ(netlist.instance(driver).master, large);
  EXPECT_EQ(netlist.findInstanceTerm(driver, "Y"), pin);
  EXPECT_EQ(netlist.instanceTerm(pin).net, signal);
}

TEST_F(PlaceSessionTest, BufferQualificationIsReadOnlyAndRequiresEveryMatchingLibertyCell)
{
  const auto before = db->context().revision();
  PlaceBufferAction action{.action_id = "add", .source_net = "signal", .instance_name = "newbuf",
                           .net_name = "newnet", .master = "BUF1", .sink_pins = {"sink:A"}, .driver_pin = "driver/Y"};
  PlaceSession unqualified(db);
  EXPECT_THROW(unqualified.validateBufferInsert(action, "other"), std::invalid_argument);
  BufferLibrary conflict;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(conflict));
  const auto file = conflict.path / "buffers.lib";
  std::ofstream(file) << R"(library (slow) {
    cell (BUF1) {
      pin (A) { direction : input; }
      pin (Y) { direction : output; function : "!A"; }
    }
  })";
  PlaceSession corners(db, {.liberty_paths = {paths.front(), file.string()}});
  EXPECT_THROW(corners.validateBufferInsert(action, "other"), std::invalid_argument);
  EXPECT_NO_THROW(session->validateBufferInsert(action, "other"));
  const auto& terms = db->library().masterTermStorage();
  EXPECT_EQ(terms.masterTerm(terms.findMasterTerm(small, "A")).use, LibraryMasterTermUse::kNone);
  action.input_pin = "Y";
  action.output_pin = "A";
  const std::array actions{action};
  EXPECT_THROW(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), std::invalid_argument);
  EXPECT_EQ(before, db->context().revision());
}

TEST_F(PlaceSessionTest, TimingTablesRecordCompletenessBeforePadding)
{
  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch, R"(
  lu_table_template (grid) {
    variable_1 : input_net_transition;
    variable_2 : total_output_net_capacitance;
    index_1 ("0.01, 0.02");
    index_2 ("0.1, 0.2");
  }
  cell (EXTRA) {
    pin (A) { direction : input; }
    pin (Y) {
      direction : output;
      function : "A";
      timing () {
        related_pin : "A";
        timing_sense : positive_unate;
        timing_type : combinational;
        cell_fall (grid) { index_1 ("0.01, 0.02"); index_2 ("0.1, 0.2"); values ("0, 0", "0, 0"); }
      }
    }
  }
)"));
  PlaceSession place(db, {.timing_model_only = true,
                          .liberty_paths = {(scratch.path / "buffers.lib").string()},
                          .work_dir = scratch.path.string()});
  const auto timing = place.refreshTiming("full_rebuild");
  const auto& names = timing->strings.at("flat_libcell_names");
  const auto cell = std::ranges::find(names, "EXTRA");
  ASSERT_NE(cell, names.end());
  const auto arc = column<int32_t>(timing, "cell_id_2_arc_id_start").at(cell - names.begin());
  const auto& fall = column<uint8_t>(timing, "f_delay_flat_luts_complete_2d");
  EXPECT_EQ(std::ranges::count(fall, 1), 1);
  EXPECT_EQ(fall.at(arc), 1);
  EXPECT_EQ(column<uint8_t>(timing, "r_delay_flat_luts_complete_2d").at(arc), 0);
  EXPECT_EQ(column<uint8_t>(timing, "f_trans_flat_luts_complete_2d").at(arc), 0);
  EXPECT_EQ(column<uint8_t>(timing, "r_trans_flat_luts_complete_2d").at(arc), 0);
  EXPECT_DOUBLE_EQ(column<double>(timing, "f_delay_flat_luts_cap_table").at(2 * arc), 0.1);
  EXPECT_DOUBLE_EQ(column<double>(timing, "f_delay_flat_luts_trans_table").at(2 * arc), 10.0);
  EXPECT_DOUBLE_EQ(column<double>(timing, "f_delay_flat_luts_values").at(4 * arc), 0.0);
}

TEST_F(PlaceSessionTest, TimingSnapshotReportsPropagatedClocks)
{
  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch, ""));
  const auto sdc = scratch.path / "clock.sdc";
  ConnectivityService connectivity(db->context());
  const auto net = connectivity.createNet({.name = "clk", .use = DesignSignalUse::kClock});
  const auto clk = connectivity.createBlockTerm({.name = "clk", .direction = DesignBlockTermDirection::kInput});
  connectivity.connect(clk, net);
  connectivity.connect(db->design().netlistStorage().findInstanceTerm(driver, "A"), net);
  const std::string master = "create_clock -name master -period 10 [get_ports clk]\n";
  const auto run = [&](const std::string& commands, bool propagated, bool eligible) {
    SCOPED_TRACE(commands);
    std::ofstream(sdc) << commands << "\n";
    for (const bool ideal_only : {false, true}) {
      PlaceSession place(db, {.ideal_clock_model_only = ideal_only,
                              .liberty_paths = {(scratch.path / "buffers.lib").string()},
                              .sdc_path = sdc.string(),
                              .work_dir = scratch.path.string()});
      const auto timing = place.refreshTiming("full_rebuild");
      EXPECT_EQ(std::get<int32_t>(timing->scalars.at("has_propagated_clock")), propagated);
      EXPECT_EQ(std::get<std::string>(timing->scalars.at("timing_preparation_mode")),
                ideal_only && eligible ? "model_only" : "complete");
    }
  };
  run("", false, false);
  run(master, false, true);
  run(master + "set_propagated_clock [get_clocks master]", true, false);
  run(master + "set_propagated_clock [get_ports clk]", true, false);
  run(master + "set_clock_latency -source 0.5 [get_clocks master]", false, false);
  run(master + "set_clock_latency 1.25 [get_ports clk]", false, false);
  run(master + "create_generated_clock -name div -source [get_ports clk] -divide_by 2 [get_pins driver/Y]", false, false);
  run(master + "create_clock -name other -period 8\nset_propagated_clock [get_clocks master]", true, false);
}

TEST_F(PlaceSessionTest, EndpointLoadsUseSdcPortsWithoutDoubleCountingLibertyPins)
{
  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch, "cell (LOAD) { pin (A) { direction : input; capacitance : 0.05; } }\n"));
  const auto sdc = scratch.path / "loads.sdc";
  {
    std::ofstream output(sdc);
    ASSERT_TRUE(output);
    output << "set_load -max -rise 0.15 [get_ports OUT]\n"
              "set_load -max -fall 0.2 [get_ports OUT]\n"
              "set_load -min 0.1 [get_ports OUT]\n"
              "set_load -max 0.25 [get_ports BIDIR]\n"
              "set_load -min 0.05 [get_ports BIDIR]\n"
              "set_load -max 0.9 [get_ports MISSING]\n";
  }

  ConnectivityService connectivity(db->context());
  for (const auto* name : {"OUT", "UNLOADED"}) {
    const auto port = connectivity.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput});
    connectivity.connect(port, signal);
  }
  const auto bidir = connectivity.createBlockTerm({.name = "BIDIR", .direction = DesignBlockTermDirection::kInOut});
  connectivity.connect(bidir, signal);
  // An unconnected port is present in STA but absent from the placement pin table.
  ASSERT_TRUE(connectivity.createBlockTerm({.name = "MISSING", .direction = DesignBlockTermDirection::kOutput}));
  auto& library = db->library();
  const auto master = library.cellMasterStorage().createCellMaster(
      {.name = "LOAD", .type = LibraryCellMasterType::kCore, .site = site, .width = 100, .height = 200});
  ASSERT_TRUE(library.masterTermStorage().createMasterTerm(master, {.name = "A", .direction = LibraryMasterTermDirection::kInput}));
  const auto load = InstanceService(db->context()).create(
      {.name = "load", .master = master, .origin = {800, 0}, .placement_status = DesignPlacementStatus::kPlaced});
  connectivity.connect(db->design().netlistStorage().findInstanceTerm(load, "A"), signal);

  PlaceSession place(db, {.timing_model_only = true,
                          .liberty_paths = {(scratch.path / "buffers.lib").string()},
                          .sdc_path = sdc.string(),
                          .work_dir = scratch.path.string()});
  const auto physical = place.physicalTable();
  const auto timing = place.refreshTiming("full_rebuild");
  const auto& endpoints = column<int32_t>(timing, "end_points");
  const auto& loads = column<double>(timing, "outcaps");
  const auto& max_rise = column<double>(timing, "out_rcaps");
  const auto& max_fall = column<double>(timing, "out_fcaps");
  const auto& min_rise = column<double>(timing, "min_outcaps_rise");
  const auto& min_fall = column<double>(timing, "min_outcaps_fall");
  ASSERT_EQ(loads.size(), endpoints.size());
  ASSERT_EQ(max_rise.size(), endpoints.size());
  ASSERT_EQ(max_fall.size(), endpoints.size());
  ASSERT_EQ(min_rise.size(), endpoints.size());
  ASSERT_EQ(min_fall.size(), endpoints.size());
  using EndpointLoads = std::map<std::string, std::array<double, 5>>;
  EndpointLoads by_name;
  for (std::size_t i = 0; i < endpoints.size(); ++i) {
    const auto& name = physical->strings.at("pin_names").at(endpoints[i]);
    const std::array caps{loads[i], max_rise[i], max_fall[i], min_rise[i], min_fall[i]};
    ASSERT_TRUE(by_name.emplace(name, caps).second);
  }
  const EndpointLoads expected{{"OUT", {0.2, 0.15, 0.2, 0.1, 0.1}},
                               {"BIDIR", {0.25, 0.25, 0.25, 0.05, 0.05}},
                               {"UNLOADED", {}},
                               {"load:A", {}}};
  ASSERT_EQ(by_name.size(), expected.size());
  for (const auto& [name, caps] : expected) {
    SCOPED_TRACE(name);
    ASSERT_TRUE(by_name.contains(name));
    for (std::size_t i = 0; i < caps.size(); ++i)
      EXPECT_DOUBLE_EQ(by_name.at(name)[i], caps[i]);
  }
  const auto& cells = timing->strings.at("flat_libcell_names");
  const auto cell = std::ranges::find(cells, "LOAD");
  ASSERT_NE(cell, cells.end());
  const auto index = column<int32_t>(timing, "cell_id_2_libpin_id_start").at(cell - cells.begin());
  EXPECT_DOUBLE_EQ(column<double>(timing, "flat_lib_pin_cap").at(index), 0.05);
}

TEST_F(PlaceSessionTest, SignalRcUsesRoutingFloorAndSupportsLayerOverride)
{
  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch));
  auto& tech = db->technology();
  static_cast<void>(tech.createRoutingLayer({.name = "M1"}, {.width = 100, .resistance = 0.2, .capacitance = 0.01}));
  static_cast<void>(tech.createRoutingLayer({.name = "M2"}, {.width = 200, .resistance = 0.3, .edge_capacitance = 0.002}));
  static_cast<void>(tech.createRoutingLayer({.name = "M3"}, {.width = 400, .resistance = 0.4, .capacitance = 0.02}));
  const auto check = [&](const std::string& layer, double resistance, double capacitance) {
    PlaceSession place(db, {.timing_model_only = true,
                            .liberty_paths = {(scratch.path / "buffers.lib").string()},
                            .work_dir = scratch.path.string(),
                            .signal_rc_layer = layer});
    const auto timing = place.refreshTiming("full_rebuild");
    EXPECT_DOUBLE_EQ(std::get<double>(timing->scalars.at("r_unit")), resistance);
    EXPECT_DOUBLE_EQ(std::get<double>(timing->scalars.at("c_unit")), capacitance);
  };
  check("", 1.5, 0.004);
  check("M3", 1.0, 0.008);
  check("M1", 2.0, 0.001);
}

TEST_F(PlaceSessionTest, SizingPreservesOrientedPhysicalOffsetsAndLocalLibertyBounds)
{
  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch));
  const auto layer = db->technology().createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const TechLayerId m1{layer.entity()};
  auto& terms = db->library().masterTermStorage();
  auto& ports = db->library().masterPortStorage();
  const auto a = terms.findMasterTerm(small, "A");
  const auto y = terms.findMasterTerm(large, "Y");
  ASSERT_TRUE(ports.createMasterPort(a, {.layer_clauses = {{.layer = m1, .geometry = {.rects = {{2, 5, 4, 10}, {12, 18, 20, 25}}}}}}));
  const Polygon shape{{{0, 0}, {10, 0}, {10, 4}, {4, 4}, {4, 12}, {0, 12}}};
  ASSERT_TRUE(ports.createMasterPort(y, {.layer_clauses = {{.layer = m1, .geometry = {.polygons = {shape}}}}}));
  PlaceSession place(
      db, {.timing_model_only = true, .liberty_paths = {(scratch.path / "buffers.lib").string()}, .work_dir = scratch.path.string()});
  const std::array x{100.0, 500.0}, row{200.0, 200.0};
  ASSERT_EQ(place.applyPlacement(x, row, "row"), 2);
  ASSERT_NO_THROW(place.refreshTiming("full_rebuild"));
  ASSERT_EQ(place.applySizing(std::array{0}, std::array<std::string, 1>{"BUF2"}), 1);
  const auto physical = place.physicalTable();
  ASSERT_EQ(physical->strings.at("pin_names"), (std::vector<std::string>{"driver:Y", "sink:A"}));
  // FS mirrors the local anchors (4,4) and (9,14) in a 200 DBU row.
  EXPECT_EQ(column<float>(physical, "pin_offset_x"), (std::vector<float>{4, 9}));
  EXPECT_EQ(column<float>(physical, "pin_offset_y"), (std::vector<float>{196, 186}));
  const auto timing = place.refreshTiming("incremental_sizing");
  EXPECT_EQ(std::get<std::string>(timing->scalars.at("timing_refresh_mode")), "incremental_sizing");
  // Unlike placed pin offsets, the library table carries local bounding-box centers.
  const auto& cells = timing->strings.at("flat_libcell_names");
  const auto cell = std::ranges::find(cells, "BUF2");
  ASSERT_NE(cell, cells.end());
  const auto& starts = column<int32_t>(timing, "cell_id_2_libpin_id_start");
  const auto& pins = timing->strings.at("flat_lib_pin_names");
  const auto index = cell - cells.begin();
  const auto end = pins.begin() + starts.at(index + 1);
  const auto pin = std::find(pins.begin() + starts.at(index), end, "Y");
  ASSERT_NE(pin, end);
  EXPECT_EQ(column<float>(timing, "flat_lib_pin_offset_x").at(pin - pins.begin()), 5);
  EXPECT_EQ(column<float>(timing, "flat_lib_pin_offset_y").at(pin - pins.begin()), 6);
}

TEST_F(PlaceSessionTest, ExplicitIoNodeUsesPortOrigin)
{
  const auto layer = db->technology().createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const DesignBlockPin port{.flags = DesignBlockPinFlag::kExplicit | DesignBlockPinFlag::kHasPlacement,
                            .placement_status = DesignPlacementStatus::kFixed,
                            .origin = {100, 200},
                            .orientation = DesignOrientation::kW,
                            .rectangles = {{.layer = TechLayerId{layer.entity()}, .rectangle = {2, 4, 6, 8}}}};
  ASSERT_TRUE(db->design().netlistStorage().createBlockTerm({.name = "io", .direction = DesignBlockTermDirection::kInput}, {port}));
  const auto physical = session->physicalTable();
  const auto& names = physical->strings.at("node_names");
  const auto node = std::ranges::find(names, "io");
  ASSERT_NE(node, names.end());
  EXPECT_EQ(column<float>(physical, "node_x").at(node - names.begin()), 100);
  EXPECT_EQ(column<float>(physical, "node_y").at(node - names.begin()), 200);
}

TEST_F(PlaceSessionTest, SizingAndBufferCommitsPublishBeforeConcurrentReads)
{
  struct PublicationObserver final : DatabaseObserver
  {
    explicit PublicationObserver(DatabaseContext& context) : context(context) {}

    void afterChange(const DatabaseChange&) noexcept override
    {
      ++publications;
      EXPECT_THROW(static_cast<void>(context.freezeReads()), std::logic_error);
      startReader();
      reader_started.wait(false);
    }

    void startReader()
    {
      publishing.store(true);
      publishing.notify_one();
    }

    DatabaseContext& context;
    std::atomic<bool> publishing{false};
    std::atomic<bool> reader_started{false};
    unsigned publications = 0;
  };

  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch));
  const auto liberty = scratch.path / "buffers.lib";
  auto& context = db->context();
  PublicationObserver observer{context};
  context.addObserver(observer);
  PlaceSession peer(db, {.timing_model_only = true, .liberty_paths = {liberty.string()}, .work_dir = scratch.path.string()});
  const auto check_commit = [&](const auto& mutate, const std::vector<float>& widths, std::size_t net_count, std::string_view sink_net) {
    const auto before_timing = peer.refreshTiming("incremental_sizing");
    const auto revision = context.revision();
    const auto publications = observer.publications;
    observer.publishing.store(false);
    observer.reader_started.store(false);
    std::jthread reader([&] {
      observer.publishing.wait(false);
      observer.reader_started.store(true);
      observer.reader_started.notify_one();
      std::shared_ptr<PlaceTable> committed_timing;
      for (int attempt = 0; attempt < 3; ++attempt) {
        const auto read = context.freezeReads();
        EXPECT_EQ(context.revision(), revision + 1);
        const auto physical = peer.physicalTable();
        EXPECT_EQ(column<float>(physical, "node_size_x"), widths);
        const auto& pins = physical->strings.at("pin_names");
        const auto pin = std::ranges::find(pins, "sink:A");
        ASSERT_NE(pin, pins.end());
        const auto& nets = physical->strings.at("net_names");
        EXPECT_EQ(nets.size(), net_count);
        EXPECT_EQ(nets.at(column<int32_t>(physical, "pin2net_map").at(pin - pins.begin())), sink_net);

        std::shared_ptr<PlaceTable> timing;
        ASSERT_NO_THROW(timing = peer.refreshTiming("incremental_sizing"));
        EXPECT_NE(timing, before_timing);
        EXPECT_EQ(column<int32_t>(timing, "pin_to_node_id"), column<int32_t>(physical, "pin2node_map"));
        EXPECT_EQ(column<int32_t>(timing, "net2driver_pin_map").size(), net_count);
        if (!committed_timing)
          committed_timing = timing;
        EXPECT_EQ(timing, committed_timing);
      }
    });
    EXPECT_NO_THROW(EXPECT_EQ(mutate(), 1u));
    observer.startReader();
    reader.join();
    EXPECT_EQ(observer.publications, publications + 1);
  };

  const std::array nodes{0};
  const std::array<std::string, 1> masters{"BUF2"};
  check_commit([&] { return session->applySizing(nodes, masters); }, {200, 100}, 1, "signal");

  const std::array actions{PlaceBufferAction{.action_id = "buffer",
                                             .source_net = "signal",
                                             .instance_name = "inserted",
                                             .net_name = "branch",
                                             .master = "BUF1",
                                             .input_pin = "A",
                                             .output_pin = "Y",
                                             .sink_pins = {"sink:A"},
                                             .position = {200, 0}}};
  check_commit([&] { return session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)); }, {200, 100, 100}, 2,
               "branch");
  const std::array<std::string, 1> names{"inserted"};
  check_commit([&] { return session->removeBufferActions(names); }, {200, 100}, 1, "signal");
  context.removeObserver(observer);
}

TEST_F(PlaceSessionTest, SizingRollsBackAnAppliedSwapWithoutPublishing)
{
  const auto malformed = makeMaster("MALFORMED", 300);
  auto& terms = db->library().libraryRegistry().registry().get<LibraryCellMaster>(malformed.entity()).terms;
  // Names and directions pass batch validation; storage rejects the inconsistent ordinals.
  std::ranges::reverse(terms);
  const auto& netlist = db->design().netlistStorage();
  const auto pin = netlist.findInstanceTerm(driver, "Y");
  auto& context = db->context();
  const auto revision = context.revision();
  const auto epoch = db->design().designRegistry().geometryEpoch();
  ChangeObserver observer;
  context.addObserver(observer);
  const std::array nodes{0, 1};
  const std::array<std::string, 2> masters{"BUF2", "MALFORMED"};
  EXPECT_THROW(session->applySizing(nodes, masters), std::invalid_argument);
  EXPECT_GT(db->design().designRegistry().geometryEpoch(), epoch);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 0u);
  EXPECT_EQ(netlist.instance(driver).master, small);
  EXPECT_EQ(netlist.instance(sink).master, small);
  EXPECT_EQ(netlist.findInstanceTerm(driver, "Y"), pin);
  EXPECT_EQ(netlist.instanceTerm(pin).net, signal);
  context.removeObserver(observer);
}

TEST_F(PlaceSessionTest, BufferRemovalRejectsStaleConstraintsBeforeRemovingChildren)
{
  auto& context = db->context();
  const auto& netlist = db->design().netlistStorage();
  ConnectivityService connectivity(context);
  const auto input = connectivity.createNet({.name = "in"});
  const auto output = connectivity.createNet({.name = "out"});
  connectivity.connect(netlist.findInstanceTerm(driver, "A"), input);
  connectivity.connect(netlist.findInstanceTerm(sink, "Y"), output);
  auto& constraints = db->design().constraintStorage();
  const auto group = constraints.createGroup({.name = "other", .instances = {sink}});
  const auto blockage = constraints.createBlockage(
      {.flags = DesignBlockageFlag::kHasComponent, .component = sink, .geometry = {.rects = {{10, 20, 30, 40}}}});
  auto& registry = db->design().designRegistry().registry();
  auto& refs = registry.get_or_emplace<DesignInstanceConstraintReferences>(driver.entity()).values;
  const auto before = session->physicalTable();
  const auto revision = context.revision();
  const auto epoch = db->design().designRegistry().instancesEpoch();
  ChangeObserver observer;
  context.addObserver(observer);
  const std::array<std::string, 2> names{"driver", "sink"};
  for (const auto stale : {signal.entity(), group.entity(), blockage.entity()}) {
    refs = {stale};
    EXPECT_THROW(session->removeBufferActions(names), std::logic_error);
    EXPECT_EQ(db->design().designRegistry().instancesEpoch(), epoch);
    EXPECT_EQ(netlist.findInstance("sink"), sink);
    EXPECT_EQ(netlist.findInstance("driver"), driver);
    EXPECT_EQ(netlist.findRegularNet("out"), output);
    EXPECT_EQ(netlist.findRegularNet("signal"), signal);
    EXPECT_EQ(session->physicalTable(), before);
  }
  refs.clear();
  registry.emplace<DesignSpecialNetWildcard>(signal.entity());
  EXPECT_THROW(session->removeBufferActions(names), std::logic_error);
  registry.remove<DesignSpecialNetWildcard>(signal.entity());
  auto& pins = registry.get<DesignInstanceTerms>(driver.entity()).values;
  pins.push_back({});
  EXPECT_THROW(session->removeBufferActions(names), std::logic_error);
  pins.pop_back();
  EXPECT_EQ(db->design().designRegistry().instancesEpoch(), epoch);
  EXPECT_EQ(session->physicalTable(), before);
  context.removeObserver(observer);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 0u);
}

TEST_F(PlaceSessionTest, BufferRemovalRollsBackDeletedChildAndPartiallyRemovedParent)
{
  auto& context = db->context();
  auto& design = db->design();
  design.globalStorage().setDieArea({.boundary = {{0, 0}, {12000, 12000}}});
  const auto& netlist = design.netlistStorage();
  ConnectivityService connectivity(context);
  session = std::make_unique<PlaceSession>(db, PlaceOptions{.publish_pin_order = true, .liberty_paths = paths});
  const auto cell = makeMaster("BUF_PG", 150);
  const auto pg = db->library().masterTermStorage().createMasterTerm(
      cell, {.name = "VDD", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
  const auto out1 = connectivity.createBlockTerm({.name = "OUT1", .direction = DesignBlockTermDirection::kOutput});
  const auto out2 = connectivity.createBlockTerm({.name = "OUT2", .direction = DesignBlockTermDirection::kOutput});
  connectivity.connect(out1, signal);
  connectivity.connect(out2, signal);
  const PlaceBufferAction first{.action_id = "first",
                                .source_net = "signal",
                                .instance_name = "parent",
                                .net_name = "branch",
                                .master = "BUF_PG",
                                .input_pin = "A",
                                .output_pin = "Y",
                                .sink_pins = {"OUT2", "sink:A", "OUT1"},
                                .position = {100, 0}};
  auto second = first;
  second.action_id = "second";
  second.parent_action_id = "first";
  second.instance_name = "child";
  second.net_name = "leaf";
  second.position = {250, 200};
  const std::array actions{first, second};
  ASSERT_EQ(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), 2u);
  const auto parent = netlist.findInstance("parent");
  const auto child = netlist.findInstance("child");
  const auto branch = netlist.findRegularNet("branch");
  const auto leaf = netlist.findRegularNet("leaf");
  auto value = netlist.instance(child);
  value.orientation = DesignOrientation::kFS;
  value.flags |= DesignInstanceFlag::kHasRegionBounds | DesignInstanceFlag::kHasWeight;
  value.region_bounds = {{100, 0, 600, 600}};
  value.weight = 7;
  InstanceService(context).update(child, value);
  connectivity.setNetOptions(leaf, {.flags = DesignNetOptionsFlag::kHasOriginal, .original = "original"});
  connectivity.setNetAliases(leaf, {.names = {"alt", "alt2"}});
  const auto power = connectivity.createNet({.name = "power", .use = DesignSignalUse::kPower});
  const auto special = connectivity.createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true);
  for (const auto id : {child, parent}) {
    const auto pin = netlist.findInstanceTerm(id, pg);
    connectivity.connect(pin, power);
    connectivity.connect(pin, special);
  }
  design.netlistStorage().addSpecialNetWildcard(special, "VDD");
  const auto child_input = netlist.findInstanceTerm(child, "A");
  const auto child_output = netlist.findInstanceTerm(child, "Y");
  const auto sink_input = netlist.findInstanceTerm(sink, "A");
  connectivity.replaceNetConnections(leaf, std::array{sink_input, child_output}, std::array{out2, out1});

  const auto layer = db->technology().createRoutingLayer(TechLayerInfo{.name = "M1"}, TechRoutingLayer{.width = 1});
  const auto port = db->library().masterPortStorage().createMasterPort(netlist.instanceTerm(child_input).master_term);
  auto& access = design.pinAccessStorage();
  access.setMasterPortCandidateGroup(port, 3, {{.point = {10, 20}, .layer = layer}});
  access.setInstancePinAccessGroup(child, 3);
  access.setPreferredInstancePinAccess(child_input, {{.master_port = port, .group_index = 3}});
  const std::vector<DesignRouteGuide> guides{{.box = {0, 0, 100, 100}, .layer = layer}};
  const std::vector<DesignTrackAssignmentShape> tracks{{.layer = layer, .box = {0, 50, 100, 50}}};
  design.guideStorage().replaceGuideStage(leaf, guides, tracks);

  auto& constraints = design.constraintStorage();
  const std::vector members{parent, child};
  const auto group = constraints.createGroup({.name = "buffers", .instances = members});
  const auto blockage = constraints.createBlockage(
      {.flags = DesignBlockageFlag::kHasComponent, .component = child, .geometry = {.rects = {{10, 20, 30, 40}}}});
  const auto other = constraints.createBlockage(
      {.flags = DesignBlockageFlag::kHasComponent, .component = parent, .geometry = {.rects = {{50, 60, 70, 80}}}});
  const auto verilog = [&] {
    std::ostringstream text;
    VerilogNetlistExporter::write(text, design, db->library(), {.include_pg_nets = true});
    return text.str();
  };
  const auto expected_def = DefDesignExporter(design).exportText();
  const auto expected_verilog = verilog();
  const auto before = session->physicalTable();
  const auto revision = context.revision();
  ChangeObserver observer;
  context.addObserver(observer);

  // EnTT fires this after replacing the group but before rebuilding its
  // reverse links. Fail once during the second destroy, then allow undo.
  struct Fault
  {
    DesignInstanceId child;
    DesignNetId leaf;
    unsigned updates = 0;
    void inject(DesignRegistry::registry_type& registry, DesignEntity entity)
    {
      if (++updates == 2) {
        EXPECT_FALSE(registry.valid(child.entity()));
        EXPECT_FALSE(registry.valid(leaf.entity()));
        EXPECT_TRUE(registry.get<DesignGroup>(entity).instances.empty());
        throw std::runtime_error("injected parent failure");
      }
    }
  } fault{child, leaf};
  const std::array<std::string, 2> names{"parent", "child"};
  {
    entt::scoped_connection hook = design.designRegistry().registry().on_update<DesignGroup>().connect<&Fault::inject>(fault);
    EXPECT_THROW(session->removeBufferActions(names), std::runtime_error);
  }
  context.removeObserver(observer);
  ASSERT_GE(fault.updates, 2u);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 0u);
  EXPECT_EQ(session->physicalTable(), before);
  ASSERT_EQ(netlist.findInstance("parent"), parent);
  ASSERT_EQ(netlist.findInstance("child"), child);
  ASSERT_EQ(netlist.findRegularNet("branch"), branch);
  ASSERT_EQ(netlist.findRegularNet("leaf"), leaf);
  for (const auto id : members) {
    const auto& restored = netlist.instance(id);
    EXPECT_EQ(restored.master, cell);
    EXPECT_EQ(restored.origin, id == parent ? first.position : second.position);
    EXPECT_EQ(restored.orientation, id == parent ? DesignOrientation::kN : DesignOrientation::kFS);
    EXPECT_EQ(restored.placement_status, DesignPlacementStatus::kPlaced);
    const auto& supply = netlist.instanceTerm(netlist.findInstanceTerm(id, pg));
    EXPECT_EQ(supply.net, power);
    EXPECT_EQ(supply.special_net, special);
  }
  EXPECT_EQ(netlist.instance(child).region_bounds, value.region_bounds);
  EXPECT_EQ(netlist.instanceTerm(child_input).net, branch);
  EXPECT_EQ(netlist.instanceTerm(child_output).net, leaf);
  EXPECT_EQ(netlist.instanceTerm(sink_input).net, leaf);
  EXPECT_TRUE(std::ranges::equal(netlist.instanceTerms(signal),
                                 std::array{netlist.findInstanceTerm(driver, "Y"), netlist.findInstanceTerm(parent, "A")}));
  EXPECT_TRUE(std::ranges::equal(netlist.instanceTerms(branch), std::array{netlist.findInstanceTerm(parent, "Y"), child_input}));
  EXPECT_TRUE(std::ranges::equal(netlist.instanceTerms(leaf), std::array{sink_input, child_output}));
  EXPECT_TRUE(std::ranges::equal(netlist.blockTerms(leaf), std::array{out2, out1}));
  for (const auto net : {power, special})
    EXPECT_TRUE(std::ranges::equal(netlist.instanceTerms(net),
                                   std::array{netlist.findInstanceTerm(child, pg), netlist.findInstanceTerm(parent, pg)}));
  EXPECT_NE(netlist.specialNetWildcard(special), nullptr);
  ASSERT_NE(netlist.netOptions(leaf), nullptr);
  EXPECT_EQ(netlist.netOptions(leaf)->original, "original");
  ASSERT_NE(netlist.netAliases(leaf), nullptr);
  EXPECT_EQ(netlist.netAliases(leaf)->names, (std::vector<std::string>{"alt", "alt2"}));
  EXPECT_EQ(access.instancePinAccessGroup(child), 3u);
  ASSERT_EQ(access.preferredInstancePinAccess(child_input).size(), 1u);
  EXPECT_EQ(access.preferredInstancePinAccess(child_input).front().master_port, port);
  EXPECT_TRUE(std::ranges::equal(design.guideStorage().guides(leaf), guides));
  EXPECT_TRUE(std::ranges::equal(design.guideStorage().trackAssignments(leaf), tracks));
  EXPECT_EQ(constraints.group(group).instances, members);
  EXPECT_EQ(constraints.blockage(blockage).component, child);
  EXPECT_EQ(constraints.blockage(other).component, parent);
  EXPECT_TRUE(std::ranges::equal(constraints.instanceConstraints(parent), std::array{group.entity(), other.entity()}));
  EXPECT_TRUE(std::ranges::equal(constraints.instanceConstraints(child), std::array{group.entity(), blockage.entity()}));
  EXPECT_EQ(DefDesignExporter(design).exportText(), expected_def);
  EXPECT_EQ(verilog(), expected_verilog);

  // A successful retry must still see the saved pre-split port order.
  EXPECT_EQ(session->removeBufferActions(names), 2u);
  EXPECT_TRUE(std::ranges::equal(netlist.blockTerms(signal), std::array{out1, out2}));
}

TEST_F(PlaceSessionTest, BufferRemovalPublishesOnlyIfRollbackAlsoFails)
{
  auto& context = db->context();
  auto& design = db->design();
  const auto& netlist = design.netlistStorage();
  ConnectivityService connectivity(context);
  connectivity.connect(netlist.findInstanceTerm(driver, "A"), connectivity.createNet({.name = "in"}));
  connectivity.connect(netlist.findInstanceTerm(sink, "Y"), connectivity.createNet({.name = "out"}));
  ASSERT_TRUE(design.constraintStorage().createGroup({.name = "buffers", .instances = {driver, sink}}));
  const auto before = session->physicalTable();
  const auto revision = context.revision();
  ChangeObserver observer;
  context.addObserver(observer);
  struct Fault
  {
    unsigned updates = 0;
    void inject()
    {
      if (++updates == 2)
        throw std::runtime_error("original failure");
      if (updates == 3)
        throw std::logic_error("rollback failure");
    }
  } fault;
  entt::scoped_connection hook = design.designRegistry().registry().on_update<DesignGroup>().connect<&Fault::inject>(fault);
  const std::array<std::string, 2> names{"driver", "sink"};
  try {
    session->removeBufferActions(names);
    ADD_FAILURE() << "expected removal to throw";
  } catch (const std::runtime_error& error) {
    EXPECT_STREQ(error.what(), "original failure");
  }
  context.removeObserver(observer);
  EXPECT_EQ(fault.updates, 3u);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 1u);
  using D = DatabaseChangeDomain;
  EXPECT_EQ(observer.domains, D::kInstances | D::kConnectivity | D::kGeometry | D::kPinAccess | D::kRouting | D::kConstraints);
  EXPECT_NE(session->physicalTable(), before);
}

TEST_F(PlaceSessionTest, BufferRemovalPreflightsProtectedNetsIncludingSupplyEndpoints)
{
  const auto cell = makeMaster("BUF_PG", 100);
  const auto pg = db->library().masterTermStorage().createMasterTerm(
      cell, {.name = "VDD", .direction = LibraryMasterTermDirection::kInOut, .use = LibraryMasterTermUse::kPower});
  InstanceService instances(db->context());
  ConnectivityService connectivity(db->context());
  const auto& netlist = db->design().netlistStorage();
  const auto first = instances.create({.name = "first", .master = cell});
  const auto second = instances.create({.name = "second", .master = cell});
  const auto branch = connectivity.createNet({.name = "branch"});
  const auto protected_net = connectivity.createNet({.name = "protected", .flags = DesignNetFlag::kUnmodeledRouting});
  const auto must_join = connectivity.createNet({.name = "join", .flags = DesignNetFlag::kMustJoin});
  const auto supply = connectivity.createNet({.name = "VDD", .use = DesignSignalUse::kPower}, true);
  connectivity.connect(netlist.findInstanceTerm(first, "A"), signal);
  connectivity.connect(netlist.findInstanceTerm(first, "Y"), branch);
  connectivity.connect(netlist.findInstanceTerm(first, pg), supply);
  connectivity.connect(netlist.findInstanceTerm(second, "A"), signal);
  const auto output = netlist.findInstanceTerm(second, "Y");
  connectivity.connect(output, protected_net);
  const std::array<std::string, 2> names{"first", "second"};
  const auto reject = [&] {
    const auto revision = db->context().revision();
    const auto before = session->physicalTable();
    EXPECT_THROW(session->removeBufferActions(names), std::invalid_argument);
    EXPECT_EQ(db->context().revision(), revision);
    EXPECT_EQ(before, session->physicalTable());
    EXPECT_EQ(netlist.findInstance("first"), first);
    EXPECT_EQ(netlist.findRegularNet("branch"), branch);
    EXPECT_EQ(netlist.instanceTerms(supply).size(), 1u);
  };
  reject();
  const auto other = connectivity.createNet({.name = "other"});
  connectivity.reconnect(output, other);
  auto& routing = db->design().routingStorage();
  const auto wire = routing.createWire({.net = other, .status = DesignWireStatus::kRouted});
  reject();
  ASSERT_TRUE(routing.destroyWire(wire));
  connectivity.connect(netlist.findInstanceTerm(second, pg), must_join);
  reject();
  ASSERT_TRUE(connectivity.deleteNet(must_join));
  ChangeObserver observer;
  db->context().addObserver(observer);
  EXPECT_EQ(session->removeBufferActions(names), 2u);
  db->context().removeObserver(observer);
  using D = DatabaseChangeDomain;
  EXPECT_EQ(observer.after, 1u);
  EXPECT_EQ(observer.domains, D::kInstances | D::kConnectivity | D::kGeometry | D::kPinAccess | D::kRouting | D::kConstraints);
  EXPECT_TRUE(netlist.instanceTerms(supply).empty());
  EXPECT_TRUE(netlist.contains(protected_net));
}

TEST_F(PlaceSessionTest, OverlappingBufferBranchesAreRejectedBeforeMutation)
{
  auto& context = db->context();
  InstanceService instances(context);
  ConnectivityService connectivity(context);
  const auto& netlist = db->design().netlistStorage();
  for (int i = 0; i < 70; ++i) {
    const auto leaf = instances.create({.name = "leaf" + std::to_string(i), .master = small});
    connectivity.connect(netlist.findInstanceTerm(leaf, "A"), signal);
  }
  const auto pins = netlist.instanceTerms(signal);
  const std::vector<DesignInstanceTermId> before(pins.begin(), pins.end());
  const auto epoch = db->design().designRegistry().geometryEpoch();
  const auto revision = context.revision();
  ChangeObserver observer;
  context.addObserver(observer);
  const auto pin = netlist.findInstanceTerm(sink, "A");
  const PlaceBufferAction first{.action_id = "first",
                                .source_net = "signal",
                                .instance_name = "inserted",
                                .net_name = "branch",
                                .master = "BUF1",
                                .input_pin = "A",
                                .output_pin = "Y",
                                .sink_pins = {"sink:A", "leaf0:A", "leaf1:A"},
                                .position = {200, 0}};
  auto second = first;
  second.action_id = "second";
  second.instance_name = "inserted2";
  second.net_name = "branch2";
  second.sink_pins = {"sink/A"};
  const std::array actions{first, second};
  EXPECT_THROW(session->applyBufferActions(actions, "invalid"), std::invalid_argument);
  EXPECT_THROW(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), std::invalid_argument);
  EXPECT_TRUE(std::ranges::equal(netlist.instanceTerms(signal), before));
  EXPECT_EQ(db->design().designRegistry().geometryEpoch(), epoch);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 0u);
  EXPECT_EQ(netlist.instanceCount(), 72);
  EXPECT_EQ(netlist.netCount(), 1);
  EXPECT_EQ(netlist.instanceTerm(pin).net, signal);

  second.parent_action_id = first.action_id;
  const std::array nested{second, first};
  EXPECT_EQ(session->applyBufferActions(nested, PlaceSession::bufferActionDigest(nested)), 2);
  EXPECT_EQ(context.revision(), revision + 1);
  EXPECT_EQ(observer.before, 0u);
  EXPECT_EQ(observer.after, 1u);
  EXPECT_EQ(netlist.instanceTerm(pin).net, netlist.findRegularNet("branch2"));
  const auto input = netlist.findInstanceTerm(netlist.findInstance("inserted2"), "A");
  EXPECT_EQ(netlist.instanceTerm(input).net, netlist.findRegularNet("branch"));
  context.removeObserver(observer);
}

TEST_F(PlaceSessionTest, BufferSinkAliasesCannotClaimTheSameTerminalTwice)
{
  const auto epoch = db->design().designRegistry().geometryEpoch();
  const std::array actions{PlaceBufferAction{.action_id = "first",
                                             .source_net = "signal",
                                             .instance_name = "inserted",
                                             .net_name = "branch",
                                             .master = "BUF1",
                                             .input_pin = "A",
                                             .output_pin = "Y",
                                             .sink_pins = {"sink:A", "sink/A"}}};
  EXPECT_THROW(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), std::invalid_argument);
  EXPECT_EQ(db->design().designRegistry().geometryEpoch(), epoch);
}

TEST_F(PlaceSessionTest, ChildBufferSinksMustBeASubsetOfTheParentBranch)
{
  auto& context = db->context();
  ConnectivityService connectivity(context);
  const auto output = [&](const char* name) {
    const auto id = connectivity.createBlockTerm({.name = name, .direction = DesignBlockTermDirection::kOutput});
    connectivity.connect(id, signal);
    return id;
  };
  const auto first = output("OUT1");
  const auto second = output("OUT2");
  const auto outside = output("OUTSIDE");
  const auto revision = context.revision();
  const auto epoch = db->design().designRegistry().geometryEpoch();
  const PlaceBufferAction parent{.action_id = "parent",
                                 .source_net = "signal",
                                 .instance_name = "parent_buffer",
                                 .net_name = "parent_net",
                                 .master = "BUF1",
                                 .input_pin = "A",
                                 .output_pin = "Y",
                                 .sink_pins = {"OUT2", "sink:A", "OUT1"},
                                 .position = {200, 0}};
  auto child = parent;
  child.action_id = "child";
  child.parent_action_id = parent.action_id;
  child.instance_name = "child_buffer";
  child.net_name = "child_net";
  child.sink_pins = {"sink:A", "OUTSIDE"};
  std::array actions{child, parent};
  EXPECT_THROW(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), std::invalid_argument);
  EXPECT_EQ(context.revision(), revision);
  EXPECT_EQ(db->design().designRegistry().geometryEpoch(), epoch);

  actions[0].sink_pins = {"sink:A", "OUT1"};
  EXPECT_EQ(session->applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), 2u);
  EXPECT_EQ(context.revision(), revision + 1);
  const auto& netlist = db->design().netlistStorage();
  const auto child_net = netlist.findRegularNet("child_net");
  EXPECT_EQ(netlist.blockTerm(first).net, child_net);
  EXPECT_EQ(netlist.instanceTerm(netlist.findInstanceTerm(sink, "A")).net, child_net);
  EXPECT_EQ(netlist.blockTerm(second).net, netlist.findRegularNet("parent_net"));
  EXPECT_EQ(netlist.blockTerm(outside).net, signal);
}

TEST(PlaceSessionRouterTest, NativeGridDoesNotWriteCsv)
{
  auto pattern = (std::filesystem::temp_directory_path() / "place-session-test-XXXXXX").string();
  ASSERT_NE(::mkdtemp(pattern.data()), nullptr);
  const std::filesystem::path directory(pattern);
  struct SaveDirectory
  {
    std::filesystem::path cwd, scratch;
    ~SaveDirectory()
    {
      std::filesystem::current_path(cwd);
      std::filesystem::remove_all(scratch);
    }
  } restore{std::filesystem::current_path(), directory};
  std::filesystem::current_path(directory);
  std::ofstream("test.lef") << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
MANUFACTURINGGRID 0.001 ;
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.20 ;
  WIDTH 0.10 ;
  AREA 0.01 ;
  SPACING 0.10 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.10 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.20 ;
  WIDTH 0.10 ;
  AREA 0.01 ;
  SPACING 0.10 ;
END M2
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
  LAYER V1 ; RECT -0.04 -0.04 0.04 0.04 ;
  LAYER M2 ; RECT -0.08 -0.08 0.08 0.08 ;
END VIA12
SITE CORE
  CLASS CORE ;
  SIZE 0.20 BY 0.40 ;
END CORE
END LIBRARY
)";
  std::ofstream("test.def") << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN egr_place ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 12000 12000 ) ;
ROW ROW0 CORE 0 0 N DO 60 BY 1 STEP 200 0 ;
TRACKS Y 100 DO 60 STEP 200 LAYER M1 ;
TRACKS X 100 DO 60 STEP 200 LAYER M2 ;
COMPONENTS 0 ;
END COMPONENTS
PINS 2 ;
- A + NET signal + DIRECTION INPUT + USE SIGNAL
  + PORT + LAYER M1 ( -50 -50 ) ( 50 50 ) + PLACED ( 200 200 ) N ;
- B + NET signal + DIRECTION OUTPUT + USE SIGNAL
  + PORT + LAYER M2 ( -50 -50 ) ( 50 50 ) + PLACED ( 8800 8800 ) N ;
END PINS
NETS 1 ;
- signal ( PIN A ) ( PIN B ) + USE SIGNAL ;
END NETS
END DESIGN
)";
  auto db = std::make_shared<ChipSession>();
  LefTechImporter(db->technology()).import("test.lef");
  LefLibraryImporter(db->technology(), db->library()).import("test.lef");
  DefDesignImporter(db->design()).import("test.def");
  PlaceSession session(db);
  const auto revision = db->context().revision();
  const auto grid = session.computeEgrCongestion(5, 3, "sum", "egr2D", "low");
  const auto& data = column<float>(grid, "congestion");
  EXPECT_EQ(data.size(), 15);
  EXPECT_TRUE(std::ranges::all_of(data, [](auto x) { return std::isfinite(x) && x >= 0; }));
  EXPECT_GT(*std::ranges::max_element(data), 0);
  EXPECT_EQ(db->context().revision(), revision);
  for (const auto& entry : std::filesystem::recursive_directory_iterator(directory))
    EXPECT_NE(entry.path().extension(), ".csv");
}

TEST_F(PlaceSessionTest, GlobalWritebackPublishesCarrierOrderAcrossEdbAndDef)
{
  db->design().globalStorage().setDieArea(DesignDieArea{.boundary = {{0, 0}, {12000, 12000}}});
  const auto& netlist = db->design().netlistStorage();
  InstanceService instances(db->context());
  ConnectivityService connectivity(db->context());
  for (int i = 0; i < 40; ++i) {
    const auto leaf = instances.create({.name = "leaf" + std::to_string(i), .master = small});
    connectivity.connect(netlist.findInstanceTerm(leaf, "A"), signal);
  }
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .publish_pin_order = true, .liberty_paths = paths});
  const auto initial = session->physicalTable()->strings.at("pin_names");
  ASSERT_EQ(carrier.applySizing(std::array{0}, std::array<std::string, 1>{"BUF2"}), 1);
  const std::array actions{PlaceBufferAction{.action_id = "split",
                                              .source_net = "signal",
                                              .instance_name = "added",
                                              .net_name = "branch",
                                              .master = "BUF1",
                                              .input_pin = "A",
                                              .output_pin = "Y",
                                              .sink_pins = {"leaf0:A", "leaf17:A"}}};
  ASSERT_EQ(carrier.applyBufferActions(actions, PlaceSession::bufferActionDigest(actions)), 1);
  auto expected = initial;
  for (const auto* name : {"driver:Y", "leaf0:A", "leaf17:A"})
    ASSERT_EQ(std::erase(expected, name), 1u);
  expected.push_back("driver:Y");
  const auto survivors = expected;
  expected.insert(expected.end(), {"added:A", "added:Y", "leaf0:A", "leaf17:A"});
  ASSERT_EQ(carrier.physicalTable()->strings.at("pin_names"), expected);
  const auto private_order = session->physicalTable()->strings.at("pin_names");
  ASSERT_NE(private_order, expected);
  const std::vector<double> x(43, 200.0), y(43, 400.0);
  const auto revision = db->context().revision();
  EXPECT_THROW(carrier.applyPlacement(std::array{1.0}, y, "global"), std::invalid_argument);
  EXPECT_EQ(db->context().revision(), revision);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), private_order);

  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), x.size());
  EXPECT_EQ(db->context().revision(), revision + 1);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), expected);
  EXPECT_EQ(carrier.physicalTable()->strings.at("pin_names"), expected);
  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), x.size());
  EXPECT_EQ(db->context().revision(), revision + 1);

  BufferLibrary scratch;
  ASSERT_NO_FATAL_FAILURE(writeBufferLibrary(scratch));
  const auto path = scratch.path / "snapshot.edb";
  binary_v3::BinaryV3Archive::save(path, *db);
  std::shared_ptr<ChipSession> reopened = binary_v3::BinaryV3Archive::load(path);
  EXPECT_EQ(PlaceSession(reopened).physicalTable()->strings.at("pin_names"), expected);
  const auto def = DefDesignExporter(db->design()).exportText();
  EXPECT_EQ(DefDesignExporter(reopened->design()).exportText(), def);
  ASSERT_NE(def.find("( driver Y )"), std::string::npos);
  EXPECT_LT(def.find("( leaf39 A )"), def.find("( driver Y )"));

  // Removing the split must preserve the published order of all surviving pins.
  ASSERT_EQ(carrier.removeBufferActions(std::array<std::string, 1>{"added"}), 1u);
  auto restored = session->physicalTable()->strings.at("pin_names");
  ASSERT_EQ(std::erase(restored, "leaf0:A"), 1u);
  ASSERT_EQ(std::erase(restored, "leaf17:A"), 1u);
  EXPECT_EQ(restored, survivors);

  // The high-fanout position index must describe the new order.
  const auto pin = netlist.findInstanceTerm(driver, "Y");
  connectivity.disconnect(pin);
  EXPECT_FALSE(netlist.instanceTerm(pin).net);
  EXPECT_EQ(std::ranges::count(netlist.instanceTerms(signal), pin), 0);
}

TEST_F(PlaceSessionTest, OnlyCompleteGlobalWritesPublishPendingNetOrder)
{
  const auto& netlist = db->design().netlistStorage();
  const auto driver_pin = netlist.findInstanceTerm(driver, "Y");
  const auto sink_pin = netlist.findInstanceTerm(sink, "A");
  const std::array x{100.0, 500.0}, y{100.0, 200.0};
  PlaceSession carrier(db, {.rebuild_timing_carrier = true, .publish_pin_order = true, .liberty_paths = paths});
  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), 2);
  ASSERT_EQ(carrier.applySizing(std::array{0}, std::array<std::string, 1>{"BUF2"}), 1);
  ASSERT_EQ(carrier.applyPlacement(x, y, "preserve"), 2);
  ASSERT_EQ(carrier.applyPlacement(x, y, "global", std::array<uint8_t, 2>{1, 0}), 1);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), driver_pin);
  const auto revision = db->context().revision();
  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), 2);
  EXPECT_EQ(db->context().revision(), revision + 1);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), sink_pin);

  ASSERT_EQ(carrier.applySizing(std::array{1}, std::array<std::string, 1>{"BUF2"}), 1);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), sink_pin);
  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), 2);
  EXPECT_EQ(netlist.instanceTerms(signal).front(), driver_pin);

  // Re-sizing a pin already at the tail must not invalidate the design.
  ASSERT_EQ(carrier.applySizing(std::array{1}, std::array<std::string, 1>{"BUF1"}), 1);
  const auto unchanged = db->context().revision();
  ASSERT_EQ(carrier.applyPlacement(x, y, "global"), 2);
  EXPECT_EQ(db->context().revision(), unchanged);
}

TEST_F(PlaceSessionTest, SizingPublishesAtGlobalWriteWithoutChangingNativePinOrderDuringRepair)
{
  PlaceSession sizing(db, {.publish_pin_order = true});
  const auto before = sizing.physicalTable()->strings.at("pin_names");
  ASSERT_EQ(sizing.applySizing(std::array{0}, std::array<std::string, 1>{"BUF2"}), 1);
  EXPECT_EQ(sizing.physicalTable()->strings.at("pin_names"), before);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), before);
  const std::array x{100.0, 500.0}, y{100.0, 200.0};
  ASSERT_EQ(sizing.applyPlacement(x, y, "global"), 2);
  const std::vector<std::string> expected{"sink:A", "driver:Y"};
  EXPECT_EQ(sizing.physicalTable()->strings.at("pin_names"), expected);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), expected);
  ASSERT_EQ(session->applySizing(std::array{1}, std::array<std::string, 1>{"BUF2"}), 1);
  ASSERT_EQ(session->applyPlacement(x, y, "global"), 2);
  EXPECT_EQ(session->physicalTable()->strings.at("pin_names"), expected);
}
}  // namespace

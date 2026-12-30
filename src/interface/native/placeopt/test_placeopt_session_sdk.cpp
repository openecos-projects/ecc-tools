#include "PlaceoptSession.h"

#include <algorithm>
#include <chrono>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>

#include "ClockTreeSchema.h"
#include "GeometrySnapshotSchema.h"
#include "GeometrySnapshotReader.h"

namespace fs = std::filesystem;
namespace sdk = ecc_placeopt_native;

static_assert(ECC_TOOLS_PLACEOPT_API_VERSION == 2);
static_assert(sdk::placeoptApiVersion() == 2);

namespace {

void testInvalidTimingMode()
{
  assert(!sdk::placeTimingActive());
  try {
    sdk::preparePlaceTiming({.timing_mode = "invalid"});
    assert(false && "invalid timing_mode must throw");
  } catch (const std::invalid_argument& error) {
    assert(std::string(error.what()).find("timing_mode") != std::string::npos);
  }
  assert(!sdk::placeTimingActive());
}

void loadDesign(const fs::path& dir)
{
  std::ofstream(dir / "tech.lef") << R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
  DATABASE MICRONS 1000 ;
END UNITS
SITE core
  CLASS CORE ;
  SYMMETRY Y ;
  SIZE 0.200 BY 1.000 ;
END core
LAYER M1
  TYPE ROUTING ;
  DIRECTION HORIZONTAL ;
  PITCH 0.200 ;
  WIDTH 0.100 ;
  SPACING 0.100 ;
END M1
LAYER V1
  TYPE CUT ;
  SPACING 0.100 ;
END V1
LAYER M2
  TYPE ROUTING ;
  DIRECTION VERTICAL ;
  PITCH 0.300 ;
  WIDTH 0.120 ;
  SPACING 0.150 ;
END M2
END LIBRARY
)";
  std::ofstream(dir / "cells.lef") << R"(VERSION 5.8 ;
MACRO BUF
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.400 BY 1.000 ; SYMMETRY X Y ; SITE core ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.05 0.4 0.15 0.6 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.25 0.4 0.35 0.6 ; END END Y
  PIN VBB DIRECTION INOUT ; USE GROUND ; PORT LAYER M1 ; RECT 0 0 0.4 0.1 ; END END VBB
  OBS LAYER M2 ; RECT 0.12 0.1 0.28 0.9 ; END
END BUF
END LIBRARY
)";
  std::ofstream(dir / "design.def") << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN sdk ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 10000 10000 ) ;
ROW R0 core 0 1000 N DO 50 BY 1 STEP 200 0 ;
TRACKS Y 100 DO 50 STEP 200 LAYER M1 ;
TRACKS X 150 DO 33 STEP 300 LAYER M2 ;
GCELLGRID X 0 DO 11 STEP 1000 ;
GCELLGRID Y 0 DO 11 STEP 1000 ;
VIAS 1 ;
- VIA12 + RECT M1 ( -70 -70 ) ( 70 70 ) + RECT V1 ( -50 -50 ) ( 50 50 ) + RECT M2 ( -80 -80 ) ( 80 80 ) ;
END VIAS
REGIONS 1 ;
- reg ( 0 0 ) ( 8000 8000 ) + TYPE GUIDE ;
END REGIONS
COMPONENTS 2 ;
- u1 BUF + PLACED ( 1000 1000 ) N + REGION reg ;
- u2 BUF + FIXED ( 4000 1000 ) FS ;
END COMPONENTS
PINS 3 ;
- CLK + NET CLK + DIRECTION INPUT + USE CLOCK + LAYER M1 ( -50 -50 ) ( 50 50 ) + FIXED ( 100 1500 ) N ;
- IN + NET IN + DIRECTION INPUT + USE SIGNAL + LAYER M1 ( -40 -50 ) ( 40 50 ) + PLACED ( 100 3000 ) N ;
- OUT + NET OUT + DIRECTION OUTPUT + USE SIGNAL + LAYER M2 ( -80 -70 ) ( 80 70 )
  + LAYER M1 ( -60 -60 ) ( 60 60 ) + PLACED ( 9900 5000 ) S ;
END PINS
BLOCKAGES 2 ;
- LAYER M2 RECT ( 1000 2000 ) ( 2000 3000 ) ;
- PLACEMENT RECT ( 2500 2500 ) ( 3000 3500 ) ;
END BLOCKAGES
SPECIALNETS 2 ;
- VDD + USE POWER + ROUTED M1 200 ( 9000 7000 25 ) ( 1000 * 50 ) VIA12 ;
- VSS + USE GROUND + RECT M2 ( 500 500 ) ( 700 2000 ) ;
END SPECIALNETS
NETS 5 ;
- CLK ( PIN CLK ) ( u1 A ) + USE CLOCK + ROUTED M1 ( 100 1500 ) ( 1100 * ) ;
- IN ( PIN IN ) ( u2 A ) + USE SIGNAL ;
- OUT ( PIN OUT ) ( u2 Y ) + USE SIGNAL ;
- VDD + USE POWER ;
- VSS + USE GROUND + ROUTED M1 ( 100 100 ) ( 200 * ) ;
END NETS
END DESIGN
)";
  assert(sdk::initConfig({.output = dir}));
  assert(sdk::initTechLef(dir / "tech.lef"));
  assert(sdk::initLef({dir / "cells.lef"}));
  assert(sdk::readDef(dir / "design.def"));
  assert(sdk::hasActiveDesign());
}

void testResources()
{
  assert(sdk::pruneEmptyPowerGroundStubNets() == 1);
  assert(sdk::pruneEmptyPowerGroundStubNets() == 0);
  const auto snapshot = sdk::queryRoutingResourceSnapshot();
  assert(snapshot.valid && snapshot.design_name == "sdk" && snapshot.dbu_per_micron == 1000);
  assert(snapshot.has_die && snapshot.die.hx == 10000);
  assert(snapshot.routing_layers.size() == 2 && snapshot.routing_layers[0].is_horizontal);
  assert(!snapshot.routing_layers[1].is_horizontal && snapshot.routing_layers[1].default_spacing_dbu == 150);
  assert(snapshot.rows.size() == 1 && snapshot.rows.front().num_x == 50);
  assert(snapshot.track_grids.size() == 2 && snapshot.track_grids[0].direction == 'h');
  assert(snapshot.gcell_grids.size() == 2 && snapshot.gcell_grids.front().is_x);
  assert(snapshot.regions.size() == 1 && snapshot.regions.front().is_guide);
  assert(snapshot.instances.size() == 2 && snapshot.masters.size() == 1);
  assert(snapshot.instances[0].master_index == 0 && snapshot.instances[1].master_index == 0);
  assert(snapshot.instances[1].orient_def == 6 && snapshot.instances[1].status == sdk::PlacementStatus::kFixed);
  assert(snapshot.masters.front().obs_and_pin_rects.size() == 3);
  assert(snapshot.routing_blockages.size() == 1 && snapshot.placement_blockages.size() == 1);
  assert(snapshot.vias.size() == 1 && snapshot.vias.front().fixed_rects.size() == 3);
  assert(snapshot.special_nets.size() == 2);
  const auto& vdd = snapshot.special_nets.front();
  assert(vdd.type == 'p' && vdd.rects.size() == 1 && vdd.rects[0].is_horizontal_rail && vdd.rects[0].rail_y == 7000);
  assert(vdd.vias.size() == 1 && vdd.vias[0].via_name == "VIA12" && vdd.vias[0].x == 1000);
  assert(snapshot.regular_nets.size() == 4);
  const auto& clk = snapshot.regular_nets.front();
  assert(clk.name == "CLK" && clk.connect_type == 'c' && clk.io_pin_names.at(0) == "CLK");
  assert(clk.inst_pins.at(0).first == "u1" && clk.inst_pins.at(0).second == "A");
  assert(clk.wires.size() == 1 && clk.wires[0].tx == 1100);
  const auto metal = sdk::queryFixedMetalRectsByLayer();
  assert(metal.size() == 2 && metal[0].layer_name == "M1");
  assert(metal[0].rects.size() == 1 && metal[1].rects.size() == 2);
  const auto& rail = metal[0].rects.front();
  assert(rail.lx == 950 && rail.hx == 9025 && rail.ly == 6900 && rail.hy == 7100);
  assert(metal[1].rects.front().lx == 1000 && metal[1].rects.back().ly == 500);

  assert(snapshot.io_pins.size() == 3 && snapshot.io_pins[1].xplace_direction == 'o' && snapshot.io_pins[2].xplace_direction == 'i');
  assert(sdk::permutePlacedIoPinSlots({{"CLK", "IN"}, {"IN", "CLK"}, {"IN", "missing"}}) == 0);
  assert(sdk::permutePlacedIoPinSlots({{"IN", "OUT"}, {"OUT", "IN"}}) == 2);
  const auto swapped = sdk::queryRoutingResourceSnapshot();
  const auto& in = swapped.io_pins[1];
  const auto& out = swapped.io_pins[2];
  assert(in.pin_name == "IN" && in.net_name == "IN" && in.loc_x == 9900 && in.loc_y == 5000 && in.orient_def == 2);
  assert(in.ports.at(0).shapes.size() == 2 && in.ports[0].shapes[0].layer_name == "M2");
  assert(out.pin_name == "OUT" && out.loc_x == 100 && out.loc_y == 3000 && out.orient_def == 0);
  assert(out.ports.at(0).shapes.size() == 1 && out.ports[0].shapes[0].rect.lx == -40);
  assert(snapshot.io_pins[1].loc_x == 100);
}

namespace geo = ecc::geometry;

template <class T>
T readRecord(std::istream& input)
{
  T value;
  assert(input.read(reinterpret_cast<char*>(&value), sizeof(value)));
  return value;
}

std::string fileBytes(const fs::path& path)
{
  std::ifstream file(path, std::ios::binary);
  assert(file);
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

void checkSnapshot(const sdk::GeometrySnapshotResult& result, uint32_t version, const fs::path& standalone = {})
{
  assert(result.ok && result.manifest_path.filename() == "geometry.manifest");
  geo::GeometryStore store;
  const auto read = geo::GeometrySnapshotReader{}.read({result.manifest_path}, store);
  assert(read.ok && read.schema_version == version);
  std::map<std::string, std::string> files;
  std::ifstream manifest(result.manifest_path);
  for (std::string line; std::getline(manifest, line);) {
    const auto sep = line.find('=');
    if (sep != std::string::npos) files.emplace(line.substr(0, sep), line.substr(sep + 1));
  }
  for (const std::string key : {"meta", "nodes", "edges", "timing", "strings"}) {
    const auto file = result.manifest_path.parent_path() / files.at("clock_tree_" + key);
    assert(file.filename() == "geometry.clock_tree." + key + ".bin");
    assert(fs::file_size(file) >= sizeof(geo::GeometryFileHeader));
    // The reader has validated the epoch files. Compare every byte including the compression stream.
    if (!standalone.empty()) assert(fileBytes(file) == fileBytes(standalone / file.filename()));
  }
}

void testClockExport(const fs::path& dir)
{
  sdk::CapturedClockTree tree;
  auto& clock = tree.clocks.emplace_back();
  clock.name = "main";
  clock.roots = {500, 500};
  clock.nodes = {{.id = 500, .pin_name = "CLK", .kind = "root_port"},
                 {.id = 20, .instance_name = "u1", .pin_name = "A", .master = "old", .kind = "buffer_input"},
                 {.id = 90, .instance_name = "u1", .pin_name = "Y", .kind = "buffer_output"},
                 {.id = 30, .instance_name = "removed", .pin_name = "A", .kind = "sink", .position_valid = true}};
  clock.edges = {{.from = 500, .to = 20, .net_name = "CLK"},
                 {.from = 20, .to = 90, .cell_arc = true, .cell_master = "old"}};
  clock.nodes[1].timing_states.push_back({"late", "rise", "fall", 500, 0.012, 0.002, true, true});
  auto refreshed = tree;
  assert(sdk::reconcileClockTreeWithIdb(refreshed));
  const auto& c = refreshed.clocks.front();
  assert(c.nodes[0].position_valid && c.nodes[0].x_dbu == 100 && c.nodes[0].y_dbu == 1500);
  assert(c.nodes[1].position_valid && c.nodes[1].x_dbu == 1100 && c.nodes[1].y_dbu == 1500);
  assert(c.nodes[1].master == "BUF" && c.edges[1].cell_master == "BUF");
  assert(!c.nodes[3].position_valid && c.nodes[3].inactive);

  const auto binary = dir / "standalone";
  const auto result = sdk::saveClockTreeBinary(binary, "cts", &tree);
  assert(result.ok && result.clock_tree_clock_count == 1 && result.clock_tree_node_count == 4);
  assert(result.clock_tree_edge_count == 2 && result.clock_tree_timing_count == 1);
  assert(clock.nodes[1].master == "old");
  assert(std::distance(fs::directory_iterator(binary), fs::directory_iterator{}) == 5);
  {
    std::ifstream file(binary / "geometry.clock_tree.meta.bin", std::ios::binary);
    const auto header = readRecord<geo::GeometryFileHeader>(file);
    assert(header.magic == geo::kGeometryFileMagic && header.schema_version == 2 && header.flags == 0);
    assert(header.file_kind == geo::GeometryFileKind::kClockTreeMeta && header.record_count == 1);
    assert(header.payload_size == sizeof(geo::ClockTreeMetaRecord) + sizeof(geo::ClockRecord) + sizeof(uint32_t));
    const auto meta = readRecord<geo::ClockTreeMetaRecord>(file);
    assert(meta.root_count == 1 && meta.dbu_per_micron == 1000 && meta.producer_fingerprint != 0);
    assert(meta.status == static_cast<uint16_t>(geo::ClockTreeStatus::kPartialTiming));
    assert(readRecord<geo::ClockRecord>(file).sink_count == 1);
    assert(readRecord<uint32_t>(file) == 0);
  }
  {
    std::ifstream file(binary / "geometry.clock_tree.timing.bin", std::ios::binary);
    assert(readRecord<geo::GeometryFileHeader>(file).record_size == sizeof(geo::ClockTimingRecord));
    const auto timing = readRecord<geo::ClockTimingRecord>(file);
    assert(timing.node_id == 1 && timing.predecessor_node == 0 && timing.arrival_ns == 0.012);
    assert(timing.local_edge == static_cast<uint8_t>(geo::ClockEdgeTransition::kFall));
    assert(fileBytes(binary / "geometry.clock_tree.strings.bin").find("late/rise->fall") != std::string::npos);
  }
  sdk::GeometrySnapshotOptions options{.output_dir = dir / "v2", .clock_tree_stage = "cts"};
  auto geometry = sdk::saveGeometrySnapshot(options, &tree);
  assert(geometry.clock_tree_node_count == 4 && geometry.clock_tree_timing_count == 1);
  checkSnapshot(geometry, 2, binary);

  // Exercise clock-local ids, global table offsets, and the 4096-byte compression boundary.
  tree.clocks.resize(100, sdk::ClockTreeNetwork(clock));
  const auto large = sdk::saveClockTreeBinary(binary, "cts", &tree);
  assert(large.ok && large.clock_tree_timing_count == 100 && large.clock_tree_node_count == 400);
  checkSnapshot(sdk::saveGeometrySnapshot(options, &tree), 2, binary);
  std::ifstream nodes(binary / "geometry.clock_tree.nodes.bin", std::ios::binary);
  assert(readRecord<geo::GeometryFileHeader>(nodes).flags == geo::kGeometryFileFlagZlib);

  options.schema_version = 1;
  options.output_dir = dir / "v1";
  options.clock_tree_stage = "post_floorplan";
  options.use_last_captured_clock_tree = false;
  const auto topology = sdk::saveGeometrySnapshot(options);
  assert(topology.clock_tree_node_count == 2 && topology.clock_tree_timing_count == 0);
  checkSnapshot(topology, 1);
  const auto fallback = sdk::saveClockTreeBinary(dir / "fallback", "filler");
  assert(fallback.ok && fallback.clock_tree_node_count == 2 && fallback.clock_tree_timing_count == 0);
  options.clock_tree_stage = "unknown";
  assert(!sdk::saveGeometrySnapshot(options).ok);
}

}  // namespace

int main()
{
  const auto dir = fs::current_path() / ("placeopt_sdk_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  assert(fs::create_directory(dir));
  assert(!sdk::hasActiveDesign() && !sdk::queryRoutingResourceSnapshot().valid);
  testInvalidTimingMode();
  loadDesign(dir);
  testResources();
  testClockExport(dir);
  sdk::resetData();
  assert(!sdk::hasActiveDesign() && !sdk::lastCapturedClockTree());
  assert(!sdk::saveClockTreeBinary(dir / "empty").ok);
  fs::remove_all(dir);
}

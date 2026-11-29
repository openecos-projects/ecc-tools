// SPDX-License-Identifier: MulanPSL-2.0

#if __has_include(<entt/entt.hpp>) || __has_include(<boost/pfr.hpp>)
#error "EccDB::sdk leaked a native dependency into a consumer include path"
#endif

#include <array>
#include <atomic>
#include <eccdb/sdk/Sdk.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace {

namespace fs = std::filesystem;
using namespace eccdb::sdk;

template <class T>
constexpr bool moveOnly = std::is_nothrow_move_constructible_v<T>&&
                              std::is_nothrow_move_assignable_v<T> && !std::is_copy_constructible_v<T> && !std::is_copy_assignable_v<T>;

static_assert(moveOnly<Database> && moveOnly<Transaction> && moveOnly<EditSession>);
static_assert(
    moveOnly<
        PlacementBatch> && moveOnly<InstanceViewBatch> && moveOnly<GeometryPayloadBatch> && moveOnly<OverviewBatch> && moveOnly<DeltaEvents>);
static_assert(!std::is_convertible_v<NetId, InstanceId> && !InstanceId{}.valid());
static_assert(ShapeId({0, 1}).valid() && ShapeId({0, 1}) != ShapeId({0, 2}));

void check(bool condition, std::string_view message)
{
  if (!condition) {
    throw std::runtime_error(std::string(message));
  }
}

template <class Function>
void expectError(eccdb_status_t expected, Function run)
{
  try {
    run();
  } catch (const Error& error) {
    check(error.status() == expected && *error.what(), error.what());
    return;
  }
  throw std::runtime_error("expected an SDK error");
}

void writeText(const fs::path& path, std::string_view text)
{
  std::ofstream file(path, std::ios::binary);
  file.exceptions(std::ios::failbit | std::ios::badbit);
  file << text;
  file.close();
}

void writeFixtures(const fs::path& lef, const fs::path& def, const fs::path& verilog)
{
  writeText(lef, R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
 DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
 TYPE ROUTING ;
 DIRECTION HORIZONTAL ;
 PITCH 0.2 ;
 WIDTH 0.1 ;
END M1
SITE coreSite
 CLASS CORE ;
 SIZE 0.2 BY 0.4 ;
END coreSite
MACRO INV
 CLASS CORE ;
 ORIGIN 0 0 ;
 SIZE 0.2 BY 0.4 ;
 SITE coreSite ;
 PIN A
  DIRECTION INPUT ;
  USE SIGNAL ;
  PORT
   LAYER M1 ;
   RECT 0 0 0.05 0.05 ;
  END
 END A
 PIN Y
  DIRECTION OUTPUT ;
  USE SIGNAL ;
  PORT
   LAYER M1 ;
   RECT 0.1 0 0.15 0.05 ;
  END
 END Y
END INV
END LIBRARY
)");
  writeText(def, R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN consumer ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 coreSite 0 0 N DO 10 BY 1 STEP 200 0 ;
COMPONENTS 1 ;
- u0 INV + PLACED ( 200 200 ) N ;
END COMPONENTS
NETS 1 ;
- n0 ( u0 A ) + ROUTED M1 ( 300 300 ) ( 800 300 ) ;
END NETS
END DESIGN
)");
  writeText(verilog, "module consumer (input a, output y); INV u0 (.A(a), .Y(y)); endmodule\n");
}

constexpr Rect bounds{0, 0, 2000, 2000};

void testGeometry(Database& db, LayerId layer, InstanceId instance)
{
  const auto geometry = db.geometry();
  const auto sample = geometry.queryLayerSample(layer, bounds, 32, 8);
  check(!sample.empty() && sample.front().valid(), "cold layer sample is empty");

  std::atomic<std::int32_t> cancel{0};
  const auto prefix = geometry.queryLayerPrefix(layer, bounds, 4, cancel);
  check(!prefix.ids.empty(), "layer prefix is empty");
  cancel.store(1);
  expectError(ECCDB_ERR_CANCELLED, [&] { static_cast<void>(geometry.queryLayerPrefix(layer, bounds, 4, cancel)); });

  check(!geometry.queryLayerShapes(layer, bounds, 8).ids.empty(), "layer shapes are empty");
  check(geometry.queryLayerShapes(layer, bounds, 0).truncated, "zero-capacity shape query lost truncation");
  const auto instances = geometry.queryInstancesInRect(bounds, 4);
  check(instances.ids.size() == 1 && instances.ids.front() == instance && !instances.truncated, "unexpected instance query");
  check(geometry.hitTestPoint({450, 300}, 1).has_value(), "routed wire missed by hit test");
  check(!geometry.hitTestPoint({3000, 3000}, 0), "unexpected shape outside the die");

  auto payload = geometry.exportGeometryPayloadBatch(layer, bounds);
  check(!payload.headers().empty() && !payload.segments().empty(), "geometry payload is empty");
  const auto* segments = payload.segments().data();
  const auto moved = std::move(payload);
  check(payload.segments().empty() && moved.segments().data() == segments, "geometry move changed its backing storage");
  auto overview = geometry.exportOverviewBatch(0, layer, bounds);
  check(!overview.tiles().empty() && overview.lod() == 0, "overview tiles are empty");
  overview.release();
  check(overview.tiles().empty(), "released overview still exposes tiles");
}

DeltaEvents testEditing(Database& db, MasterId master, InstanceId original)
{
  auto design = db.design();
  InstanceId temporary;
  {
    auto tx = db.beginTransaction();
    temporary = design.createInstance("temporary", master);
    design.destroyInstance(original);
    check(design.findInstance("temporary") == temporary, "transactional create is invisible");
  }
  expectError(ECCDB_ERR_NOT_FOUND, [&] { static_cast<void>(design.getInstance(temporary)); });
  check(design.getInstance(original).name == "u0", "destructor did not roll back the transaction");
  {
    auto tx = db.beginTransaction();
    design.destroyInstance(original);
    tx.rollback();
  }

  InstanceId instance;
  {
    auto tx = db.beginTransaction();
    instance = design.createInstance("u1", master);
    const auto net = design.createNet("local");
    check(net.valid() && design.findNet("local") == net, "created net is missing");
    design.connectPin(instance, "A", net);
    design.disconnectPin(instance, "A");
    design.destroyNet(net);
    design.placeInstance(instance, {600, 700}, ECCDB_ORIENT_E, ECCDB_PLACED);
    auto moved = std::move(tx);
    moved.commit();
  }
  check(design.getInstance(instance).origin.x == 600, "committed instance placement is missing");

  const auto revision = db.revision();
  expectError(ECCDB_ERR_CONFLICT, [&] { static_cast<void>(db.beginEditSession(revision - 1)); });
  {
    auto edit = db.beginEditSession(revision);
    edit.moveInstance(instance, 99, 99);
  }
  check(db.revision() == revision && design.getInstance(instance).origin.x == 600, "abandoned edit moved the instance");
  auto stale = db.beginEditSession(revision);
  auto edit = db.beginEditSession(revision);
  edit.moveInstance(instance, 20, -30);
  auto deltas = edit.commit();
  expectError(ECCDB_ERR_CONFLICT, [&] { static_cast<void>(stale.commit()); });
  stale.abort();

  auto moved = std::move(deltas);
  const auto events = moved.deltas();
  check(deltas.deltas().empty() && events.size() == 1 && InstanceId(events.front().instance) == instance && events.front().before.x == 600
            && events.front().after.y == 670 && design.getInstance(instance).origin.x == 620,
        "unexpected committed delta");
  design.destroyInstance(instance);
  return moved;
}

PlacementBatch testPlacement(Database& db, Database& other, InstanceId id)
{
  auto placement = db.exportPlacementBatch();
  const std::span<const std::int32_t> snapshotX = placement.x();
  check(placement.size() == 1 && placement.instanceId(0) == id && placement.instanceIds().front() == id.raw() && snapshotX.front() == 200
            && placement.y().front() == 200 && placement.width().front() == 200 && placement.height().front() == 400
            && placement.status().front() == ECCDB_PLACED && placement.orient().front() == ECCDB_ORIENT_N,
        "unexpected placement columns");

  auto moved = std::move(placement);
  check(placement.x().empty() && moved.x().data() == snapshotX.data(), "placement move changed its backing storage");
  expectError(ECCDB_ERR_NOT_FOUND, [&] { other.applyPlacementBatch(moved); });
  const std::array<std::int32_t, 1> x{390}, y{500};
  expectError(ECCDB_ERR_INVALID_ARGUMENT, [&] { db.applyPlacementBatch(moved.instanceIds(), {}, y); });
  db.applyPlacementBatch(moved.instanceIds(), x, y);
  check(db.design().getInstance(id).origin.x == 390 && snapshotX.front() == 200, "placement apply changed the snapshot");

  auto instances = db.exportInstanceViewBatch();
  const auto names = instances.names();
  check(instances.size() == 1 && instances.placement().instanceId(0) == id && instances.masterIds().size() == 1
            && instances.nameOffsets().back() == 2 && std::string_view(names.data(), names.size()) == "u0",
        "unexpected instance view");
  return moved;
}

void testPacks(Database& db)
{
  auto packs = db.packs();
  const std::array<std::int32_t, 1> nets{-1};
  packs.addDrcViolation({{1, 2, 3, 4}, "spacing", "M1", nets, 42, true});
  check(packs.drcCount() == 1, "DRC insertion failed");
  const auto violation = packs.drcViolation(0);
  check(violation.bounds.ur_y == 4 && violation.type == "spacing" && violation.layer == "M1" && violation.netIndices.front() == -1
            && violation.requiredSize == 42 && violation.isRouting,
        "unexpected DRC violation");
  const auto clocks = packs.clockTreeSummary();
  check(clocks.clock_count == 0 && clocks.node_count == 0 && clocks.edge_count == 0, "unexpected clock tree");
  packs.clearClockTree();
}

void testBinary(Database& db, const fs::path& output)
{
  const auto bundle = output / "bundle.v3";
  db.writeBinaryV3(bundle);
  for (const auto mask : {LoadMask::kGlobalOnly, LoadMask::kNetlistOnly, LoadMask::kFull}) {
    auto opened = Database::openBinaryV3(bundle, mask);
    const auto info = opened.designInfo();
    check(info.name == "consumer" && info.dbuPerMicron == 1000 && info.instanceCount == 1, "binary metadata mismatch");
    auto design = opened.design();
    check(design.findNet("n0").valid() && design.getInstance(design.findInstance("u0")).origin.x == 390, "binary netlist mismatch");
    check(opened.packs().drcCount() == 1, "DRC pack missing from binary round trip");
  }

  const auto tech = output / "tech.v3";
  const auto lib = output / "lib.v3";
  const auto design = output / "design.v3";
  db.writeBinaryV3(tech, BinaryDomain::kTech, BinaryCodec::kZlib);
  db.writeBinaryV3(lib, BinaryDomain::kLibrary);
  db.writeBinaryV3(design, BinaryDomain::kDesign);
  const auto reopened = Database::openBinaryV3(design, LoadMask::kFull, tech, lib);
  check(reopened.designInfo().instanceCount == 1, "design archive failed to resolve its dependencies");
}

void testExport(const Database& db, const fs::path& output)
{
  db.writeDef(output / "output.def");
  db.writeVerilog(output / "output.v");
  db.writeGds(output / "output.gds");
  db.writeAbstractLef(output / "output.lef");
  db.writeMacroTcl(output / "output.tcl");
  db.renderThumbnailPng(output / "output.png", 64, 64);
  check(fs::is_regular_file(output / "output.tcl"), "missing macro placement export");
  for (const auto* name : {"output.def", "output.v", "output.gds", "output.lef", "output.png"}) {
    check(fs::file_size(output / name) > 0, name);
  }
}

void lifecycle()
{
  const fs::path output("sdk-consumer-output");
  fs::create_directories(output);
  const std::array lefs{output / "consumer.lef"};
  const auto def = output / "consumer.def";
  const auto verilog = output / "consumer.v";
  writeFixtures(lefs.front(), def, verilog);

  auto other = Database::createEmpty();
  check(other.designInfo().instanceCount == 0, "empty database has instances");
  const auto logical = Database::openLefVerilog(lefs, verilog, "consumer");
  check(logical.designInfo().instanceCount == 1, "Verilog instance missing");

  PlacementBatch placement;
  DeltaEvents events;
  {
    auto opened = Database::openLefDef(lefs, def);
    auto db = std::move(opened);
    expectError(ECCDB_ERR_INVALID_DB_HANDLE, [&] { static_cast<void>(opened.revision()); });
    const auto layer = db.tech().layerByName("M1");
    check(layer.name == "M1" && layer.width == 100 && layer.id == db.tech().layerAt(0).id, "unexpected technology layer");
    const auto master = db.library().cellMasterByName("INV");
    check(master.name == "INV" && master.width == 200 && db.library().masterTermCount(master.id) == 2, "unexpected cell master");
    const auto instance = db.design().findInstance("u0");
    expectError(ECCDB_ERR_INVALID_DB_HANDLE, [&] { static_cast<void>(other.design().getInstance(instance)); });
    testGeometry(db, layer.id, instance);
    events = testEditing(db, master.id, instance);
    placement = testPlacement(db, other, instance);
    db.prepareReadViews();
    testPacks(db);
    testBinary(db, output);
    db.packs().clearDrc();
    check(db.packs().drcCount() == 0, "DRC pack was not cleared");
    testExport(db, output);
  }
  check(placement.x().front() == 200 && events.deltas().front().after.x == 620, "owned arrays died with the database");
}

}  // namespace

int main()
{
  try {
    lifecycle();
    std::cout << "EccDB SDK consumer passed\n";
    return 0;
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

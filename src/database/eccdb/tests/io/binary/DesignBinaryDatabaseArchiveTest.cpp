// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "And2Fixture.h"
#include "IspdFixture.h"
#include "design/DesignStore.h"
#include "design/GeometryTransform.h"
#include "binary/BinaryDatabaseExporter.h"
#include "def/DefDesignExporter.h"
#include "binary/BinaryDatabaseImporter.h"
#include "def/DefDesignImporter.h"
#include "lef/LefLibraryImporter.h"
#include "lef/LefTechImporter.h"
#include "DesignSemanticSnapshot.h"
#include "library/LibraryStore.h"
#include "binary/BinaryFormat.h"
#include "binary/BinaryArchive.h"
#include "binary/BinarySchema.h"
#include "binary/v3/BinaryV3Archive.h"
#include "binary/v3/ArchiveSection.h"
#include "binary/v3/Projection.h"
#include "session/ClockTreePack.h"
#include "session/SignoffDrcPack.h"
#include "tech/TechStore.h"

namespace eccdb {
namespace {

class TemporaryFile
{
 public:
  TemporaryFile(std::string_view stem, std::string_view extension, std::string_view contents = {})
  {
    std::string safe_stem(stem);
    std::replace_if(safe_stem.begin(), safe_stem.end(), [](unsigned char character) { return !std::isalnum(character); }, '_');
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    _path = std::filesystem::temp_directory_path()
            / ("idb-refactor-design-binary-" + safe_stem + '-' + std::to_string(nonce) + std::string(extension));
    if (!contents.empty()) {
      std::ofstream output(_path, std::ios::binary);
      output << contents;
      if (!output) {
        throw std::runtime_error("failed to create temporary Design archive test input");
      }
    }
  }

  ~TemporaryFile()
  {
    std::error_code error;
    std::filesystem::remove(_path, error);
  }

  TemporaryFile(const TemporaryFile&) = delete;
  TemporaryFile& operator=(const TemporaryFile&) = delete;

  [[nodiscard]] const std::filesystem::path& path() const noexcept { return _path; }

 private:
  std::filesystem::path _path;
};

void expectSameFile(const std::filesystem::path& lhs, const std::filesystem::path& rhs)
{
  ASSERT_EQ(std::filesystem::file_size(lhs), std::filesystem::file_size(rhs));
  std::ifstream left(lhs, std::ios::binary);
  std::ifstream right(rhs, std::ios::binary);
  ASSERT_TRUE(left);
  ASSERT_TRUE(right);
  std::array<char, 64 * 1024> left_buffer{};
  std::array<char, 64 * 1024> right_buffer{};
  while (left) {
    left.read(left_buffer.data(), left_buffer.size());
    right.read(right_buffer.data(), right_buffer.size());
    ASSERT_EQ(left.gcount(), right.gcount());
    ASSERT_TRUE(std::equal(left_buffer.begin(), left_buffer.begin() + left.gcount(), right_buffer.begin()));
  }
}

constexpr std::string_view kLef = R"LEF(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS DATABASE MICRONS 1000 ; END UNITS
LAYER M1 TYPE ROUTING ; DIRECTION HORIZONTAL ; PITCH 0.20 ; WIDTH 0.10 ; SPACING 0.10 ; END M1
LAYER V1 TYPE CUT ; SPACING 0.10 ; END V1
LAYER M2 TYPE ROUTING ; DIRECTION VERTICAL ; PITCH 0.20 ; WIDTH 0.10 ; SPACING 0.10 ; END M2
VIA VIA12 DEFAULT
  LAYER M1 ; RECT -0.08 -0.08 0.08 0.08 ;
  LAYER V1 ; RECT -0.04 -0.04 0.04 0.04 ;
  LAYER M2 ; RECT -0.08 -0.08 0.08 0.08 ;
END VIA12
SITE CORE CLASS CORE ; SYMMETRY X Y ; SIZE 0.20 BY 0.40 ; END CORE
MACRO INVX1
  CLASS CORE ; ORIGIN 0 0 ; SIZE 0.20 BY 0.40 ; SYMMETRY X Y ; SITE CORE ;
  PIN A DIRECTION INPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.00 0.10 0.05 0.20 ; END END A
  PIN Y DIRECTION OUTPUT ; USE SIGNAL ; PORT LAYER M1 ; RECT 0.15 0.10 0.20 0.20 ; END END Y
END INVX1
END LIBRARY
)LEF";

constexpr std::string_view kDef = R"DEF(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN binary_top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 2000 2000 ) ;
ROW ROW0 CORE 0 0 N DO 10 BY 1 STEP 200 0 ;
TRACKS X 0 DO 10 STEP 200 MASK 1 SAMEMASK LAYER M1 ;
GCELLGRID X 0 DO 4 STEP 500 ;
VIAS 1 ;
- LOCAL12
  + RECT M1 ( -80 -80 ) ( 80 80 )
  + RECT V1 ( -40 -40 ) ( 40 40 )
  + RECT M2 ( -80 -80 ) ( 80 80 ) ;
END VIAS
COMPONENTS 2 ;
- u1 INVX1 + SOURCE NETLIST + WEIGHT 2 + PLACED ( 200 200 ) N ;
- u2 INVX1 + FIXED ( 800 200 ) FN ;
END COMPONENTS
PINS 1 ;
- IN + NET n1 + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 MASK 2 ( -25 -25 ) ( 25 25 ) + FIXED ( 0 200 ) N ;
END PINS
BLOCKAGES 1 ;
- LAYER M1 + SPACING 10 + MASK 1 RECT ( 900 900 ) ( 1100 1100 ) ;
END BLOCKAGES
REGIONS 1 ;
- FENCE ( 0 0 ) ( 1000 1000 ) + TYPE FENCE ;
END REGIONS
GROUPS 1 ;
- logic u1 + REGION FENCE ;
END GROUPS
FILLS 1 ;
- LAYER M1 + MASK 1 + OPC RECT ( 1200 1200 ) ( 1300 1300 ) ;
END FILLS
SPECIALNETS 1 ;
- VDD ( u1 Y ) ( u2 Y ) + USE POWER
  + ROUTED M2 40 + SHAPE STRIPE ( 200 200 ) ( 200 1200 ) VIA12 ;
END SPECIALNETS
NETS 1 ;
- n1 ( PIN IN ) ( u1 A ) ( u2 A ) + USE SIGNAL + SOURCE NETLIST + WEIGHT 3
  + ORIGINAL source_n1 + PATTERN STEINER + ESTCAP 1.25 + FREQUENCY 2.5 + XTALK 4 + STYLE 7
  + ROUTED M1 STYLE 3 ( 0 200 ) VIRTUAL ( 100 200 ) ( 200 200 5 ) MASK 123 LOCAL12 FN RECT ( -2 -2 2 2 )
    NEW M1 TAPER ( 200 200 ) ( 800 200 ) VIA12 S ;
END NETS
END DESIGN
)DEF";

struct DesignFixture
{
  TemporaryFile lef{"input", ".lef", kLef};
  TemporaryFile def{"input", ".def", kDef};
  ChipSession session;
  TechStore& technology = session.technology();
  LibraryStore& library = session.library();
  DesignStore& design = session.design();

  DesignFixture()
  {
    LefTechImporter(technology).import(lef.path());
    LefLibraryImporter(technology, library).import(lef.path());
    DefDesignImporter importer(design);
    importer.import(def.path());
    if (!importer.diagnostics().empty()) {
      throw std::runtime_error("unexpected diagnostic while creating Design binary fixture");
    }
  }
};

struct OwnerFixture
{
  DesignFixture source;
  TemporaryFile v3_baseline{"owner-v3-baseline", ".edb"};
  DesignRegionId region;
  DesignBlockageId blockage;
  DesignFillId fill;
  DesignViaId via;
  DesignBlockPinId block_pin;

  OwnerFixture()
  {
    auto& design = source.design;
    const auto layer = TechRoutingLayerId{source.technology.findLayer("M1").entity()};
    const auto component = design.netlistStorage().findInstance("u1");
    const auto net = design.netlistStorage().findRegularNet("n1");
    const auto upper_layer = TechRoutingLayerId{source.technology.findLayer("M2").entity()};
    const auto cut_layer = source.technology.findLayer("V1");
    region = design.constraintStorage().findRegion("FENCE");
    blockage = design.constraintStorage().blockages().front();
    fill = design.fillStorage().fills().front();
    design.constraintStorage().updateRegion(region,
        {.name = "FENCE", .type = DesignRegionType::kGuide, .rectangles = {{0, 0, 100, 200}, {300, 400, 500, 600}}});
    design.constraintStorage().updateBlockage(blockage,
        {.kind = DesignBlockageKind::kRouting,
         .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kHasComponent
                  | DesignBlockageFlag::kHasDesignRuleWidth | DesignBlockageFlag::kHasMask,
         .layer = TechLayerId{layer.entity()}, .component = component, .design_rule_width = 13, .mask = 1,
         .geometry = {.rects = {{700, 800, 900, 1000}},
         .polygons = {Polygon{{{1000, 1100}, {1200, 1100}, {1200, 1300}, {1000, 1300}}}}}});
    design.fillStorage().updateFill(fill,
        {.layer = TechLayerId{layer.entity()}, .flags = DesignFillFlag::kHasMask | DesignFillFlag::kOpc, .mask = 1,
         .geometry = {.rects = {{1400, 1500, 1600, 1700}, {1700, 1800, 1900, 1950}}}});
    design.floorplanStorage().setCoreArea(
        {.boundary = {{20, 20}, {1800, 20}, {1800, 1600}, {1600, 1600}, {1600, 1800}, {20, 1800}}});
    auto instance = design.netlistStorage().instance(component);
    instance.flags |= DesignInstanceFlag::kHasRegionBounds;
    instance.region_bounds = {{40, 50, 60, 70}, {80, 90, 100, 110}};
    design.netlistStorage().updateInstance(component, std::move(instance));
    design.guideStorage().replaceGuides(net,
        {{.box = {110, 120, 130, 140}, .layer = layer, .via_layer = upper_layer,
          .flags = DesignRouteGuideFlag::kCongested | DesignRouteGuideFlag::kConnectedToTerm},
         {.box = {150, 160, 180, 190}, .layer = upper_layer, .via_layer = layer,
          .flags = DesignRouteGuideFlag::kJumper}});
    design.guideStorage().replaceTrackAssignments(net,
        {{.layer = layer, .box = {100, 200, 900, 200}}, {.layer = upper_layer, .box = {300, 100, 300, 800}},
         {.layer = layer, .box = {100, 200, 900, 200}}});
    via = design.routingStorage().findVia("LOCAL12");
    design.routingStorage().updateVia(via,
        {.name = "LOCAL12", .flags = DesignViaFlag::kHasPatternName, .pattern_name = "LOCAL_PATTERN",
         .rectangles = {{.layer = TechLayerId{layer.entity()}, .rectangle = {-80, -80, 80, 80}, .mask = 1},
                        {.layer = cut_layer, .rectangle = {-40, -40, 40, 40}, .mask = 2},
                        {.layer = TechLayerId{upper_layer.entity()}, .rectangle = {-90, -90, 90, 90}, .mask = 3}},
         .polygons = {{.layer = TechLayerId{upper_layer.entity()},
                       .points = {{-100, -70}, {70, -70}, {100, 10}, {50, 80}, {-100, 80}}, .mask = 4}}});
    const auto term = design.netlistStorage().findBlockTerm("IN");
    block_pin = design.netlistStorage().blockPins(term).front();
    design.netlistStorage().updateBlockPin(block_pin,
        {.flags = DesignBlockPinFlag::kHasPlacement, .placement_status = DesignPlacementStatus::kFixed,
         .origin = {100, 200}, .orientation = DesignOrientation::kFE,
         .rectangles = {{.layer = TechLayerId{layer.entity()}, .rectangle = {-25, -35, 25, 35},
                         .flags = DesignPinShapeFlag::kHasMask | DesignPinShapeFlag::kHasSpacing, .mask = 2, .spacing = 7},
                        {.layer = TechLayerId{upper_layer.entity()}, .rectangle = {40, 50, 60, 80},
                         .flags = DesignPinShapeFlag::kHasDesignRuleWidth, .design_rule_width = 9}},
         .polygons = {{.layer = TechLayerId{upper_layer.entity()},
                       .points = {{-20, -10}, {40, -10}, {40, 20}, {10, 40}, {-20, 20}},
                       .flags = DesignPinShapeFlag::kHasMask | DesignPinShapeFlag::kHasDesignRuleWidth,
                       .mask = 3, .design_rule_width = 11}},
         .vias = {{.tech_via = source.technology.viaMasterStorage().findViaMaster("VIA12"), .origin = {6, 7},
                   .flags = DesignPinViaFlag::kHasMask, .top_mask = 1, .cut_mask = 2, .bottom_mask = 3},
                  {.design_via = via, .origin = {-20, 30}, .flags = DesignPinViaFlag::kHasMask,
                   .top_mask = 4, .cut_mask = 5, .bottom_mask = 6}}});
    const auto special_net = design.netlistStorage().findSpecialNet("VDD");
    auto& routing = design.routingStorage();
    static_cast<void>(routing.appendNetShape(special_net,
        DesignNetRectangle{.layer = layer, .rectangle = {100, 300, 200, 400}, .route_status = DesignWireStatus::kFixed,
                           .flags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape,
                           .mask = 2, .shape = "RING"}));
    static_cast<void>(routing.appendNetShape(special_net,
        DesignNetPolygon{.layer = upper_layer, .points = {{300, 300}, {500, 300}, {500, 450}, {400, 500}, {300, 450}},
                         .route_status = DesignWireStatus::kShield, .flags = DesignNetGeometryFlag::kHasShape,
                         .shield_net = "VSS", .shape = "STRIPE"}));
    static_cast<void>(routing.appendNetShape(special_net,
        DesignNetVia{.tech_via = source.technology.viaMasterStorage().findViaMaster("VIA12"),
                     .origins = {{600, 700}, {800, 900}}, .orientation = DesignOrientation::kE,
                     .route_status = DesignWireStatus::kCover,
                     .flags = DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape,
                     .top_mask = 1, .cut_mask = 2, .bottom_mask = 3, .shape = "RING"}));
    static_cast<void>(routing.appendNetShape(special_net,
        DesignNetVia{.design_via = via, .origins = {{1000, 1200}}, .orientation = DesignOrientation::kFN}));
    binary_v3::BinaryV3Archive::save(v3_baseline.path(), source.session,
                                    binary_v3::BinaryDomainKind::kBundle, {binary_v3::BinaryCodec::kNone});
  }
};

TEST(DesignBinaryDatabaseArchiveTest, RoundTripsCutBlockageInV3Floorplan)
{
  OwnerFixture fixture;
  auto session = binary_v3::BinaryV3Archive::load(fixture.v3_baseline.path());
  const auto layer = session->technology().findLayer("V1");
  const auto id = session->design().constraintStorage().createBlockage(
      {.kind = DesignBlockageKind::kRouting, .flags = DesignBlockageFlag::kHasLayer | DesignBlockageFlag::kHasSpacing,
       .layer = layer, .spacing = 17, .geometry = {.rects = {{20, 30, 40, 50}}}});
  const TemporaryFile file{"cut-blockage-v3", ".edb"};
  binary_v3::BinaryV3Archive::save(file.path(), *session, binary_v3::BinaryDomainKind::kBundle, {binary_v3::BinaryCodec::kNone});
  auto restored = binary_v3::BinaryV3Archive::load(file.path());
  const auto& blockage = restored->design().constraintStorage().blockage(id);
  EXPECT_EQ(blockage.layer, restored->technology().findLayer("V1"));
  EXPECT_EQ(blockage.spacing, 17);
}

struct PackArchive
{
  TemporaryFile file{"pack", ".edb"};
  binary_v3::BinaryV3FileHeader header;
  std::vector<binary_v3::BinaryV3Chunk> chunks;

  explicit PackArchive(const ChipSession& session)
      : header(binary_v3::BinaryV3Archive::save(file.path(), session, binary_v3::BinaryDomainKind::kBundle,
                                               {binary_v3::BinaryCodec::kNone})),
        chunks(binary_v3::BinaryV3Reader(file.path()).load())
  {
  }

  std::vector<char>& bytes(binary_v3::BinaryV3ChunkType type)
  {
    for (auto& chunk : chunks) {
      if (chunk.entry.chunk_type == static_cast<uint32_t>(type)) return chunk.bytes;
    }
    throw std::runtime_error("missing pack in test archive");
  }

  std::unique_ptr<ChipSession> rewriteAndLoad() const
  {
    binary_v3::BinaryV3Writer::write(file.path(), binary_v3::BinaryDomainKind::kBundle, chunks,
                                     {binary_v3::BinaryCodec::kNone}, header.dep_tech_hash, header.dep_lib_hash);
    return binary_v3::BinaryV3Archive::load(file.path());
  }

  void expectRejected(std::string_view diagnostic) const
  {
    try {
      rewriteAndLoad();
      ADD_FAILURE() << "accepted invalid pack: " << diagnostic;
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(std::string_view{error.what()}, diagnostic);
    }
  }
};

TEST(DesignBinaryDatabaseArchiveTest, RejectsInvalidDrcSlicesAndSymbolsThenReloadsTheRepairedPack)
{
  using namespace binary_v3;
  ChipSession session;
  auto drc = std::make_unique<SignoffDrcPack>();
  const auto type = session.symbols().intern("spacing");
  const auto layer = session.symbols().intern("M1");
  drc->violations.push_back({.type = type, .net_indices = {-1}});
  drc->violations.push_back({.layer = layer, .net_indices = {0}});
  drc->violations.push_back({.type = type, .layer = layer, .required_size = 20, .is_routing = false});
  session.attachPack(std::move(drc));
  PackArchive archive(session);
  auto& bytes = archive.bytes(BinaryV3ChunkType::kPackDrcPod);
  const binary_v3::detail::ChunkView view(bytes);
  const auto header = view.at<DrcHeader>();
  const auto rows = view.table<DrcViolationPod>(header.violations);
  ASSERT_EQ(rows.size(), 3u);
  ASSERT_EQ(rows.back().net_first, 2u);
  ASSERT_EQ(rows.back().net_count, 0u);
  const auto offset = header.violations.offset + (rows.size() - 1) * header.violations.stride;
  const auto reject = [&](uint32_t DrcViolationPod::*field, uint32_t value) {
    auto invalid = rows.back();
    invalid.*field = value;
    std::memcpy(bytes.data() + offset, &invalid, sizeof(invalid));
    archive.expectRejected("invalid Binary v3 DRC index or symbol");
  };
  reject(&DrcViolationPod::net_first, 3);
  reject(&DrcViolationPod::net_count, 1);
  reject(&DrcViolationPod::type_sym, UINT32_MAX);
  reject(&DrcViolationPod::layer_sym, UINT32_MAX);

  std::memcpy(bytes.data() + offset, &rows.back(), sizeof(DrcViolationPod));
  const auto restored = archive.rewriteAndLoad();
  const auto* pack = restored->findPack<SignoffDrcPack>();
  ASSERT_NE(pack, nullptr);
  ASSERT_EQ(pack->violations.size(), 3u);
  EXPECT_EQ(pack->violations[0].layer, SymbolId::kInvalid);
  EXPECT_EQ(pack->violations[0].net_indices, std::vector<int32_t>{-1});
  EXPECT_EQ(pack->violations[1].type, SymbolId::kInvalid);
  EXPECT_EQ(pack->violations[1].net_indices, std::vector<int32_t>{0});
  const auto& last = pack->violations.back();
  EXPECT_TRUE(last.net_indices.empty());
  EXPECT_EQ(restored->symbols().view(last.type), "spacing");
  EXPECT_EQ(restored->symbols().view(last.layer), "M1");
  EXPECT_EQ(last.required_size, 20);
  EXPECT_FALSE(last.is_routing);
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsUnknownClockSchemaAndOversizedTablesBeforeRetry)
{
  ChipSession session;
  auto clock = std::make_unique<ClockTreePack>();
  clock->nodes.push_back({.node_id = 0, .flags = kClockNodeRoot});
  clock->nodes.push_back({.node_id = 1, .flags = kClockNodeSink});
  clock->timing.push_back({.node_id = 1, .flags = kClockTimingPredecessorValid, .predecessor_node = 0});
  session.attachPack(std::move(clock));
  PackArchive archive(session);
  auto& bytes = archive.bytes(binary_v3::BinaryV3ChunkType::kPackClockTreePod);
  const auto valid = binary_v3::detail::ChunkView(bytes).at<binary_v3::ClockTreeMetaRecord>();
  auto changed = valid;
  ++changed.schema_version;
  std::memcpy(bytes.data(), &changed, sizeof(changed));
  archive.expectRejected("unsupported Binary v3 clock tree schema");
  using Meta = binary_v3::ClockTreeMetaRecord;
  for (const auto field : {&Meta::node_count, &Meta::edge_count, &Meta::timing_count}) {
    changed = valid;
    changed.*field = uint64_t{UINT32_MAX} + 1;
    std::memcpy(bytes.data(), &changed, sizeof(changed));
    archive.expectRejected("invalid Binary v3 clock tree count");
  }
  std::memcpy(bytes.data(), &valid, sizeof(valid));
  const auto restored = archive.rewriteAndLoad();
  const auto* pack = restored->findPack<ClockTreePack>();
  ASSERT_NE(pack, nullptr);
  EXPECT_TRUE(pack->strings.empty());
  EXPECT_EQ(pack->nodes.size(), 2u);
  ASSERT_EQ(pack->timing.size(), 1u);
  EXPECT_EQ(pack->timing.front().predecessor_node, 0u);
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsUnserializablePacksWithoutReplacingAnExistingBundle)
{
  class ExtensionPack final : public DomainPack
  {
   public:
    explicit ExtensionPack(DomainPackKind kind) : _kind(kind) {}
    DomainPackKind kind() const noexcept override { return _kind; }

   private:
    void clearRecords() noexcept override {}
    DomainPackKind _kind;
  };

  using binary_v3::BinaryV3Archive;
  ChipSession session;
  const TemporaryFile file{"unsupported-pack", ".edb"};
  session.attachPack(std::make_unique<ClockTreePack>());
  BinaryV3Archive::save(file.path(), session);
  session.findPack<ClockTreePack>()->meta.schema_version = kClockTreeSchemaVersion + 1;
  EXPECT_THROW(BinaryV3Archive::save(file.path(), session), std::runtime_error);
  session.removePack(DomainPackKind::kClockTree);
  for (const auto kind : {DomainPackKind::kTiming, DomainPackKind::kPower, DomainPackKind::kParasitic,
                          DomainPackKind::kSignoff, DomainPackKind::kClockTree}) {
    SCOPED_TRACE(static_cast<uint16_t>(kind));
    session.attachPack(std::make_unique<ExtensionPack>(kind));
    EXPECT_THROW(BinaryV3Archive::save(file.path(), session), std::runtime_error);
    EXPECT_NE(session.removePack(kind), nullptr);
  }
  const auto original = BinaryV3Archive::load(file.path());
  ASSERT_NE(original->findPack<ClockTreePack>(), nullptr);
  EXPECT_EQ(original->findPack<ClockTreePack>()->meta.schema_version, kClockTreeSchemaVersion);
  session.attachPack(std::make_unique<SignoffDrcPack>());
  BinaryV3Archive::save(file.path(), session);
  const auto retried = BinaryV3Archive::load(file.path());
  EXPECT_NE(retried->findPack<SignoffDrcPack>(), nullptr);
  EXPECT_EQ(retried->findPack<ClockTreePack>(), nullptr);
}

TEST(DesignBinaryDatabaseArchiveTest, OwnerSpecialNetSnapshotsPreserveIdsAndCountersWithoutPrimitivePools)
{
  OwnerFixture fixture;
  auto clean = binary_v3::BinaryV3Archive::load(fixture.v3_baseline.path());
  auto& design = clean->design();
  auto& routing = design.routingStorage();
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  ASSERT_TRUE(routing.destroyNetShape(net, DesignNetShapeId{1}));
  const auto other = design.netlistStorage().createSpecialNet(DesignNet{.name = "VSS"});
  const auto m1 = TechRoutingLayerId{clean->technology().findLayer("M1").entity()};
  EXPECT_EQ(routing.appendNetShape(other, DesignNetRectangle{.layer = m1, .rectangle = {10, 20, 30, 40}}).value, 0u);
  const TemporaryFile native{"owner-specialnet-native", ".edb"};
  BinaryDatabaseExporter::saveDesign(native.path(), design);
  binary_detail::readBinaryFile(native.path(), binary_detail::BinaryDatabaseKind::kDesign,
      binary_detail::kDesignSchemaVersion, [&](std::istream& input, const binary_detail::BinaryFileHeader& header) {
    binary_detail::BinaryInputArchive archive(input, header.payload_size);
    DesignEntityMode mode{};
    SymbolTable::BulkData symbols;
    archive(mode, symbols.bytes, symbols.ranges);
    DesignRegistry::registry_type objects;
    binary_detail::readRegistrySnapshot<DesignEntity>(objects, archive, binary_detail::DesignBinaryComponents{});
    std::string version;
    archive(version);
    EXPECT_EQ(version, "5.8");
    EXPECT_EQ(archive.byteCount(), header.payload_size);
  });
  auto restored = BinaryDatabaseImporter::loadDesign(native.path(), clean->technology(), clean->library());
  const auto expect_ids = [&](DesignStore& loaded) {
    const auto records = loaded.routingStorage().netShapes(net);
    ASSERT_EQ(records.size(), 3u);
    EXPECT_EQ(records[0].id.value, 0u);
    EXPECT_EQ(records[1].id.value, 2u);
    EXPECT_EQ(records[2].id.value, 3u);
    EXPECT_EQ(loaded.routingStorage().netShapes(other).front().id.value, 0u);
    EXPECT_EQ(loaded.routingStorage().appendNetShape(net, DesignNetRectangle{.layer = m1, .rectangle = {10, 20, 30, 40}}).value, 4u);
    loaded.routingStorage().clearNetGeometry(net);
  };
  expect_ids(*restored);
  BinaryDatabaseExporter::saveDesign(native.path(), *restored);
  restored = BinaryDatabaseImporter::loadDesign(native.path(), clean->technology(), clean->library());
  EXPECT_EQ(restored->routingStorage().appendNetShape(net, DesignNetRectangle{.layer = m1, .rectangle = {10, 20, 30, 40}}).value, 5u);

  const TemporaryFile v3{"owner-specialnet-v3", ".edb"};
  binary_v3::BinaryV3Archive::save(v3.path(), *clean, binary_v3::BinaryDomainKind::kBundle,
                                 {binary_v3::BinaryCodec::kNone});
  auto loaded_v3 = binary_v3::BinaryV3Archive::load(v3.path());
  expect_ids(loaded_v3->design());
  binary_v3::BinaryV3Archive::save(v3.path(), *loaded_v3);
  loaded_v3 = binary_v3::BinaryV3Archive::load(v3.path());
  EXPECT_EQ(loaded_v3->design().routingStorage().appendNetShape(
                net, DesignNetRectangle{.layer = m1, .rectangle = {10, 20, 30, 40}}).value, 5u);
  const auto clone = binary_v3::BinaryV3Archive::clone(*clean);
  expect_ids(clone->design());

  using namespace binary_v3;
  using namespace binary_v3::detail;
  BinaryV3Reader reader(fixture.v3_baseline.path());
  const auto chunks = reader.load();
  for (const auto& chunk : chunks) {
    if (chunk.entry.chunk_type != static_cast<uint32_t>(BinaryV3ChunkType::kDesignGeometryPod)) continue;
    EXPECT_EQ(chunk.entry.schema_minor, kGeometryNetValuesMinor);
    const ChunkView view(chunk.bytes);
    const auto header = view.at<GeometryHeader>();
    const auto rows = view.table<GeometryPod>(header.records);
    ASSERT_EQ(rows.size(), 4u);
    for (std::size_t i = 0; i < rows.size(); ++i) {
      EXPECT_EQ(rows[i].id, i);
      EXPECT_EQ(rows[i].owner_id, net.packed());
      EXPECT_EQ(rows[i].owner_type, static_cast<uint8_t>(GeometryOwnerDomain::kDesignNet));
    }
    EXPECT_EQ(rows[0].flags, DesignNetGeometryFlag::kHasMask | DesignNetGeometryFlag::kHasShape);
    EXPECT_EQ(rows[1].point_count, 5u);
    EXPECT_EQ(rows[1].kind, static_cast<uint8_t>(GeometryShapeKind::kPolygon));
    EXPECT_EQ(rows[2].bbox.xl, 520);
    EXPECT_EQ(rows[2].bbox.yh, 980);
    ArchiveInput input(view.slice(header.archive));
    DesignRegistry::registry_type objects;
    using Owners = binary_detail::BinaryTypeList<DesignRoot, DesignInfo, DesignDieArea, DesignCoreArea,
        DesignNetGeometry, DesignVia, DesignNonDefaultRule, DesignNetRouteGuides, DesignNetTrackAssignments>;
    binary_detail::readRegistrySnapshot<DesignEntity>(objects, input.archive, Owners{});
    EXPECT_NO_THROW(input.finish());
  }
}

// Successful load is part of the contract. Only explicit diagnostics reject
// structurally readable snapshots with invalid business values.
void expectDiagnostic(const ChipSession& session)
{
  const TemporaryFile native{"diagnostic", ".edb"};
  const TemporaryFile v3{"diagnostic-v3", ".edb"};
  BinaryDatabaseExporter::saveDesign(native.path(), session.design());
  binary_v3::BinaryV3Archive::save(v3.path(), session);
  auto restored = BinaryDatabaseImporter::loadDesign(native.path(), session.technology(), session.library());
  auto bundle = binary_v3::BinaryV3Archive::load(v3.path());
  EXPECT_THROW(restored->validate(), std::runtime_error);
  EXPECT_THROW(bundle->design().validate(), std::runtime_error);
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsOutOfBoundsWireSlotDuringNativeAndV3Load)
{
  DesignFixture fixture;
  auto& design = fixture.design;
  const auto net = design.netlistStorage().findRegularNet("n1");
  const auto wire = design.routingStorage().wires(net).front();
  auto& stored = design.designRegistry().registry().get<DesignWire>(wire.entity());
  stored.order.front() = wireOrder(RoutePrimitiveKind::kSegment, static_cast<uint32_t>(stored.segments.size()));
  const TemporaryFile native{"bad-slot", ".edb"};
  const TemporaryFile v3{"bad-slot-v3", ".edb"};
  BinaryDatabaseExporter::saveDesign(native.path(), design);
  binary_v3::BinaryV3Archive::save(v3.path(), fixture.session);
  EXPECT_THROW(BinaryDatabaseImporter::loadDesign(native.path(), fixture.technology, fixture.library), std::invalid_argument);
  EXPECT_THROW(binary_v3::BinaryV3Archive::load(v3.path()), std::invalid_argument);
}

TEST(DesignBinaryDatabaseArchiveTest, RestoresFillOrderWithoutSortingOrRunningDiagnostics)
{
  OwnerFixture fixture;
  auto& fills = fixture.source.design.fillStorage();
  const auto last = fills.createFill(fills.fill(fixture.fill));
  const auto order = fills.fill(last).source_order;
  ASSERT_TRUE(fills.destroyFill(fixture.fill));
  const TemporaryFile native{"fill-order", ".edb"};
  BinaryDatabaseExporter::saveDesign(native.path(), fixture.source.design);
  auto restored = BinaryDatabaseImporter::loadDesign(native.path(), fixture.source.technology, fixture.source.library);
  auto& loaded = restored->fillStorage();
  const auto next = loaded.createFill(loaded.fill(last));
  EXPECT_EQ(loaded.fill(next).source_order, order + 1);
  EXPECT_NO_THROW(restored->validate());
}

TEST(DesignBinaryDatabaseArchiveTest, DiagnosesInvalidSpecialNetIdsOwnersCountersAndPayloads)
{
  OwnerFixture fixture;
  auto clean = binary_v3::BinaryV3Archive::load(fixture.v3_baseline.path());
  auto& design = clean->design();
  auto& objects = design.designRegistry().registry();
  const auto net = design.netlistStorage().findSpecialNet("VDD");
  const auto regular = design.netlistStorage().findRegularNet("n1");
  auto& geometry = objects.get<DesignNetGeometry>(net.entity());
  const auto original = geometry;
  geometry.shapes.front().id = DesignNetShapeId{};
  expectDiagnostic(*clean);
  geometry = original;
  geometry.shapes[1].id = geometry.shapes[0].id;
  expectDiagnostic(*clean);
  geometry = original;
  std::swap(geometry.shapes[0], geometry.shapes[1]);
  expectDiagnostic(*clean);
  geometry = original;
  geometry.next_shape_id = geometry.shapes.back().id.value;
  expectDiagnostic(*clean);
  geometry = original;
  std::get<DesignNetRectangle>(geometry.shapes.front().shape).mask = 0;
  expectDiagnostic(*clean);
  geometry = original;
  objects.emplace<DesignNetGeometry>(regular.entity(), original);
  expectDiagnostic(*clean);
  objects.remove<DesignNetGeometry>(regular.entity());
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsUnknownSpecialNetRecordVariant)
{
  std::ostringstream output(std::ios::binary);
  binary_detail::BinaryOutputArchive archive(output);
  archive(uint64_t{0}, uint8_t{3});
  archive.flush();
  std::istringstream input(output.str(), std::ios::binary);
  binary_detail::BinaryInputArchive decoder(input);
  DesignNetGeometryRecord record;
  EXPECT_THROW(decoder(record), std::runtime_error);
}

TEST(DesignBinaryDatabaseArchiveTest, PolygonValuesKeepThePointVectorEncoding)
{
  const std::vector<std::vector<Point>> previous{{{3, 4}, {-7, 9}, {5, -6}, {3, 4}},
                                                  {{20, 15}, {25, 15}, {24, 30}}};
  const std::vector<Polygon> polygons{Polygon{previous[0]}, Polygon{previous[1]}};
  const auto encode = [](const auto& value) {
    std::ostringstream output(std::ios::binary);
    binary_detail::BinaryOutputArchive archive(output);
    archive(value);
    archive.flush();
    return output.str();
  };
  const auto legacy_bytes = encode(previous);
  EXPECT_EQ(encode(polygons), legacy_bytes);
  std::istringstream input(legacy_bytes, std::ios::binary);
  binary_detail::BinaryInputArchive archive(input);
  std::vector<Polygon> restored;
  archive(restored);
  EXPECT_EQ(restored, polygons);
}

TEST(DesignBinaryDatabaseArchiveTest, DiagnosesInvalidGuideValuesInNativeAndV3Snapshots)
{
  DesignFixture fixture;
  const auto net = fixture.design.netlistStorage().findRegularNet("n1");
  const auto layer = TechRoutingLayerId{fixture.technology.findLayer("M1").entity()};
  fixture.design.guideStorage().replaceGuides(net, {{.box = {10, 20, 30, 40}, .layer = layer}});
  auto& guide = fixture.design.designRegistry().registry().get<DesignNetRouteGuides>(net.entity()).values.front();
  guide.flags = 1u << 31;
  expectDiagnostic(fixture.session);
}

TEST(DesignBinaryDatabaseArchiveTest, DiagnosesInvalidViaAndPinValuesInNativeAndV3Snapshots)
{
  OwnerFixture fixture;
  auto clean = binary_v3::BinaryV3Archive::load(fixture.v3_baseline.path());
  auto& clean_objects = clean->design().designRegistry().registry();
  auto& rectangle = clean_objects.get<DesignVia>(fixture.via.entity()).rectangles.front();
  const auto layer = rectangle.layer;
  rectangle.layer = {};
  expectDiagnostic(*clean);
  rectangle.layer = layer;
  clean_objects.get<DesignBlockPin>(fixture.block_pin.entity()).rectangles.front().flags |= 1u << 31;
  expectDiagnostic(*clean);
}

TEST(DesignBinaryDatabaseArchiveTest, RoundTripsDefSemanticsShapeRoutingAndIndexes)
{
  DesignFixture fixture;
  const TemporaryFile binary{"design", ".edb"};
  const TemporaryFile fixed{"design-fixed", ".edb"};
  const TemporaryFile transient{"design-transient", ".edb"};
  auto& source_netlist = fixture.design.netlistStorage();
  const auto source_regular = source_netlist.findRegularNet("n1");
  const std::vector<std::string> source_aliases{R"(\rtl_n1[0])", "n1", R"(\rtl_n1[0])"};
  ASSERT_TRUE(source_regular);
  source_netlist.setNetAliases(source_regular, DesignNetAliases{.names = source_aliases});
  const auto source_power = source_netlist.findSpecialNet("VDD");
  ASSERT_TRUE(source_power);
  source_netlist.addSpecialNetWildcard(source_power, "Y");
  const auto expected = test::makeDesignSemanticSnapshot(fixture.design);
  const auto expected_def = DefDesignExporter(fixture.design).exportText();
  const auto expected_statistics = fixture.design.routingStorage().routingStatistics();

  BinaryDatabaseExporter::saveDesign(binary.path(), fixture.design);
  const auto source_instance = source_netlist.findInstance("u1");
  const auto source_term_id = source_netlist.findInstanceTerm(source_instance, "A");
  ASSERT_TRUE(source_term_id);
  auto& source_registry = fixture.design.designRegistry().registry();
  auto& source_terms = source_registry.get<DesignInstanceTerms>(source_instance.entity());
  auto& source_term = source_registry.get<DesignInstanceTerm>(source_term_id.entity());
  const auto source_master_term = source_term.master_term;
  const auto ordinal = source_term.term_ordinal;
  EXPECT_EQ(source_term.instance, source_instance);
  EXPECT_EQ(source_terms.values.at(ordinal), source_term_id);
  source_term.term_ordinal = UINT16_MAX;
  BinaryDatabaseExporter::saveDesign(transient.path(), fixture.design);
  source_term.term_ordinal = ordinal;
  expectSameFile(binary.path(), transient.path());

  auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), fixture.technology, fixture.library);

  EXPECT_NO_THROW(restored->validate());
  EXPECT_EQ(test::makeDesignSemanticSnapshot(*restored), expected);
  EXPECT_EQ(DefDesignExporter(*restored).exportText(), expected_def);
  EXPECT_TRUE(restored->netlistStorage().findInstance("u1"));
  const auto restored_regular = restored->netlistStorage().findRegularNet("n1");
  EXPECT_EQ(restored_regular, source_regular);
  const auto* restored_aliases = restored->netlistStorage().netAliases(restored_regular);
  ASSERT_NE(restored_aliases, nullptr);
  EXPECT_EQ(restored_aliases->names, source_aliases);
  EXPECT_EQ(restored->netlistStorage().findSpecialNet("VDD"), source_power);
  const auto* wildcard = restored->netlistStorage().specialNetWildcard(source_power);
  ASSERT_NE(wildcard, nullptr);
  ASSERT_EQ(wildcard->selectors.size(), 1u);
  EXPECT_EQ(wildcard->selectors.front().term_name, "Y");
  EXPECT_EQ(restored->netlistStorage().resolvedInstanceTerms(source_power),
            source_netlist.resolvedInstanceTerms(source_power));
  EXPECT_EQ(restored->routingStorage().wires(restored_regular).size(), 1u);

  const auto restored_instance = restored->netlistStorage().findInstance("u1");
  const auto& restored_registry = std::as_const(restored->designRegistry().registry());
  const auto& restored_terms = restored_registry.get<const DesignInstanceTerms>(restored_instance.entity());
  EXPECT_EQ(restored_terms.values, source_terms.values);
  const auto restored_term_id = restored->netlistStorage().findInstanceTerm(restored_instance, "A");
  ASSERT_TRUE(restored_term_id);
  const auto& restored_term = restored->netlistStorage().instanceTerm(restored_term_id);
  EXPECT_EQ(restored_term.instance, restored_instance);
  EXPECT_EQ(restored_term.master_term, source_master_term);
  EXPECT_EQ(restored_term.term_ordinal, ordinal);
  EXPECT_NE(restored_registry.storage<DesignInstanceTerm>(), nullptr);
  EXPECT_TRUE(restored_registry.all_of<DesignInstanceTerm>(restored_term_id.entity()));

  const auto actual_statistics = restored->routingStorage().routingStatistics();
  EXPECT_EQ(actual_statistics.shapes.count, expected_statistics.shapes.count);
  EXPECT_EQ(actual_statistics.paths.count, expected_statistics.paths.count);
  EXPECT_EQ(actual_statistics.path_extras.count, expected_statistics.path_extras.count);
  EXPECT_EQ(actual_statistics.points.count, expected_statistics.points.count);
  EXPECT_EQ(actual_statistics.vias.count, expected_statistics.vias.count);
  EXPECT_EQ(actual_statistics.rectangles.count, expected_statistics.rectangles.count);

  BinaryDatabaseExporter::saveDesign(fixed.path(), *restored);
  expectSameFile(binary.path(), fixed.path());
}

TEST(DesignBinaryDatabaseArchiveTest, RoundTripsDeletedInstanceTermsAndReusedSlots)
{
  DesignFixture fixture;
  auto& netlist = fixture.design.netlistStorage();
  const auto master = netlist.instance(netlist.findInstance("u1")).master;
  const auto temporary = netlist.createInstance(DesignInstance{.name = "temporary", .master = master});
  const std::array deleted_terms{netlist.findInstanceTerm(temporary, "A"), netlist.findInstanceTerm(temporary, "Y")};
  ASSERT_TRUE(deleted_terms.front());
  ASSERT_TRUE(deleted_terms.back());
  ASSERT_TRUE(netlist.destroyInstance(temporary));
  for (const auto term : deleted_terms) {
    EXPECT_FALSE(netlist.contains(term));
  }

  const TemporaryFile binary{"design-deleted-terms", ".edb"};
  const TemporaryFile deleted_fixed{"design-deleted-terms-fixed", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), fixture.design);
  auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), fixture.technology, fixture.library);
  EXPECT_FALSE(restored->netlistStorage().findInstance("temporary"));
  for (const auto term : deleted_terms) {
    EXPECT_FALSE(restored->netlistStorage().contains(term));
  }
  BinaryDatabaseExporter::saveDesign(deleted_fixed.path(), *restored);
  expectSameFile(binary.path(), deleted_fixed.path());

  auto& restored_netlist = restored->netlistStorage();
  const auto restored_regular = restored_netlist.findRegularNet("n1");
  const auto replacement = restored_netlist.createInstance(DesignInstance{.name = "replacement", .master = master});
  const auto replacement_view = restored_netlist.instanceTerms(replacement);
  const std::vector<DesignInstanceTermId> replacement_terms{replacement_view.begin(), replacement_view.end()};
  ASSERT_EQ(replacement_terms.size(), deleted_terms.size());
  const auto replacement_term = restored_netlist.findInstanceTerm(replacement, "A");
  ASSERT_TRUE(replacement_term);

  DesignInstanceTermId reused_term;
  DesignInstanceTermId replaced_term;
  for (const auto term : replacement_terms) {
    for (const auto deleted : deleted_terms) {
      if (entt::to_entity(term.entity()) == entt::to_entity(deleted.entity())) {
        reused_term = term;
        replaced_term = deleted;
        break;
      }
    }
    if (reused_term) {
      break;
    }
  }
  ASSERT_TRUE(reused_term);
  EXPECT_NE(reused_term, replaced_term);
  EXPECT_NE(entt::to_version(reused_term.entity()), entt::to_version(replaced_term.entity()));
  for (const auto term : deleted_terms) {
    EXPECT_FALSE(restored_netlist.contains(term));
  }

  restored_netlist.connect(replacement_term, restored_regular);
  EXPECT_EQ(restored_netlist.instanceTerm(replacement_term).net, restored_regular);

  const TemporaryFile reused_binary{"design-reused-term-slots", ".edb"};
  const TemporaryFile reused_fixed{"design-reused-term-slots-fixed", ".edb"};
  BinaryDatabaseExporter::saveDesign(reused_binary.path(), *restored);
  auto round_tripped = BinaryDatabaseImporter::loadDesign(reused_binary.path(), fixture.technology, fixture.library);
  auto& round_tripped_netlist = round_tripped->netlistStorage();
  for (const auto term : deleted_terms) {
    EXPECT_FALSE(round_tripped_netlist.contains(term));
  }
  const auto round_tripped_replacement = round_tripped_netlist.findInstance("replacement");
  ASSERT_TRUE(round_tripped_replacement);
  const auto round_tripped_term = round_tripped_netlist.findInstanceTerm(round_tripped_replacement, "A");
  ASSERT_TRUE(round_tripped_term);
  EXPECT_EQ(round_tripped_term, replacement_term);
  EXPECT_EQ(entt::to_entity(round_tripped_term.entity()), entt::to_entity(replacement_term.entity()));
  EXPECT_EQ(entt::to_version(round_tripped_term.entity()), entt::to_version(replacement_term.entity()));
  EXPECT_EQ(round_tripped_netlist.instanceTerm(round_tripped_term).net, round_tripped_netlist.findRegularNet("n1"));
  for (const auto term : replacement_terms) {
    EXPECT_TRUE(round_tripped_netlist.contains(term));
    EXPECT_EQ(round_tripped_netlist.instanceTerm(term).instance, round_tripped_replacement);
  }

  BinaryDatabaseExporter::saveDesign(reused_fixed.path(), *round_tripped);
  expectSameFile(reused_binary.path(), reused_fixed.path());
}

TEST(DesignBinaryDatabaseArchiveTest, RoundTripsRouterGuidesTracksAndPinAccess)
{
  DesignFixture fixture;
  const auto layer = TechRoutingLayerId{fixture.technology.findLayer("M1").entity()};
  const auto net = fixture.design.netlistStorage().findRegularNet("n1");
  const auto instance = fixture.design.netlistStorage().findInstance("u1");
  const auto master = fixture.design.netlistStorage().instance(instance).master;
  const auto term = fixture.library.masterTermStorage().findMasterTerm(master, "A");
  const auto ports = fixture.library.masterPortStorage().masterPorts(term);
  ASSERT_FALSE(ports.empty());
  const auto pin = fixture.design.netlistStorage().findInstanceTerm(instance, term);
  const auto io_pin = fixture.design.netlistStorage().findBlockTerm("IN");
  ASSERT_TRUE(net);
  ASSERT_TRUE(instance);
  ASSERT_TRUE(pin);
  ASSERT_TRUE(io_pin);

  fixture.design.guideStorage().replaceGuides(
      net, {{.box = {0, 100, 900, 300}, .layer = layer, .flags = DesignRouteGuideFlag::kJumper}});
  fixture.design.guideStorage().replaceTrackAssignments(
      net, {{.layer = layer, .box = {0, 200, 900, 200}}});
  const auto candidate = DesignPinAccessPoint{
      .point = {10, 20},
      .layer = layer,
      .access_directions = DesignPinAccessDirection::kEast | DesignPinAccessDirection::kWest};
  fixture.design.pinAccessStorage().setMasterPortCandidateGroup(ports.front(), 0u, {candidate});
  fixture.design.pinAccessStorage().setInstancePinAccessGroup(instance, 0u);
  fixture.design.pinAccessStorage().setPreferredInstancePinAccess(
      pin, {{.master_port = ports.front(), .group_index = 0u, .point_index = 0u}});
  fixture.design.pinAccessStorage().setIoPinPortCandidateGroup(io_pin, 0u, 0u, {candidate});
  const auto bpin = fixture.design.netlistStorage().blockPins(io_pin).front();
  ASSERT_TRUE(fixture.design.designRegistry().registry().all_of<DesignBlockPin>(bpin.entity()));

  const TemporaryFile binary{"router-context", ".edb"};
  const TemporaryFile fixed{"router-context-fixed", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), fixture.design);
  auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), fixture.technology, fixture.library);

  const auto restored_guides = restored->guideStorage().guides(net);
  ASSERT_EQ(restored_guides.size(), 1u);
  EXPECT_EQ(restored_guides.front().box, (Rect{0, 100, 900, 300}));
  const auto restored_assignments = restored->guideStorage().trackAssignments(net);
  ASSERT_EQ(restored_assignments.size(), 1u);
  EXPECT_EQ(restored_assignments.front().box, (Rect{0, 200, 900, 200}));
  ASSERT_EQ(restored->pinAccessStorage().masterPortCandidateGroup(ports.front(), 0u).points.size(), 1u);
  EXPECT_EQ(restored->pinAccessStorage().masterPortCandidateGroup(ports.front(), 0u).points.front().point,
            (Point{10, 20}));
  EXPECT_EQ(restored->pinAccessStorage().instancePinAccessGroup(instance), 0u);
  ASSERT_EQ(restored->pinAccessStorage().preferredInstancePinAccess(pin).size(), 1u);
  EXPECT_EQ(restored->pinAccessStorage().preferredInstancePinAccess(pin).front().master_port, ports.front());
  ASSERT_EQ(restored->pinAccessStorage().ioPinPortCandidateGroup(io_pin, 0u, 0u).points.size(), 1u);
  ASSERT_EQ(restored->netlistStorage().blockPins(io_pin).size(), 1u);
  EXPECT_EQ(restored->netlistStorage().blockPins(io_pin).front(), bpin);
  EXPECT_EQ(restored->netlistStorage().blockPin(bpin).term, io_pin);
  ASSERT_TRUE(restored->designRegistry().registry().all_of<DesignBlockPinAccessGroups>(bpin.entity()));
  EXPECT_EQ(restored->pinAccessStorage().blockPinCandidateGroup(bpin, 0u).points.front().point, candidate.point);

  BinaryDatabaseExporter::saveDesign(fixed.path(), *restored);
  expectSameFile(binary.path(), fixed.path());
}

TEST(DesignBinaryDatabaseArchiveTest, DoesNotReviveDeletedInstanceTermIdsAfterRestore)
{
  DesignFixture fixture;
  auto& netlist = fixture.design.netlistStorage();
  const auto master = netlist.instance(netlist.findInstance("u1")).master;
  const auto temporary = netlist.createInstance(DesignInstance{.name = "temporary", .master = master});
  const auto deleted_term = netlist.findInstanceTerm(temporary, "A");
  ASSERT_TRUE(deleted_term);
  ASSERT_TRUE(netlist.destroyInstance(temporary));
  const TemporaryFile binary{"deleted-term-id", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), fixture.design);
  auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), fixture.technology, fixture.library);
  auto& restored_netlist = restored->netlistStorage();
  EXPECT_FALSE(restored_netlist.contains(deleted_term));
  const auto replacement = restored_netlist.createInstance(DesignInstance{.name = "replacement", .master = master});
  EXPECT_NE(restored_netlist.findInstanceTerm(replacement, "A"), deleted_term);
  EXPECT_FALSE(restored_netlist.contains(deleted_term));
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsTruncatedPayload)
{
  DesignFixture fixture;
  const TemporaryFile binary{"bound-design", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), fixture.design);
  std::filesystem::resize_file(binary.path(), std::filesystem::file_size(binary.path()) - 1u);
  EXPECT_THROW(BinaryDatabaseImporter::loadDesign(binary.path(), fixture.technology, fixture.library), std::runtime_error);
}

TEST(DesignBinaryDatabaseArchiveTest, RejectsLegacyDesignSchemas)
{
  TechStore technology;
  LibraryStore library{technology.techRegistry()};
  const TemporaryFile binary{"legacy-design-schema", ".edb"};
  constexpr uint32_t kEmbeddedInstanceTermSchemaVersion = 12u;
  constexpr uint32_t kBeforeNetAliasesSchemaVersion = 14u;
  for (const uint32_t schema_version : {6u, 7u, 8u, kEmbeddedInstanceTermSchemaVersion, kBeforeNetAliasesSchemaVersion,
                                       15u, 16u, 17u, 18u, 19u, 20u, 21u, 22u}) {
    binary_detail::BinaryFileHeader header;
    header.kind = binary_detail::BinaryDatabaseKind::kDesign;
    header.schema_version = schema_version;
    binary_detail::writeBinaryFile(binary.path(), header, [](std::ostream&) {});
    try {
      static_cast<void>(BinaryDatabaseImporter::loadDesign(binary.path(), technology, library));
      ADD_FAILURE() << "accepted legacy design schema " << schema_version;
    } catch (const std::runtime_error& error) {
      EXPECT_EQ(std::string_view{error.what()}, "unsupported binary database schema version");
    }
  }
}

class And2DesignArchiveTest : public testing::TestWithParam<test::And2Fixture>
{
};

TEST_P(And2DesignArchiveTest, BinaryFixedPoint)
{
  const auto& sample = GetParam();
  const auto lefs = sample.lefs();
  ChipSession source;
  LefTechImporter(source.technology()).import(lefs);
  LefLibraryImporter(source.technology(), source.library()).import(lefs);
  DefDesignImporter importer(source.design());
  importer.import(sample.root / "input/and2.def");
  ASSERT_TRUE(importer.diagnostics().empty());
  ASSERT_EQ(source.design().routingStorage().wireCount(), 1u);
  const auto expected = test::makeDesignSemanticSnapshot(source.design());
  const auto expected_def = DefDesignExporter(source.design()).exportText();

  const TemporaryFile binary{sample.name + "-design", ".edb"};
  const TemporaryFile fixed{sample.name + "-design-fixed", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), source.design());
  const auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), source.technology(), source.library());
  EXPECT_NO_THROW(restored->validate());
  test::expectAnd2Design(*restored, sample);
  EXPECT_EQ(test::makeDesignSemanticSnapshot(*restored), expected);
  EXPECT_EQ(DefDesignExporter(*restored).exportText(), expected_def);

  BinaryDatabaseExporter::saveDesign(fixed.path(), *restored);
  expectSameFile(binary.path(), fixed.path());
}

INSTANTIATE_TEST_SUITE_P(BundledArchive, And2DesignArchiveTest, testing::Values(test::kSky130And2, test::kIhpAnd2),
                         [](const testing::TestParamInfo<test::And2Fixture>& info) { return info.param.name; });

std::vector<std::string> orderedRouteShapeKeys(const DesignStore& design, DesignWireId wire_id)
{
  std::vector<std::string> keys;
  const auto& routing = design.routingStorage();
  const auto& wire = routing.wire(wire_id);
  routing.forEachShape(wire_id, [&](DesignRouteShapeId, const DesignRouteShape& shape, const DesignRouteShapeAttributes* attributes) {
    test::detail::SemanticKey key;
    test::detail::appendWireShapeSemantics(key, design, wire, shape, attributes);
    key.unsignedValue(attributes != nullptr);
    key.unsignedValue(shape.source_path);
    key.unsignedValue(shape.geometry.index());
    const auto append_point = [&](const DesignWirePoint& point) {
      key.point(point.position);
      key.unsignedValue(point.flags);
      key.signedValue(point.extension);
    };
    if (const auto* segment = std::get_if<DesignRouteSegment>(&shape.geometry)) {
      append_point(segment->begin);
      append_point(segment->end);
    } else if (const auto* placed_via = std::get_if<DesignRouteVia>(&shape.geometry)) {
      const auto& via = placed_via->via;
      append_point(placed_via->origin);
      key.text(test::detail::layerName(design, placed_via->exit_layer));
      key.unsignedValue(static_cast<bool>(via.tech_via));
      key.text(test::detail::viaName(design, via.tech_via, via.design_via));
      key.unsignedValue(static_cast<uint8_t>(via.orientation));
      key.unsignedValue(via.flags);
      key.unsignedValue(via.top_mask);
      key.unsignedValue(via.cut_mask);
      key.unsignedValue(via.bottom_mask);
      key.unsignedValue(via.rows);
      key.unsignedValue(via.columns);
      key.signedValue(via.step_x);
      key.signedValue(via.step_y);
    } else if (const auto* patch = std::get_if<DesignRoutePatch>(&shape.geometry)) {
      append_point(patch->anchor);
      key.rectangle(patch->rectangle);
    } else {
      append_point(std::get<DesignRoutePoint>(shape.geometry).point);
    }
    keys.push_back(key.str());
  });
  return keys;
}

struct RouteMotif
{
  const char* name;
  const char* def_file;
  std::size_t wires;
  std::size_t shapes;
  std::size_t vias;
  std::size_t rectangles;
};

void PrintTo(const RouteMotif& sample, std::ostream* output)
{
  *output << sample.name;
}

class RouteMotifDesignArchiveTest : public testing::TestWithParam<RouteMotif>
{
};

TEST_P(RouteMotifDesignArchiveTest, BinaryFixedPoint)
{
  const auto& sample = GetParam();
  const auto inputs = std::filesystem::path(ECCDB_FIXTURE_ROOT) / "synthetic/route-motifs/input";
  const auto lef = inputs / "tech.lef";
  ChipSession source;
  LefTechImporter(source.technology()).import(lef);
  LefLibraryImporter(source.technology(), source.library()).import(lef);
  DefDesignImporter importer(source.design());
  importer.import(inputs / sample.def_file);
  ASSERT_TRUE(importer.diagnostics().empty());

  const auto& source_routing = source.design().routingStorage();
  const auto expected_statistics = source_routing.routingStatistics();
  EXPECT_EQ(source_routing.wireCount(), sample.wires);
  EXPECT_EQ(expected_statistics.shapes.count, sample.shapes);
  EXPECT_EQ(expected_statistics.wire_shape_ids.count, sample.shapes);
  EXPECT_EQ(expected_statistics.vias.count, sample.vias);
  EXPECT_EQ(expected_statistics.rectangles.count, sample.rectangles);

  const TemporaryFile binary{sample.name, ".edb"};
  const TemporaryFile fixed{std::string(sample.name) + "-fixed", ".edb"};
  BinaryDatabaseExporter::saveDesign(binary.path(), source.design());
  const auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), source.technology(), source.library());
  EXPECT_NO_THROW(restored->validate());
  EXPECT_EQ(test::makeDesignSemanticSnapshot(*restored), test::makeDesignSemanticSnapshot(source.design()));
  EXPECT_EQ(DefDesignExporter(*restored).exportText(), DefDesignExporter(source.design()).exportText());

  const auto& restored_routing = restored->routingStorage();
  const auto actual_statistics = restored_routing.routingStatistics();
  EXPECT_EQ(restored_routing.wireCount(), source_routing.wireCount());
  EXPECT_EQ(actual_statistics.shapes.count, expected_statistics.shapes.count);
  EXPECT_EQ(actual_statistics.wire_shape_ids.count, expected_statistics.wire_shape_ids.count);
  EXPECT_EQ(actual_statistics.paths.count, expected_statistics.paths.count);
  EXPECT_EQ(actual_statistics.path_extras.count, expected_statistics.path_extras.count);
  EXPECT_EQ(actual_statistics.points.count, expected_statistics.points.count);
  EXPECT_EQ(actual_statistics.vias.count, expected_statistics.vias.count);
  EXPECT_EQ(actual_statistics.rectangles.count, expected_statistics.rectangles.count);

  const auto wires = source_routing.wiresInNetOrder();
  ASSERT_EQ(restored_routing.wiresInNetOrder(), wires);
  for (const auto wire_id : wires) {
    const auto& source_wire = source_routing.wire(wire_id);
    SCOPED_TRACE(test::detail::netName(source.design(), source_wire.net));
    EXPECT_EQ(restored_routing.wire(wire_id).net, source_wire.net);
    EXPECT_EQ(orderedRouteShapeKeys(*restored, wire_id), orderedRouteShapeKeys(source.design(), wire_id));
  }

  BinaryDatabaseExporter::saveDesign(fixed.path(), *restored);
  expectSameFile(binary.path(), fixed.path());
}

INSTANTIATE_TEST_SUITE_P(BundledArchive, RouteMotifDesignArchiveTest,
                         testing::Values(RouteMotif{"Branches", "branches.def", 1, 5, 2, 0},
                                         RouteMotif{"Patches", "patches.def", 2, 7, 1, 3}),
                         [](const testing::TestParamInfo<RouteMotif>& info) { return info.param.name; });

TEST(DesignBinaryDatabaseArchiveTest, LargeIspd19ShapeRoutingReachesByteExactFixedPoint)
{
  using Clock = std::chrono::steady_clock;
  const auto elapsedSeconds = [](Clock::time_point begin) {
    return std::chrono::duration<double>(Clock::now() - begin).count();
  };
  if (std::getenv("ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS") == nullptr) {
    GTEST_SKIP() << "set ECCDB_RUN_LARGE_DESIGN_BINARY_TESTS=1 to run the large Design binary archive test";
  }
  const char* root_value = std::getenv("ECCDB_ISPD19_ROOT");
  if (root_value == nullptr || *root_value == '\0') {
    GTEST_SKIP() << "set ECCDB_ISPD19_ROOT to the extracted ISPD 2019 benchmark root";
  }
  const std::filesystem::path root(root_value);
  const auto [lef, def] = test::ispd19Inputs(root);
  ASSERT_TRUE(std::filesystem::is_regular_file(lef)) << lef;
  ASSERT_TRUE(std::filesystem::is_regular_file(def)) << def;

  TechStore technology;
  LibraryStore library(technology.techRegistry());
  ASSERT_NO_THROW(LefTechImporter(technology).import(lef));
  ASSERT_NO_THROW(LefLibraryImporter(technology, library).import(lef));
  auto source = std::make_unique<DesignStore>(technology.techRegistry(), library.libraryRegistry());
  ASSERT_NO_THROW(DefDesignImporter(*source).import(def));

  const auto expected_statistics = source->routingStorage().routingStatistics();
  EXPECT_EQ(source->routingStorage().wireCount(), 895077u);
  EXPECT_GT(expected_statistics.shapes.count, 0u);
  EXPECT_EQ(expected_statistics.paths.count, 46978419u);
  EXPECT_EQ(expected_statistics.points.count, 74768813u);
  EXPECT_EQ(expected_statistics.vias.count, 14697732u);
  EXPECT_EQ(expected_statistics.rectangles.count, 4490293u);

  const TemporaryFile binary{"ispd19-test10-design", ".edb"};
  const TemporaryFile fixed{"ispd19-test10-design-fixed", ".edb"};
  const auto first_write_begin = Clock::now();
  BinaryDatabaseExporter::saveDesign(binary.path(), *source);
  const auto first_write_seconds = elapsedSeconds(first_write_begin);
  const auto archive_bytes = std::filesystem::file_size(binary.path());

  const auto read_begin = Clock::now();
  auto restored = BinaryDatabaseImporter::loadDesign(binary.path(), technology, library);
  const auto read_seconds = elapsedSeconds(read_begin);
  const auto actual_statistics = restored->routingStorage().routingStatistics();
  EXPECT_EQ(restored->routingStorage().wireCount(), source->routingStorage().wireCount());
  EXPECT_EQ(restored->netlistStorage().instanceCount(), source->netlistStorage().instanceCount());
  EXPECT_EQ(restored->netlistStorage().instanceTermCount(), source->netlistStorage().instanceTermCount());
  EXPECT_EQ(restored->netlistStorage().netCount(), source->netlistStorage().netCount());
  EXPECT_EQ(actual_statistics.shapes.count, expected_statistics.shapes.count);
  EXPECT_EQ(actual_statistics.paths.count, expected_statistics.paths.count);
  EXPECT_EQ(actual_statistics.path_extras.count, expected_statistics.path_extras.count);
  EXPECT_EQ(actual_statistics.points.count, expected_statistics.points.count);
  EXPECT_EQ(actual_statistics.vias.count, expected_statistics.vias.count);
  EXPECT_EQ(actual_statistics.rectangles.count, expected_statistics.rectangles.count);

  const auto fixed_write_begin = Clock::now();
  BinaryDatabaseExporter::saveDesign(fixed.path(), *restored);
  const auto fixed_write_seconds = elapsedSeconds(fixed_write_begin);
  const auto compare_begin = Clock::now();
  expectSameFile(binary.path(), fixed.path());
  const auto compare_seconds = elapsedSeconds(compare_begin);
  std::cout << "[Design binary] archive_bytes=" << archive_bytes << " first_write_seconds=" << first_write_seconds
            << " read_seconds=" << read_seconds << " fixed_write_seconds=" << fixed_write_seconds
            << " compare_seconds=" << compare_seconds << '\n';
}

}  // namespace
}  // namespace eccdb

#pragma once

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include "DesignSemanticSnapshot.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "tech/TechStore.h"

namespace eccdb::test {

struct And2Fixture
{
  struct LayerRule
  {
    std::string layer;
    int width;
    int spacing;
  };

  std::string name;
  std::filesystem::path root;
  std::string master;
  std::string site;
  std::string power;
  std::string ground;
  std::vector<std::string> supply_layers;
  unsigned width;
  unsigned height;
  std::vector<LayerRule> rules;

  std::vector<std::filesystem::path> lefs() const { return {root / "input/tech.lef", root / "input/and2.lef"}; }
};

inline void PrintTo(const And2Fixture& sample, std::ostream* output)
{
  *output << sample.name;
}

inline const And2Fixture kSky130And2{
    "Sky130HD", std::filesystem::path(ECCDB_FIXTURE_ROOT) / "pdk-derived/sky130hd", "sky130_fd_sc_hd__and2_1", "unithd", "VPWR", "VGND",
    {"li1", "met1"}, 2300, 2720,
    {{"li1", 340, 260}, {"met1", 280, 210}, {"met2", 300, 230}}};

inline const And2Fixture kIhpAnd2{
    "IhpSg13g2", std::filesystem::path(ECCDB_FIXTURE_ROOT) / "pdk-derived/ihp-sg13g2", "sg13g2_and2_1", "CoreSite", "VDD", "VSS",
    {"Metal1"}, 2400, 3780,
    {{"Metal1", 320, 240}, {"Metal2", 400, 300}}};

inline void expectAnd2Library(const TechStore& technology, const LibraryStore& library, const And2Fixture& sample,
                              const std::string& expected_geometry)
{
  std::vector<std::string> rows;
  const auto collect = [&](const std::string& owner, const auto& clause) {
    EXPECT_TRUE(clause.geometry.polygons.empty());
    EXPECT_FALSE(clause.geometry.rects.empty());
    for (const auto& rect : clause.geometry.rects) {
      std::ostringstream row;
      row << owner << ' ' << technology.layerInfo(clause.layer).name << ' ' << rect.ll_x << ' ' << rect.ll_y << ' ' << rect.ur_x
          << ' ' << rect.ur_y << '\n';
      rows.push_back(row.str());
    }
  };
  const auto& masters = library.cellMasterStorage();
  const auto master = masters.findCellMaster(sample.master);
  ASSERT_TRUE(master);
  const auto& cell = masters.cellMaster(master);
  EXPECT_EQ(cell.type, LibraryCellMasterType::kCore);
  EXPECT_EQ(cell.width, sample.width);
  EXPECT_EQ(cell.height, sample.height);
  ASSERT_TRUE(cell.site);
  EXPECT_EQ(*cell.site, library.siteStorage().findSite(sample.site));
  EXPECT_EQ(cell.terms.size(), 5u);
  const auto local = technology.findLayer(sample.rules.front().layer);
  ASSERT_TRUE(local);
  ASSERT_TRUE(masters.hasObs(master));
  const auto& obs = masters.obs(master).layer_clauses;
  ASSERT_EQ(obs.size(), 1u);
  EXPECT_EQ(obs.front().layer, local);
  collect("OBS", obs.front());

  const auto& terms = library.masterTermStorage();
  for (const auto* name : {"A", "B", "X", sample.power.c_str(), sample.ground.c_str()}) {
    SCOPED_TRACE(name);
    const auto id = terms.findMasterTerm(master, name);
    ASSERT_TRUE(id);
    const auto& term = terms.masterTerm(id);
    const bool supply = name == sample.power || name == sample.ground;
    if (supply) {
      EXPECT_EQ(term.direction, LibraryMasterTermDirection::kInOut);
      EXPECT_EQ(term.use, name == sample.power ? LibraryMasterTermUse::kPower : LibraryMasterTermUse::kGround);
      EXPECT_EQ(term.shape, LibraryMasterTermShape::kAbutment);
    } else {
      EXPECT_EQ(term.use, LibraryMasterTermUse::kSignal);
      EXPECT_EQ(term.direction, term.name == "X" ? LibraryMasterTermDirection::kOutput : LibraryMasterTermDirection::kInput);
    }
    ASSERT_EQ(term.ports.size(), supply ? sample.supply_layers.size() : 1u);
    for (std::size_t index = 0; index < term.ports.size(); ++index) {
      const auto& clauses = library.masterPortStorage().masterPort(term.ports[index]).layer_clauses;
      ASSERT_EQ(clauses.size(), 1u);
      EXPECT_EQ(clauses.front().layer, supply ? technology.findLayer(sample.supply_layers[index]) : local);
      collect("PIN " + term.name + " " + std::to_string(index), clauses.front());
    }
  }
  std::sort(rows.begin(), rows.end());
  std::string geometry;
  for (const auto& row : rows) {
    geometry += row;
  }
  EXPECT_EQ(geometry, expected_geometry);
}

inline void expectAnd2Design(const DesignStore& design, const And2Fixture& sample)
{
  const auto& nets = design.netlistStorage();
  EXPECT_EQ(nets.instanceCount(), 2u);
  EXPECT_EQ(nets.blockTermCount(), 3u);
  EXPECT_EQ(nets.regularNets().size(), 4u);
  EXPECT_EQ(nets.specialNets().size(), 2u);
  const auto link = nets.findRegularNet("link");
  const auto vdd = nets.findSpecialNet("VDD");
  const auto vss = nets.findSpecialNet("VSS");
  ASSERT_TRUE(link);
  ASSERT_TRUE(vdd);
  ASSERT_TRUE(vss);
  for (const auto* name : {"u0", "u1"}) {
    const auto id = nets.findInstance(name);
    ASSERT_TRUE(id);
    const auto& instance = nets.instance(id);
    const bool driver = instance.name == "u0";
    EXPECT_EQ(detail::masterName(design, instance.master), sample.master);
    EXPECT_EQ(instance.orientation, driver ? DesignOrientation::kN : DesignOrientation::kFN);
    EXPECT_EQ(instance.placement_status, driver ? DesignPlacementStatus::kFixed : DesignPlacementStatus::kPlaced);
    const auto signal = nets.findInstanceTerm(id, driver ? "X" : "A");
    const auto power = nets.findInstanceTerm(id, sample.power);
    const auto ground = nets.findInstanceTerm(id, sample.ground);
    ASSERT_TRUE(signal);
    ASSERT_TRUE(power);
    ASSERT_TRUE(ground);
    EXPECT_EQ(nets.instanceTerm(signal).net, link);
    EXPECT_EQ(nets.specialNetForInstanceTerm(power), vdd);
    EXPECT_EQ(nets.specialNetForInstanceTerm(ground), vss);
  }
  const auto rule_id = nets.net(link).design_non_default_rule;
  ASSERT_TRUE(rule_id);
  const auto& rule = design.routingStorage().nonDefaultRule(rule_id);
  EXPECT_EQ(rule.name, "WIDE");
  EXPECT_NE(rule.flags & DesignNonDefaultRuleFlag::kHardSpacing, 0u);
  ASSERT_EQ(rule.layer_rules.size(), sample.rules.size());
  for (std::size_t index = 0; index < sample.rules.size(); ++index) {
    const auto& layer = rule.layer_rules[index];
    EXPECT_EQ(detail::layerName(design, layer.layer), sample.rules[index].layer);
    EXPECT_EQ(layer.width, sample.rules[index].width);
    EXPECT_EQ(layer.spacing, sample.rules[index].spacing);
    EXPECT_NE(layer.flags & DesignNdrLayerRuleFlag::kHasSpacing, 0u);
  }
}

}

// SPDX-License-Identifier: MulanPSL-2.0

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

#include "ACAntennaRule.hpp"
#include "ACModel.hpp"
#include "ACViolation.hpp"
#include "ACViolationType.hpp"
#include "adapters/imj/antenna/AntennaGraph.hpp"
#include "adapters/imj/antenna/AntennaKernel.hpp"

namespace {

void configureModel(imj::ACModel& model)
{
  model.get_micron_dbu() = 1000;

  imj::ACAntennaRule rule;
  rule.layer_name = "M1";
  rule.layer_order = 0;
  rule.is_routing = true;
  rule.area_ratio = 2.0;
  model.get_rule_list().push_back(std::move(rule));
  imj::AntennaKernel::initializeRuleIndex(model);
}

imj::AntennaGraphInput makeGraph(int64_t width_dbu)
{
  imj::AntennaGraphInput input;
  input.net_name = "antenna_kernel_test";

  imj::AntennaGraphNode gate;
  gate.id = 0;
  gate.gate_area = 1.0;
  input.nodes.push_back(gate);

  imj::AntennaGraphNode conductor;
  conductor.id = 1;
  conductor.is_conductor = true;
  conductor.is_routing = true;
  conductor.shapes.push_back({.layer_order = 0, .rectangle = {.ll_x = 0, .ll_y = 0, .ur_x = width_dbu, .ur_y = 1000}});
  input.nodes.push_back(std::move(conductor));
  input.edges.push_back({.first = 0, .second = 1, .time = 0});
  return input;
}

bool expectPass()
{
  imj::ACModel model;
  configureModel(model);
  std::vector<imj::ACViolation> violations;
  imj::AntennaKernel::checkNet(model, makeGraph(1000), violations);
  if (!violations.empty()) {
    std::cerr << "expected one-square-micron conductor to pass a 2.0 PAR rule\n";
    return false;
  }
  return true;
}

bool expectViolation()
{
  imj::ACModel model;
  configureModel(model);
  std::vector<imj::ACViolation> violations;
  imj::AntennaKernel::checkNet(model, makeGraph(3000), violations);
  if (violations.size() != 1u || violations.front().type != imj::ACViolationType::kAntennaPar
      || violations.front().layer_name != "M1") {
    std::cerr << "expected three-square-micron conductor to emit one M1 PAR violation\n";
    return false;
  }

  constexpr double kTolerance = 1.0e-12;
  const auto& violation = violations.front();
  if (std::abs(violation.ratio - 3.0) > kTolerance || std::abs(violation.threshold - 2.0) > kTolerance
      || std::abs(violation.lx) > kTolerance || std::abs(violation.ly) > kTolerance
      || std::abs(violation.hx - 3.0) > kTolerance || std::abs(violation.hy - 1.0) > kTolerance) {
    std::cerr << "unexpected violation geometry or ratio: ratio=" << violation.ratio << " threshold=" << violation.threshold
              << " bbox=(" << violation.lx << ',' << violation.ly << ',' << violation.hx << ',' << violation.hy << ")\n";
    return false;
  }
  return true;
}

bool expectRulelessContributions()
{
  imj::ACModel model;
  model.get_micron_dbu() = 1000;
  imj::ACAntennaRule metal;
  metal.layer_name = "M2";
  metal.layer_order = 2;
  metal.is_routing = true;
  metal.thickness_um = 0.25;
  metal.cum_area_ratio = 2.0;
  metal.cum_side_area_ratio = 2.0;
  imj::ACAntennaRule cut;
  cut.layer_name = "V2";
  cut.layer_order = 3;
  cut.is_routing = false;
  cut.cum_area_ratio = 1.5;
  model.get_rule_list() = {metal, cut};
  imj::AntennaKernel::initializeRuleIndex(model);
  model.get_thickness_by_order()[0] = 0.5;

  auto input = makeGraph(2000);
  input.nodes[1].declared_area = 0.25;
  for (int time = 1; time <= 3; ++time) {
    const bool is_cut = time != 2;
    imj::AntennaGraphNode node;
    node.id = time + 1;
    node.time = time;
    node.is_conductor = true;
    node.is_routing = !is_cut;
    node.is_cut = is_cut;
    node.shapes.push_back({.layer_order = time, .rectangle = {.ll_x = 0, .ll_y = 0, .ur_x = 1000, .ur_y = 1000}});
    input.edges.push_back({.first = time, .second = node.id, .time = time});
    input.nodes.push_back(std::move(node));
  }
  // An isolated conductor on a ruleless layer should not increment the no-gate count.
  auto isolated = input.nodes[1];
  isolated.id = static_cast<int>(input.nodes.size());
  isolated.shapes.front().rectangle = {.ll_x = 4000, .ll_y = 0, .ur_x = 5000, .ur_y = 1000};
  input.nodes.push_back(std::move(isolated));

  std::vector<imj::ACViolation> violations;
  imj::AntennaKernel::checkNet(model, input, violations);
  using Type = imj::ACViolationType;
  if (violations.size() != 3 || violations[0].type != Type::kAntennaCar || violations[0].ratio != 3.25
      || violations[1].type != Type::kAntennaCsr || violations[1].ratio != 4.0
      || violations[2].type != Type::kAntennaCutCar || violations[2].ratio != 2.0
      || model.get_comps_without_gate().load() != 0) {
    std::cerr << "unexpected cumulative metal, sidewall or cut area from ruleless layers\n";
    return false;
  }
  return true;
}

}  // namespace

int main()
{
  return expectPass() && expectViolation() && expectRulelessContributions() ? 0 : 1;
}

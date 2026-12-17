#include "ParasiticFixture.hpp"
// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

#include "RcTreeAnalyzer.hpp"

using namespace ista;
namespace {
void near(double actual, double expected, const char* message)
{
  if (!std::isfinite(actual) || std::abs(actual - expected) > 1e-10 * std::max(1., std::abs(expected)))
    throw std::runtime_error(message);
}
void resistor(ParasiticNet& net, const std::string& from, const std::string& to, double resistance)
{
  ParasiticResistor edge;
  edge.set_source_node(from);
  edge.set_sink_node(to);
  edge.set_resistance(resistance);
  net.resistors().push_back(ista::fixtureResistor(net,edge));
}
void cycleAndReroot()
{
  Database db;
  PinCapacitanceCalculator pins(db);
  RcTreeAnalyzer rc(db, pins);
  ParasiticNet net;
  net.set_net_name("tree");
  ista::fixtureNodes(net)["r"].set_capacitance(.1);
  ista::fixtureNodes(net)["a"].set_capacitance(.2);
  ista::fixtureNodes(net)["b"].set_capacitance(.3);
  ista::fixtureNodes(net)["unconnected"].set_capacitance(9.);
  resistor(net, "r", "a", 100.);
  resistor(net, "a", "b", 200.);
  // A loop and a parallel edge must keep the same first-edge DFS tree.
  resistor(net, "r", "b", 999.);
  resistor(net, "r", "a", 777.);
  for (auto mode : {AnalysisType::kMax, AnalysisType::kMin}) {
    for (auto edge : {TransType::kRise, TransType::kFall}) {
      std::string root = "r";
      rc.analyze(net, root, mode, edge);
      near(rc.load("tree", mode, edge, "r"), .6, "root subtree load");
      near(rc.load("tree", mode, edge, "a"), .5, "child subtree load");
      near(rc.delay("tree", mode, edge, "a").value(), .05, "Elmore a");
      near(rc.delay("tree", mode, edge, "b").value(), .11, "Elmore b");
      // C*delay: b=.033, a=.043; beta(a)=.0043, beta(b)=.0109.
      near(rc.impulse("tree", mode, edge, "a").value(), .0061, "second moment a");
      near(rc.impulse("tree", mode, edge, "b").value(), .0097, "second moment b");
      if (rc.delay("tree", mode, edge, "unconnected") || rc.impulse("absent", mode, edge, "r"))
        throw std::runtime_error("missing RC value became valid");
      std::vector<ista::RcNodeId> names;
      std::vector<int32_t> parents;
      std::vector<double> resistances, caps;
      rc.buildTree(net, root, mode, edge, names, parents, resistances, caps);
      if (names != std::vector<ista::RcNodeId>{net.pinNode("r"),net.pinNode("a"),net.pinNode("b")} || parents != std::vector<int32_t>{-1, 0, 1})
        throw std::runtime_error("rooted traversal changed");
      near(resistances.at(2), .2, "Arnoldi resistance units");
      near(caps.at(2), .3, "Arnoldi capacitance");
      root = "b";
      rc.analyze(net, root, mode, edge);
      near(rc.load("tree", mode, edge, "b"), .6, "reroot load");
      near(rc.delay("tree", mode, edge, "r").value(), .07, "reroot delay");
      root = "r";
      rc.analyze(net, root, mode, edge);
      near(rc.delay("tree", mode, edge, "b").value(), .11, "restored root delay");
    }
  }
  ista::fixtureNodes(net)["b"].set_capacitance(.6);
  rc.clear();
  std::string root = "r";
  rc.analyze(net, root, AnalysisType::kMax, TransType::kRise);
  near(rc.load("tree", AnalysisType::kMax, TransType::kRise, root), .9, "clear did not refresh changed capacitance");
  near(rc.delay("tree", AnalysisType::kMax, TransType::kRise, "b").value(), .2, "changed capacitance delay");
}
void disconnectedInternalNodes()
{
  Database db;
  PinCapacitanceCalculator pins(db);
  RcTreeAnalyzer rc(db, pins);
  auto& logical = db.network().nets()["net"];
  logical.set_pin_name_list({"r", "a"});
  logical.set_load_pin_list({"a"});
  ParasiticNet net;
  net.set_net_name("net");
  net.set_lumped_capacitance(9.);
  ista::fixtureNodes(net)["r"].set_capacitance(.1);
  ista::fixtureNodes(net)["a"].set_capacitance(.2);
  near(rc.wireCapacitance(net), 9., "lumped wire load lost D_NET total");
  resistor(net, "r", "a", 100.);
  if (rc.hasIncompleteNetwork(net, "r"))
    throw std::runtime_error("connected RC tree rejected");
  ista::fixtureNodes(net)["island"].set_capacitance(.3);
  rc.clear();
  if (!rc.hasIncompleteNetwork(net, "r"))
    throw std::runtime_error("unreachable capacitor ignored");
  near(rc.wireCapacitance(net), .6, "detailed wire load ignored isolated CAP or used D_NET");
  near(rc.balancedDelay(net, "r", "a", AnalysisType::kMax, TransType::kRise), .06, "balanced delay used wrong wire load");
  resistor(net, "island", "other", 100.);
  rc.clear();
  if (!rc.hasIncompleteNetwork(net, "r"))
    throw std::runtime_error("floating resistor branch ignored");
}

void orderedBranches()
{
  Database db;
  PinCapacitanceCalculator pins(db);
  RcTreeAnalyzer rc(db, pins);
  ParasiticNet net;
  net.set_net_name("branches");
  ista::fixtureNodes(net)["a"].set_capacitance(1e16);
  ista::fixtureNodes(net)["b"].set_capacitance(1.);
  ista::fixtureNodes(net)["c"].set_capacitance(1.);
  resistor(net, "r", "a", 1e-16);
  resistor(net, "r", "b", 100.);
  resistor(net, "r", "c", 200.);
  std::string root = "r";
  rc.analyze(net, root, AnalysisType::kMax, TransType::kRise);
  // Original recursive DFS accumulates children in resistor-list order. Adding
  // the two small branches before the large branch changes the final double.
  if (rc.load("branches", AnalysisType::kMax, TransType::kRise, root) != ((0. + 1e16) + 1.) + 1.)
    throw std::runtime_error("sibling summation order changed");
  near(rc.delay("branches", AnalysisType::kMax, TransType::kRise, "b").value(), .1, "branch b delay");
  near(rc.delay("branches", AnalysisType::kMax, TransType::kRise, "c").value(), .2, "branch c delay");
  std::vector<ista::RcNodeId> names;
  std::vector<int32_t> parents;
  std::vector<double> resistance, capacitance;
  rc.buildTree(net, root, AnalysisType::kMax, TransType::kRise, names, parents, resistance, capacitance);
  if (names != std::vector<ista::RcNodeId>{net.pinNode("r"),net.pinNode("a"),net.pinNode("b"),net.pinNode("c")} || parents != std::vector<int32_t>{-1, 0, 0, 0})
    throw std::runtime_error("branch traversal order changed");
}
void independentLaneRoots()
{
  Database db;
  PinCapacitanceCalculator pins(db);
  RcTreeAnalyzer rc(db, pins);
  ParasiticNet net;
  net.set_net_name("lane_roots");
  ista::fixtureNodes(net)["r"].set_capacitance(.1);
  ista::fixtureNodes(net)["a"].set_capacitance(.2);
  ista::fixtureNodes(net)["b"].set_capacitance(.3);
  resistor(net, "r", "a", 100.);
  resistor(net, "a", "b", 200.);
  rc.analyze(net, "r", AnalysisType::kMax, TransType::kRise);
  rc.analyze(net, "b", AnalysisType::kMin, TransType::kFall);
  near(rc.delay("lane_roots", AnalysisType::kMax, TransType::kRise, "b").value(), .11, "other lane changed retained root");
  near(rc.delay("lane_roots", AnalysisType::kMin, TransType::kFall, "r").value(), .07, "new lane root wrong");
  // A third root changes the current node ordering again; both earlier lanes
  // must continue to resolve their own immutable indices.
  rc.analyze(net, "a", AnalysisType::kMax, TransType::kFall);
  near(rc.load("lane_roots", AnalysisType::kMax, TransType::kRise, "a"), .5, "old lane index invalidated");
  near(rc.load("lane_roots", AnalysisType::kMin, TransType::kFall, "a"), .3, "reverse lane index invalidated");
  rc.analyze(net, "r", AnalysisType::kMax, TransType::kRise);
  near(rc.delay("lane_roots", AnalysisType::kMax, TransType::kRise, "b").value(), .11, "cached lane query changed");
  if (rc.delay("lane_roots", AnalysisType::kMin, TransType::kRise, "r"))
    throw std::runtime_error("uncomputed lane became present");
  rc.clear();
  if (rc.delay("lane_roots", AnalysisType::kMax, TransType::kRise, "b"))
    throw std::runtime_error("clear retained indexed RC timing");
}
void deepTree()
{
  Database db;
  PinCapacitanceCalculator pins(db);
  RcTreeAnalyzer rc(db, pins);
  ParasiticNet net;
  net.set_net_name("deep");
  constexpr int count = 50000;
  std::string previous;
  for (int index = 0; index < count; ++index) {
    const auto name = std::to_string(index);
    ista::fixtureNodes(net)[name].set_capacitance(.001);
    if (index)
      resistor(net, previous, name, 1.);
    previous = name;
  }
  std::string root = "0";
  rc.analyze(net, root, AnalysisType::kMax, TransType::kRise);
  near(rc.load("deep", AnalysisType::kMax, TransType::kRise, root), 50., "deep tree load");
  near(rc.delay("deep", AnalysisType::kMax, TransType::kRise, previous).value(), (count - 1.) * count / 2. * 1e-6, "deep tree Elmore delay");
}
}  // namespace
int main(int argc, char** argv)
{
  if (argc > 1 && std::string(argv[1]) == "deep")
    deepTree();
  else {
    cycleAndReroot();
    disconnectedInternalNodes();
    orderedBranches();
    independentLaneRoots();
  }
}

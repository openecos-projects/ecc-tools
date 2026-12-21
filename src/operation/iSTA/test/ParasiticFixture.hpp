// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include "parasitics/Parasitics.hpp"
namespace ista {
// Test-only convenience for hand-written electrical fixtures. Production nets
// have no name-indexed editing API; all numeric calculations use the same model.
inline RcNodeId fixtureNode(ParasiticNet& net, const std::string& name) {
  auto id=net.pinNode(name);
  if(id==kRcGround) { id=net.addNode(); net.bindPin(id,name); }
  return id;
}
struct FixtureNode {
  ParasiticNet& net;
  std::string name;
  void set_capacitance(double cap) { net.setGroundCapacitance(fixtureNode(net,name),cap); }
  double get_capacitance() const { auto id=net.pinNode(name); return id==kRcGround?0.:net.nodeCapacitances().at(id); }
};
struct FixtureNodes {
  ParasiticNet& net;
  FixtureNode operator[](const std::string& name) { fixtureNode(net,name); return {net,name}; }
  FixtureNode at(const std::string& name) { if(net.pinNode(name)==kRcGround) throw std::out_of_range(name); return {net,name}; }
  void erase(const std::string& name) { const auto id=net.pinNode(name); if(id==kRcGround) return; std::erase_if(net.resistors(),[&](auto edge){return edge.u==id||edge.v==id;}); net.removeIsolatedNode(id); }
  bool contains(const std::string& name) const { return net.pinNode(name)!=kRcGround; }
  std::size_t size() const { return net.node_count(); }
};
inline FixtureNodes fixtureNodes(ParasiticNet& net) { return {net}; }
struct ParasiticResistor { // Input notation for tests, never persistent storage.
  std::string u,v;
  double r=0.;
  void set_source_node(const std::string& name) {u=name;}
  void set_sink_node(const std::string& name) {v=name;}
  void set_resistance(double value) {r=value;}
};
inline ResistorEdge fixtureResistor(ParasiticNet& net, const ParasiticResistor& edge) {
  auto u=fixtureNode(net,edge.u),v=fixtureNode(net,edge.v); return {u,v,edge.r};
}
}

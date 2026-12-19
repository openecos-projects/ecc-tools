// SPDX-License-Identifier: MulanPSL-2.0
#include <bit>
#include <limits>
#include <stdexcept>
#include "PathTracer.hpp"
#include "ReportPathSelector.hpp"
using namespace ista;
static void require(bool ok) { if (!ok) throw std::runtime_error("compact path regression"); }
static void same(TimingPathPoint& a, TimingPathPoint& b) {
  require(a.get_pin_name() == b.get_pin_name() && a.get_instance_name() == b.get_instance_name()
      && a.get_cell_name() == b.get_cell_name() && a.get_net_name() == b.get_net_name()
      && a.get_arc_name() == b.get_arc_name() && a.get_source_pin() == b.get_source_pin() && a.get_sink_pin() == b.get_sink_pin());
  require(a.get_arc_type() == b.get_arc_type() && a.get_trans_type() == b.get_trans_type()
      && a.rcFailed() == b.rcFailed() && a.rcNonbounding() == b.rcNonbounding());
  require(std::bit_cast<uint64_t>(a.get_arrival()) == std::bit_cast<uint64_t>(b.get_arrival())
      && std::bit_cast<uint64_t>(a.get_required()) == std::bit_cast<uint64_t>(b.get_required())
      && std::bit_cast<uint64_t>(a.get_slack()) == std::bit_cast<uint64_t>(b.get_slack())
      && std::bit_cast<uint64_t>(a.get_arc_delay()) == std::bit_cast<uint64_t>(b.get_arc_delay()));
}
int main() {
  auto names = std::make_shared<StringTable>();
  auto store = std::make_shared<TimingPathStorage>(names);
  TimingPathNode root;
  root.names[TimingPathNode::kPin] = names->intern("source");
  root.transition = TransType::kFall;
  const auto prefix = store->append(root);
  require(store->append(root) == prefix);
  TimingPathNode node;
  for (std::size_t i = 0; i < node.names.size(); ++i) node.names[i] = names->intern("name" + std::to_string(i));
  node.predecessor = prefix; node.transition = TransType::kRise; node.arc_type = ArcType::kNet;
  node.arrival = std::bit_cast<double>(uint64_t{0x7ff8000000000042});
  node.required = -0.; node.slack = -std::numeric_limits<double>::infinity(); node.arc_delay = 1.25;
  node.flags = TimingPathNode::kDerivedArc | TimingPathNode::kRcFailed | TimingPathNode::kRcNonbounding;
  const auto tail = store->append(node);
  TimingPath path; path.setTrace(store, tail);
  require(path.firstPointTransition() == TransType::kFall && path.materializedPointCount() == 0);
  TimingPathPoint expected;
  expected.set_pin_name("name0"); expected.set_instance_name("name1"); expected.set_cell_name("name2"); expected.set_net_name("name3");
  expected.set_source_pin("name4"); expected.set_sink_pin("name5"); expected.set_arc_name("name6:name4->name5");
  expected.set_arc_type(node.arc_type); expected.set_trans_type(node.transition); expected.set_arrival(node.arrival);
  expected.set_required(-0.); expected.set_slack(node.slack); expected.set_arc_delay(1.25); expected.setRcFailed(true); expected.setRcNonbounding(true);
  auto frozen = path.get_point_list(); same(expected, frozen.back());
  path.releasePointList(); require(path.materializedPointCount() == 0);
  // A later selection with changed live values must not modify an earlier path.
  node.arrival = 4.; node.flags = 0;
  TimingPath other; other.setTrace(store, store->append(node));
  require(store->size() == 3 && other.traceTail() != tail);
  for (int i = 0; i < 5000; ++i) { node.slack = i; store->append(node); }
  store->seal(); names.reset(); store.reset();
  auto copy = path; auto moved = std::move(copy);
  same(frozen.back(), moved.get_point_list().back());
  require(other.get_point_list().back().get_arc_name() == "name6");
  // Existing materialized and compact paths must have exactly the same total
  // report order, including equal scalar keys, shared prefixes and NaNs.
  std::vector<TimingPath> compact(4), eager(4);
  auto storage = path.traceStorage();
  for (int i = 0; i < 4; ++i) {
    node.arrival = i == 2 ? std::numeric_limits<double>::quiet_NaN() : i;
    node.transition = i == 1 ? TransType::kFall : TransType::kRise;
    compact[i].setTrace(storage, i == 3 ? prefix : storage->append(node));
    eager[i].set_point_list(storage->expand(compact[i].traceTail()));
  }
  for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) {
    const bool reference = ReportPathSelector::less({"g", &eager[i]}, {"g", &eager[j]});
    require(reference == ReportPathSelector::less({"g", &compact[i]}, {"g", &compact[j]}));
    require(reference == ReportPathSelector::less({"g", &compact[i]}, {"g", &eager[j]}));
    require(reference == ReportPathSelector::less({"g", &eager[i]}, {"g", &compact[j]}));
    require(compact[i].materializedPointCount() == 0 && compact[j].materializedPointCount() == 0);
  }
  moved.get_point_list().clear();
  require(moved.get_point_list().empty() && !moved.firstPointTransition());
  moved.releasePointList(); same(frozen.back(), moved.get_point_list().back());
  moved.set_point_list({}); require(moved.get_point_list().empty());
  // Real tracer snapshots survive subsequent propagation-state changes and
  // destruction of both the database and tracer before lazy expansion.
  TimingPath before, after;
  {
    Database db;
    for (const auto* name : {"a", "b"}) {
      db.network().pins()[name].set_net_name(db.strings(), "net");
      auto& state = db.graph().points()[name].get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise]["tag"];
      state.set_start_point(db.strings(), "a"); state.set_path_state_tag(db.strings(), "tag"); state.set_trans_type(TransType::kRise); state.set_arrival(1.);
    }
    Arc arc; arc.set_source_pin(db.strings(), "a"); arc.set_sink_pin(db.strings(), "b"); arc.set_owner_name(db.strings(), "net"); arc.deriveArcName(); arc.set_type(ArcType::kNet);
    db.graph().arcs().push_back(arc);
    auto& state = db.graph().points()["b"].get_path_state_map()[AnalysisType::kMax][PathSourceType::kInput][TransType::kRise]["tag"];
    state.set_predecessor(db.strings(), "a"); state.set_predecessor_path_state_tag(db.strings(), "tag");
    state.set_predecessor_trans_type(TransType::kRise); state.set_predecessor_arc_idx(0); state.set_predecessor_arc_delay(.25);
    PathTracer tracer(db); PathCheck check;
    PathEnd end(std::cref(state), check, 2., 1.);
    before = tracer.buildTimingPath("b", AnalysisType::kMax, PathSourceType::kInput, end);
    state.set_arrival(1.5); state.set_predecessor_arc_delay(.75);
    after = tracer.buildTimingPath("b", AnalysisType::kMax, PathSourceType::kInput, end);
    require(before.materializedPointCount() == 0 && after.materializedPointCount() == 0);
  }
  require(before.get_point_list().size() == 2 && before.get_point_list().back().get_arc_name() == "net:a->b");
  require(before.get_point_list().back().get_arrival() == 1. && before.get_point_list().back().get_arc_delay() == .25);
  require(after.get_point_list().back().get_arrival() == 1.5 && after.get_point_list().back().get_arc_delay() == .75);
}

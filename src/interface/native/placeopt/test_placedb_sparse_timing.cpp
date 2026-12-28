// SPDX-License-Identifier: MulanPSL-2.0
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <variant>
#include <vector>

#include "PlaceDB.h"
#include "PlaceDBTiming.h"
#include "TimingData.hpp"

namespace {

using ista::SparseTimingCheck;
using ista::SparseTimingEdge;
using ista::SparseTimingRuleKind;
using ista::SparseTimingState;
using ista::TimingData;
using ista::TimingNetArcData;
using ista::TimingPinData;
using python_interface::PlaceDB;
using python_interface::PlaceDBTiming;

struct Fixture
{
  PlaceDB geometry;
  TimingData snapshot;
};

Fixture makeConnectedBase()
{
  Fixture f;
  f.geometry.node_names = {"u_buf", "out_y"};
  f.geometry.net_names = {"n_out"};
  f.geometry.pin_names = {"u_buf:Y", "out_y"};
  f.geometry.pin2net_map = {0, 0};

  f.snapshot.schema_version = 3;
  f.snapshot.clock_names = {"clk"};

  TimingPinData drv;
  drv.name = "u_buf:Y";
  drv.net_name = "n_out";
  drv.instance_name = "u_buf";
  drv.is_port = false;

  TimingPinData out;
  out.name = "out_y";
  out.net_name = "n_out";
  out.is_port = true;

  f.snapshot.pins = {drv, out};
  f.snapshot.start_points = {"u_buf:Y"};
  f.snapshot.end_points = {"out_y"};
  f.snapshot.net_arcs = {TimingNetArcData{"u_buf:Y", "out_y"}};

  auto& sparse = f.snapshot.sparse;
  sparse.enabled = true;
  sparse.early = false;
  sparse.domains = {"clk", ""};
  sparse.tags = {"L\x1fclk 0 -1"};
  sparse.launch_tags = {"clk 0 -1"};
  sparse.reference_pin_cap = {{0.01, 0.01}, {0.02, 0.02}};

  SparseTimingState s_drv;
  s_drv.pin = "u_buf:Y";
  s_drv.domain = 0;
  s_drv.tag = 0;
  s_drv.launch_tag = 0;
  s_drv.source_type = 2;
  s_drv.level = 0;
  s_drv.slew_group = 0;
  s_drv.valid = {true, true};
  s_drv.seed = {true, true};
  s_drv.reference = {100.0, 100.0, 20.0, 20.0};

  SparseTimingState s_out;
  s_out.pin = "out_y";
  s_out.domain = 0;
  s_out.tag = 0;
  s_out.launch_tag = 0;
  s_out.source_type = 2;
  s_out.level = 1;
  s_out.slew_group = 1;
  s_out.valid = {true, true};
  s_out.seed = {false, false};
  s_out.reference = {120.0, 120.0, 25.0, 25.0};

  sparse.states = {s_drv, s_out};
  sparse.net_edges = {SparseTimingEdge{0, 0, 1, 9}};
  sparse.net_threshold_adjustments = {{0.0, 0.0, 1.0, 1.0}};

  for (int tr = 0; tr < 2; ++tr) {
    SparseTimingCheck chk;
    chk.state = 1;
    chk.capture_domain = 0;
    chk.endpoint_arc = -1;
    chk.transition = tr;
    chk.kind = SparseTimingRuleKind::kNormal;
    chk.valid = true;
    chk.intercept_ps = 4000.0;
    chk.reference_required_ps = 4000.0;
    sparse.checks.push_back(chk);
  }
  return f;
}

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("test_placedb_sparse_timing failed: " + msg);
  }
}

void expectMissingEndpointThrow(const Fixture& f, const std::string& expected_pin)
{
  bool threw = false;
  try {
    (void) PlaceDBTiming::build(f.snapshot, f.geometry, nullptr);
  } catch (const std::runtime_error& err) {
    const std::string what = err.what();
    require(what.find("sparse constrained endpoint missing from placement: " + expected_pin) != std::string::npos,
            "unexpected error message for " + expected_pin + ": " + what);
    threw = true;
  }
  require(threw, "expected fail-closed throw for missing connected endpoint: " + expected_pin);
}

void testFloatingSinglePinInoutPortSkipped()
{
  Fixture f = makeConnectedBase();
  TimingPinData analog;
  analog.name = "analog_io_0";
  analog.net_name = "analog_io_0";
  analog.is_port = true;
  f.snapshot.pins.push_back(analog);
  f.snapshot.end_points.push_back("analog_io_0");
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_analog;
  s_analog.pin = "analog_io_0";
  s_analog.domain = 0;
  s_analog.tag = 0;
  s_analog.launch_tag = 0;
  s_analog.source_type = 1;
  s_analog.level = 0;
  s_analog.slew_group = 2;
  s_analog.valid = {true, true};
  s_analog.seed = {true, true};
  s_analog.reference = {6000.0, 6000.0, 50.0, 50.0};
  const int32_t analog_state = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_analog);

  for (int tr = 0; tr < 2; ++tr) {
    SparseTimingCheck chk;
    chk.state = analog_state;
    chk.capture_domain = 0;
    chk.endpoint_arc = -1;
    chk.transition = tr;
    chk.kind = SparseTimingRuleKind::kMulticycle;
    chk.valid = true;
    chk.intercept_ps = 34000.0;
    chk.reference_required_ps = 34000.0;
    f.snapshot.sparse.checks.push_back(chk);
  }

  const PlaceDBTiming timing = PlaceDBTiming::build(f.snapshot, f.geometry, nullptr);
  require(timing.timing_sparse.present, "sparse view should be present");
  require(timing.timing_sparse.excluded_unconnected_states == 1, "expected 1 excluded unconnected state");
  require(timing.timing_sparse.excluded_unconnected_checks == 2, "expected 2 excluded floating IO checks");
  const auto& check_index = std::get<std::vector<int64_t>>(timing.timing_sparse.array("check_index").values);
  require(check_index.size() == 2 * 7, "connected endpoint checks must be preserved");
  bool found_diag = false;
  for (const auto& d : timing.timing_diagnostics) {
    if (d.find("Excluded 2 sparse timing check(s) on 1 floating/unconnected primary IO endpoint(s)") != std::string::npos
        && d.find("analog_io_0") != std::string::npos) {
      found_diag = true;
      break;
    }
  }
  require(found_diag, "expected informative diagnostic for excluded floating IO endpoint checks");
}

void testFloatingNetlessOutputPortSkipped()
{
  Fixture f = makeConnectedBase();
  TimingPinData floating;
  floating.name = "floating_out";
  floating.net_name = "";
  floating.is_port = true;
  f.snapshot.pins.push_back(floating);
  f.snapshot.end_points.push_back("floating_out");
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_float;
  s_float.pin = "floating_out";
  s_float.domain = 0;
  s_float.tag = 0;
  s_float.launch_tag = 0;
  s_float.source_type = 1;
  s_float.valid = {true, false};
  s_float.seed = {true, false};
  const int32_t float_state = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_float);

  SparseTimingCheck chk;
  chk.state = float_state;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  const PlaceDBTiming timing = PlaceDBTiming::build(f.snapshot, f.geometry, nullptr);
  require(timing.timing_sparse.excluded_unconnected_checks == 1, "expected 1 excluded netless IO check");
}

void testMissingConnectedOutputPortFailsClosed()
{
  Fixture f = makeConnectedBase();
  TimingPinData drv;
  drv.name = "u_drv:Y";
  drv.net_name = "n_driven";
  drv.instance_name = "u_drv";
  drv.is_port = false;
  TimingPinData driven_out;
  driven_out.name = "driven_out";
  driven_out.net_name = "n_driven";
  driven_out.is_port = true;
  f.snapshot.pins.push_back(drv);
  f.snapshot.pins.push_back(driven_out);
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_out;
  s_out.pin = "driven_out";
  s_out.domain = 0;
  s_out.tag = 0;
  s_out.launch_tag = 0;
  s_out.source_type = 2;
  s_out.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_out);

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "driven_out");
}

void testMissingFeedthroughOutputPortFailsClosed()
{
  Fixture f = makeConnectedBase();
  TimingPinData ft_in;
  ft_in.name = "ft_in";
  ft_in.net_name = "n_ft";
  ft_in.is_port = true;
  TimingPinData ft_out;
  ft_out.name = "ft_out";
  ft_out.net_name = "n_ft";
  ft_out.is_port = true;
  f.snapshot.pins.push_back(ft_in);
  f.snapshot.pins.push_back(ft_out);
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_out;
  s_out.pin = "ft_out";
  s_out.domain = 0;
  s_out.tag = 0;
  s_out.launch_tag = 0;
  s_out.source_type = 1;
  s_out.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_out);

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "ft_out");
}

void testMissingIncomingEdgePortFailsClosed()
{
  Fixture f = makeConnectedBase();
  TimingPinData arc_port;
  arc_port.name = "arc_fed_port";
  arc_port.net_name = "arc_fed_port";
  arc_port.is_port = true;
  f.snapshot.pins.push_back(arc_port);
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});
  f.snapshot.net_arcs.push_back(TimingNetArcData{"u_buf:Y", "arc_fed_port"});

  SparseTimingState s_port;
  s_port.pin = "arc_fed_port";
  s_port.domain = 0;
  s_port.tag = 0;
  s_port.launch_tag = 0;
  s_port.source_type = 2;
  s_port.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_port);
  f.snapshot.sparse.net_edges.push_back(SparseTimingEdge{1, 0, state_id, 1});
  f.snapshot.sparse.net_threshold_adjustments.push_back({0.0, 0.0, 1.0, 1.0});

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "arc_fed_port");
}

void testMissingInternalCellEndpointFailsClosed()
{
  Fixture f = makeConnectedBase();
  TimingPinData ff_d;
  ff_d.name = "ff0:D";
  ff_d.net_name = "";
  ff_d.instance_name = "ff0";
  ff_d.is_port = false;
  f.snapshot.pins.push_back(ff_d);
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_ff;
  s_ff.pin = "ff0:D";
  s_ff.domain = 0;
  s_ff.tag = 0;
  s_ff.launch_tag = 0;
  s_ff.source_type = 2;
  s_ff.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_ff);

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "ff0:D");
}

void testMissingCheckArcPortFailsClosed()
{
  Fixture f = makeConnectedBase();
  TimingPinData check_port;
  check_port.name = "check_arc_port";
  check_port.net_name = "";
  check_port.is_port = true;
  f.snapshot.pins.push_back(check_port);
  f.snapshot.sparse.reference_pin_cap.push_back({0.0, 0.0});

  SparseTimingState s_port;
  s_port.pin = "check_arc_port";
  s_port.domain = 0;
  s_port.tag = 0;
  s_port.launch_tag = 0;
  s_port.source_type = 1;
  s_port.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_port);

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = 0;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "check_arc_port");
}

void testMissingUnknownPinFailsClosed()
{
  Fixture f = makeConnectedBase();
  SparseTimingState s_ghost;
  s_ghost.pin = "ghost_pin";
  s_ghost.domain = 0;
  s_ghost.tag = 0;
  s_ghost.launch_tag = 0;
  s_ghost.source_type = 1;
  s_ghost.valid = {true, false};
  const int32_t state_id = static_cast<int32_t>(f.snapshot.sparse.states.size());
  f.snapshot.sparse.states.push_back(s_ghost);

  SparseTimingCheck chk;
  chk.state = state_id;
  chk.capture_domain = 0;
  chk.endpoint_arc = -1;
  chk.transition = 0;
  chk.valid = true;
  f.snapshot.sparse.checks.push_back(chk);

  expectMissingEndpointThrow(f, "ghost_pin");
}

}  // namespace

int main()
{
  testFloatingSinglePinInoutPortSkipped();
  testFloatingNetlessOutputPortSkipped();
  testMissingConnectedOutputPortFailsClosed();
  testMissingFeedthroughOutputPortFailsClosed();
  testMissingIncomingEdgePortFailsClosed();
  testMissingInternalCellEndpointFailsClosed();
  testMissingCheckArcPortFailsClosed();
  testMissingUnknownPinFailsClosed();
  std::cout << "test_placedb_sparse_timing: all 8 assertions passed\n";
  return 0;
}

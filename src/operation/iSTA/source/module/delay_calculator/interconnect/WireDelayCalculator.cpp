// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "WireDelayCalculator.hpp"

#include <cmath>
#include <limits>
#include <optional>
#include <string>

#include "Logger.hpp"

namespace ista {

void WireDelayCalculator::markFailed(Arc& arc, AnalysisType analysis, TransType edge)
{
  if (!arc.rcFailed(analysis, edge)) {
    STALOG.warn(Loc::current(), "RC receiver crossing failed: ", arc.get_source_pin(_database.strings()), " -> ", arc.get_sink_pin(_database.strings()),
                analysis == AnalysisType::kMin ? " min " : " max ", edge == TransType::kRise ? "rise" : "fall",
                "; nonbounding RC fallback: zero delay and source slew; timing path retained");
  }
  arc.setRcFailed(analysis, edge);
}

double WireDelayCalculator::calcNetArcSlew(Arc& arc, AnalysisType analysis_type, TransType trans_type, double input_slew)
{
  Database& database = _database;
  if (!database.parasitics().nets().contains(arc.get_owner_name(database.strings()))) {
    const auto source = database.network().pins().find(arc.get_source_pin(_database.strings()));
    // Without a wire model, propagate the port waveform directly. A disabled
    // bidirectional load does not supply a physical source voltage domain.
    if (source != database.network().pins().end() && source->second.get_is_port())
      return input_slew;
  }
  if (_rc.hasDisabledDriver(arc.get_owner_name(database.strings()), arc.get_source_pin(database.strings()))) {
    double unused_delay = 0., slew = input_slew;
    _threshold.adjustSignalLevel(arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings()), analysis_type, trans_type, unused_delay, slew);
    return slew;
  }
  if (database.parasitics().nets().count(arc.get_owner_name(database.strings())) > 0) {
    return calcParasiticSlew(arc, analysis_type, trans_type, input_slew);
  }
  return input_slew;
}

double WireDelayCalculator::calcParasiticSlew(Arc& arc, AnalysisType analysis_type, TransType trans_type, double input_slew)
{
  Database& database = _database;
  ParasiticNet& parasitic_net = database.parasitics().nets()[arc.get_owner_name(database.strings())];
  if (_rc.hasIncompleteNetwork(parasitic_net, arc.get_source_pin(database.strings()))) {
    double unused_delay = 0., slew = input_slew;
    _threshold.adjustSignalLevel(arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings()), analysis_type, trans_type, unused_delay, slew);
    return slew;
  }
  std::string source_node_name = _rc.nodeName(parasitic_net, arc.get_source_pin(database.strings()));
  std::string sink_node_name = _rc.nodeName(parasitic_net, arc.get_sink_pin(database.strings()));
  if (source_node_name.empty() || sink_node_name.empty()) {
    return input_slew;
  }

  if (_arnoldi.loadFailed(arc, analysis_type, trans_type, input_slew) || _dmp.loadFailed(arc, analysis_type, trans_type, input_slew)) {
    markFailed(arc, analysis_type, trans_type);
    return input_slew;  // Propagate a flagged fallback, preserving the source slew.
  }
  std::optional<double> cached_load_slew = _arnoldi.loadSlew(arc, analysis_type, trans_type, input_slew);
  if (cached_load_slew) {
    return *cached_load_slew;
  }
  cached_load_slew = _dmp.loadSlew(arc, analysis_type, trans_type, input_slew);
  if (cached_load_slew) {
    return *cached_load_slew;
  }
  std::optional<double> input_port_slew = _input_port.slew(parasitic_net, source_node_name, sink_node_name, analysis_type, trans_type, input_slew);
  if (input_port_slew) {
    return *input_port_slew;
  }
  if (_input_port.loadFailed(parasitic_net, source_node_name, sink_node_name, analysis_type, trans_type, input_slew)) {
    markFailed(arc, analysis_type, trans_type);
    return input_slew;
  }

  _rc.analyze(parasitic_net, source_node_name, analysis_type, trans_type);
  auto cached_impulse = _rc.impulse(parasitic_net.get_net_name(), analysis_type, trans_type, sink_node_name);
  if (!cached_impulse)
    return input_slew;
  double impulse = *cached_impulse;
  double output_slew = std::sqrt(input_slew * input_slew + impulse);
  if (input_slew < 0.0) {
    return -output_slew;
  }
  return output_slew;
}

double WireDelayCalculator::calcNetArcDelay(Arc& arc)
{
  return calcNetArcDelay(arc, AnalysisType::kMax, TransType::kRise);
}

double WireDelayCalculator::calcNetArcDelay(Arc& arc, AnalysisType analysis_type, TransType trans_type)
{
  return calcNetArcDelay(arc, analysis_type, trans_type, std::numeric_limits<double>::quiet_NaN());
}

double WireDelayCalculator::calcNetArcDelay(Arc& arc, AnalysisType analysis_type, TransType trans_type, double input_slew)
{
  Database& database = _database;
  if (database.parasitics().nets().count(arc.get_owner_name(database.strings())) > 0) {
    return calcParasiticDelay(arc, analysis_type, trans_type, input_slew);
  }
  const auto source = database.network().pins().find(arc.get_source_pin(database.strings()));
  if (source != database.network().pins().end() && source->second.get_is_port())
    return 0.;
  if (_rc.hasDisabledDriver(arc.get_owner_name(database.strings()), arc.get_source_pin(database.strings()))) {
    double delay = 0., slew = input_slew;
    _threshold.adjustSignalLevel(arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings()), analysis_type, trans_type, delay, slew);
    return delay;
  }
  return 0.0;
}

double WireDelayCalculator::calcParasiticDelay(Arc& arc)
{
  return calcParasiticDelay(arc, AnalysisType::kMax, TransType::kRise);
}

double WireDelayCalculator::calcParasiticDelay(Arc& arc, AnalysisType analysis_type, TransType trans_type)
{
  return calcParasiticDelay(arc, analysis_type, trans_type, std::numeric_limits<double>::quiet_NaN());
}

double WireDelayCalculator::calcParasiticDelay(Arc& arc, AnalysisType analysis_type, TransType trans_type, double input_slew)
{
  auto observed = [&](double delay, bool applied) {
    if (std::isfinite(input_slew))
      arc.recordRcUse(analysis_type, trans_type, applied && std::isfinite(delay));
    return delay;
  };
  Database& database = _database;
  ParasiticNet& parasitic_net = database.parasitics().nets()[arc.get_owner_name(database.strings())];
  if (_rc.hasDisabledDriver(arc.get_owner_name(database.strings()), arc.get_source_pin(database.strings()))
      || _rc.hasIncompleteNetwork(parasitic_net, arc.get_source_pin(database.strings()))) {
    double delay = _rc.balancedDelay(parasitic_net, arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings()), analysis_type, trans_type);
    double slew = input_slew;
    _threshold.adjustSignalLevel(arc.get_source_pin(_database.strings()), arc.get_sink_pin(_database.strings()), analysis_type, trans_type, delay, slew);
    return observed(delay, false);
  }

  std::string source_node_name = _rc.nodeName(parasitic_net, arc.get_source_pin(database.strings()));
  std::string sink_node_name = _rc.nodeName(parasitic_net, arc.get_sink_pin(database.strings()));
  if (source_node_name.empty() || sink_node_name.empty()) {
    double source_capacitance = _rc.nodeCapacitance(parasitic_net, arc.get_source_pin(_database.strings()));
    double sink_capacitance = _rc.nodeCapacitance(parasitic_net, arc.get_sink_pin(_database.strings()));
    double resistance = _rc.totalResistance(parasitic_net);
    return observed(resistance * (source_capacitance + sink_capacitance) * 0.5 * 1E-3, false);
  }

  if (_arnoldi.loadFailed(arc, analysis_type, trans_type, input_slew) || _dmp.loadFailed(arc, analysis_type, trans_type, input_slew)) {
    markFailed(arc, analysis_type, trans_type);
    return 0.;  // Nonbounding placeholder; retain the failure state on the arc.
  }
  std::optional<double> cached_wire_delay = _arnoldi.wireDelay(arc, analysis_type, trans_type, input_slew);
  if (cached_wire_delay) {
    return observed(*cached_wire_delay, true);
  }
  cached_wire_delay = _dmp.wireDelay(arc, analysis_type, trans_type, input_slew);
  if (cached_wire_delay) {
    return observed(*cached_wire_delay, true);
  }
  std::optional<double> input_port_delay = _input_port.delay(parasitic_net, source_node_name, sink_node_name, analysis_type, trans_type, input_slew);
  if (input_port_delay) {
    return observed(*input_port_delay, true);
  }
  if (_input_port.loadFailed(parasitic_net, source_node_name, sink_node_name, analysis_type, trans_type, input_slew)) {
    markFailed(arc, analysis_type, trans_type);
    return 0.;
  }

  _rc.analyze(parasitic_net, source_node_name, analysis_type, trans_type);
  const auto delay = _rc.delay(parasitic_net.get_net_name(), analysis_type, trans_type, sink_node_name);
  return observed(delay.value_or(0.0), delay.has_value());
}

}  // namespace ista

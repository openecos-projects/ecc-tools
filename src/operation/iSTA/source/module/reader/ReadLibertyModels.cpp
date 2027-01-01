// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <utility>

#include "EarlyDelayCoverage.hpp"
#include "Lib.hh"
#include "ReadLiberty.hpp"
#include "liberty/LibertyLibrary.hpp"

namespace ista {
namespace {
bool mergeChecks(std::vector<TimingCheckArc>& late, std::vector<TimingCheckArc>& early)
{
  EarlyCheckCoverage covered;
  std::erase_if(early, [&](auto& arc) {
    if (!isEarlyCheckType(arc.get_check_type()))
      return true;
    std::erase_if(arc.get_timing_arc_list(), [](auto& variant) {
      auto& tables = variant.get_check_table_map();
      for (auto tr : {TransType::kRise, TransType::kFall, TransType::kNone})
        if (tables.contains(tr) && tables.at(tr).get_value_list().empty())
          tables.erase(tr);
      return tables.empty();
    });
    const auto mask = checkTransitionMask(arc);
    if (!mask)
      return true;
    arc.set_from_min_corner(true);
    for (const auto& variant : arc.get_timing_arc_list())
      covered.add(arc, variant);
    return false;
  });
  if (early.empty())
    return false;
  std::erase_if(late, [&](auto& arc) {
    if (!isEarlyCheckType(arc.get_check_type()))
      return false;
    auto& variants = arc.get_timing_arc_list();
    if (variants.empty())
      return covered.covered(arc, nullptr) == 3u;
    std::erase_if(variants, [&](auto& variant) {
      const auto cov = covered.covered(arc, &variant);
      auto& tables = variant.get_check_table_map();
      if (cov & 1u)
        tables.erase(TransType::kRise);
      if (cov & 2u)
        tables.erase(TransType::kFall);
      return tables.empty();
    });
    return variants.empty();
  });
  late.insert(late.end(), std::make_move_iterator(early.begin()), std::make_move_iterator(early.end()));
  return true;
}

bool sameExpression(const LogicExpression& a, const LogicExpression& b)
{
  return std::ranges::equal(a.get_term_list(), b.get_term_list(), [](const auto& lhs, const auto& rhs) {
    return lhs.get_operation_type() == rhs.get_operation_type() && lhs.get_port_name() == rhs.get_port_name();
  });
}

bool sameSequentialGroup(const LibertySequentialGroup& a, const LibertySequentialGroup& b)
{
  return a.is_latch == b.is_latch && a.state_variables == b.state_variables && a.raw_attributes == b.raw_attributes
         && std::ranges::equal(a.expressions, b.expressions, [](const auto& lhs, const auto& rhs) {
              return lhs.first == rhs.first && sameExpression(lhs.second, rhs.second);
            });
}

bool hasClockArc(const LibertyCell& cell)
{
  return std::ranges::any_of(cell.get_cell_arc_list(), [&](const auto& arc) {
    return !arc.get_is_disable_arc() && isEffectiveClockArc(cell, arc);
  });
}

std::set<std::string> threeStateArcSinks(const LibertyCell& cell)
{
  std::set<std::string> sinks;
  for (const auto& arc : cell.get_cell_arc_list())
    if (arc.isThreeStateArc())
      sinks.insert(arc.get_sink_port());
  return sinks;
}

void mergeModel(LibertyCell& late, LibertyCell early)
{
  const auto fail = [&] { throw std::invalid_argument("Incompatible min/max Liberty models for cell '" + late.get_cell_name() + "'"); };
  // Only the timing data is corner-specific. Validate all shared metadata before merging it.
  if (late.get_port_map().size() != early.get_port_map().size() || std::abs(late.get_nom_voltage() - early.get_nom_voltage()) > 1e-9
      || late.get_is_sequential() != early.get_is_sequential() || late.get_has_state_table() != early.get_has_state_table()
      || late.get_is_clock_gating() != early.get_is_clock_gating() || late.get_is_macro() != early.get_is_macro()
      || threeStateArcSinks(late) != threeStateArcSinks(early)
      || !std::ranges::equal(late.get_sequential_groups(), early.get_sequential_groups(), sameSequentialGroup))
    fail();
  for (const auto& [name, port] : late.get_port_map()) {
    const auto found = early.get_port_map().find(name);
    if (found == early.get_port_map().end())
      fail();
    const auto& other = found->second;
    if (port.get_is_input() != other.get_is_input() || port.get_is_output() != other.get_is_output() || port.get_is_clock() != other.get_is_clock()
        || !sameExpression(port.get_function_expression(), other.get_function_expression())
        || !sameExpression(port.get_three_state_expression(), other.get_three_state_expression()))
      fail();
  }
  const auto is_delay_arc = [](const TimingCellArc& arc) { return !arc.get_is_disable_arc() && !arc.get_is_clear_preset_arc(); };
  EarlyDelayCoverage coverage;
  for (const auto& arc : late.get_cell_arc_list())
    coverage.addLate(late, arc);
  for (const auto& arc : early.get_cell_arc_list())
    if (isEffectiveSequentialOrGateDelayArc(early, arc))
      coverage.addEarlyCandidate(early, arc);
  coverage.finalize();
  // A partial minimum library can omit clock arcs or propose an incomplete
  // role change. Compare the clock role after resolving inheritance.
  const bool inherited_clock = std::ranges::any_of(late.get_cell_arc_list(), [&](const auto& arc) {
    return is_delay_arc(arc) && isEffectiveClockArc(late, arc) && !coverage.overrides(arc.get_source_port(), arc.get_sink_port(), true);
  });
  const bool installed_clock = std::ranges::any_of(early.get_cell_arc_list(), [&](const auto& arc) {
    return is_delay_arc(arc) && isEffectiveClockArc(early, arc) && coverage.acceptsEarly(arc.get_source_port(), arc.get_sink_port());
  });
  if (hasClockArc(late) != (inherited_clock || installed_clock))
    fail();

  for (auto& [name, port] : late.get_port_map()) {
    auto& early_port = early.get_port_map().at(name);
    const auto caps = early_port.get_trans_capacitance_map()[AnalysisType::kMin];
    if (!caps.empty() || early_port.has_capacitance()) {
      port.set_has_min_capacitance(true);
      late.set_has_min_corner(true);
    }
    for (auto transition : {TransType::kRise, TransType::kFall}) {
      if (caps.contains(transition) || early_port.has_capacitance())
        port.get_trans_capacitance_map()[AnalysisType::kMin][transition]
            = caps.contains(transition) ? caps.at(transition) : early_port.get_capacitance();
    }
  }
  for (auto& arc : late.get_cell_arc_list()) {
    const bool overridden = is_delay_arc(arc) && coverage.overrides(arc.get_source_port(), arc.get_sink_port(), isEffectiveClockArc(late, arc));
    arc.setAnalysisType(overridden ? AnalysisType::kMax : AnalysisType::kNone);
  }
  for (auto& arc : early.get_cell_arc_list()) {
    if (is_delay_arc(arc)) {
      if (!isEffectiveSequentialOrGateDelayArc(early, arc))
        continue;
      if (coverage.acceptsEarly(arc.get_source_port(), arc.get_sink_port()))
        late.set_has_min_corner(true);
      else if (!arc.isThreeStateArc() || hasUsableDelayTable(arc))
        continue;  // Only tableless three-state metadata survives a rejected override.
    }
    arc.setAnalysisType(AnalysisType::kMin);
    late.get_cell_arc_list().push_back(std::move(arc));
  }
  if (mergeChecks(late.get_check_arc_list(), early.get_check_arc_list()))
    late.set_has_min_corner(true);
  if (mergeChecks(late.get_sdf_check_arc_list(), early.get_sdf_check_arc_list()))
    late.set_has_min_corner(true);
}
}  // namespace

void ReadLiberty::readCells(const std::vector<idb::LibLibrary*>& libraries, const std::vector<std::string>& min_paths)
{
  std::set<std::filesystem::path> requested;
  for (const auto& path : min_paths)
    if (!requested.insert(std::filesystem::weakly_canonical(path)).second)
      throw std::invalid_argument("Duplicate min Liberty path: " + path);
  std::vector<idb::LibLibrary*> early_libraries;
  std::map<std::string, std::vector<idb::LibCell*>> late_cells;
  _liberty.get_cell_map().clear();
  for (auto* library : libraries) {
    if (requested.erase(std::filesystem::weakly_canonical(library->get_file_name()))) {
      early_libraries.push_back(library);
      continue;
    }
    for (const auto& cell : library->get_cells()) {
      late_cells[cell->get_cell_name()].push_back(cell.get());
      _liberty.get_cell_map()[cell->get_cell_name()] = readCell(cell.get());
    }
  }
  if (!requested.empty())
    throw std::invalid_argument("Min Liberty was not loaded by lib_init: " + requested.begin()->string());
  std::set<std::string> overridden;
  for (auto* library : early_libraries) {
    if (library->get_cells().empty())
      throw std::invalid_argument("Empty min Liberty: " + std::string(library->get_file_name()));
    for (const auto& cell : library->get_cells()) {
      const std::string name = cell->get_cell_name();
      const auto found = late_cells.find(name);
      if (found == late_cells.end() || found->second.size() != 1 || !overridden.insert(name).second)
        throw std::invalid_argument("Min Liberty needs one unambiguous max model for cell '" + name + "'");
      const auto* late_library = found->second.front()->get_owner_lib();
      if (late_library->get_nom_temperature() != library->get_nom_temperature() || late_library->get_nom_process() != library->get_nom_process())
        throw std::invalid_argument("Min/max Liberty PVT mismatch for cell '" + name + "'");
      mergeModel(_liberty.get_cell_map().at(name), readCell(cell.get()));
    }
  }
}
}  // namespace ista

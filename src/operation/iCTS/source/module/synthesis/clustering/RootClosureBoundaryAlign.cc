// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
#include "RootClosureBoundaryAlign.hh"

namespace icts::clustering {

auto BoundaryDriverLegal(const FastStaLibertyCell* cell, const DriverTiming& driver, double slew_limit, const ElectricalEdgeLimits& electrical) -> bool
{
  const auto liberty = cell == nullptr ? std::nullopt : UsableElectricalLimit(cell->output_slew_limit_ns);
  return driver.acceptsSlew(electrical, std::min(slew_limit, liberty.value_or(slew_limit)));
}

auto BoundaryNeedsSeparateEarlyTiming(const SourceTiming& source) -> bool
{
  return (source.early_slew_ns.has_value() && *source.early_slew_ns != source.slew_ns)
         || (source.liberty.has_value() && source.liberty->timing_arcs.size() > 1U);
}

auto BoundarySourceHopLegal(const ClusterSynthInput& input, const ClockLoad& load, double physical_cap_pf, double timing_cap_pf, double elmore_ns,
                            std::size_t legs) -> bool
{
  const auto& source = input.source;
  const auto branch_count = static_cast<double>(legs);
  const double planning_limit = LoadConstrainedCap(source.cap_limit_pf, source.electrical.cap_forced, std::span(&load, 1U));
  if (std::max(physical_cap_pf, timing_cap_pf) * branch_count > planning_limit) {
    return false;
  }
  const auto* cell = source.liberty ? &*source.liberty : nullptr;
  const auto check = [&](const EdgeValues& slew, FastStaAnalysisKind analysis) {
    const auto driver = cell != nullptr ? StageTimingModel::evaluateDriver(*cell, slew, timing_cap_pf * branch_count, analysis)
                                        : std::optional<DriverTiming>{{.slew_ns = slew}};
    return driver && BoundaryDriverLegal(cell, *driver, input.max_slew_ns, source.electrical.slew_ns)
           && load.acceptsSlew(StageTimingModel::evaluateChild(*driver, elmore_ns, load.receiver_cell).worst_slew_ns);
  };
  return check(source.slew_ns, FastStaAnalysisKind::kLate)
         && (!BoundaryNeedsSeparateEarlyTiming(source) || check(source.early_slew_ns.value_or(source.slew_ns), FastStaAnalysisKind::kEarly));
}

}  // namespace icts::clustering

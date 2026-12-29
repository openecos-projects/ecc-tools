// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
/** @file ClockOptTrial.cc @brief Clock trial transaction implementation. */
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <limits>
#include <map>
#include <numeric>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ClockOptSession.hh"
#include "FastSTALiberty.hh"
#include "LogTable.hh"
#include "Logger.hh"
#include "Monitor.hh"
#include "Utility.hh"
#include "config/Config.hh"
#include "data_manager/DataManager.hh"
#include "design/Clock.hh"
#include "design/ClockLayout.hh"
#include "design/Design.hh"
#include "io/Wrapper.hh"
#include "routing/legalization/ClockCellPlacement.hh"
#include "synthesis/conditioning/ClockGateResize.hh"
#include "synthesis/realization/ClockLayoutProjection.hh"
#include "utility/Utility.hh"

namespace icts::optimization {

auto ClockOptTrialState::tryClock(Checkpoint checkpoint, std::size_t clock, std::size_t repair_round, std::span<const double> slack_reserve,
                                  std::vector<double>* rejected_slack, ClockTrialScope scope, std::vector<NodeId>* exposed, bool require_count_drop,
                                  LateSubtreeSearch* search, std::vector<ClockTreeEdit>* replay, ClockOptProposal* staged,
                                  std::vector<ClockPathBudget>* witnesses, bool* reduced, std::span<const ClockOptProposal> peers, ElectricalStallState* stall)
    -> EditCounts
{
  return runClockOptTrial(*this, checkpoint, clock, repair_round, slack_reserve, rejected_slack, scope, exposed, require_count_drop, search, replay, staged,
                          witnesses, reduced, peers, stall);
}

}  // namespace icts::optimization

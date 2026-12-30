// SPDX-License-Identifier: MulanPSL-2.0
//
// Per-path slack with its point decomposition (plan TA-1).
//
// The hand-computed TA-1 numbers are sums: 10 - (1.0 + 3.0) = 6.0 ns. A sum can
// be right for the wrong reason, so the export carries the points as well - each
// arc and its contribution - and the assertions check the decomposition
// (clk->q 1.0, comb 3.0) and not only the total.
//
// Values arrive from the analyzer's own TimingPath / TimingPathPoint, which is
// where they are computed. Nothing here is read from a report: report text is a
// rendering, and parsing one to recover a number the engine already holds would
// make the check depend on a format that can move.

#pragma once

#include <string>
#include <vector>

namespace ista {

// One point along a timing path, and what the arc into it contributed.
struct TimingSlackPoint
{
  // Pin reached at this point, e.g. "regA/Q" or "comb/Z".
  std::string pin;
  // Timing arc that reached it, e.g. "CK->Q" or "A->Z".
  std::string arc;
  // Cell the arc belongs to, e.g. "DFF" or "COMB".
  std::string cell;
  // Delay contributed by this arc alone, in ns - the decomposition TA-1 checks.
  double arc_delay = 0.0;
  // Cumulative arrival at this point, in ns.
  double arrival = 0.0;
};

struct TimingSlackData
{
  // Path endpoint, e.g. "regB/D".
  std::string endpoint;
  // Which check this path serves: "setup" or "hold" (plan §2.2 analysis_type).
  std::string check;
  double slack = 0.0;
  double required = 0.0;
  double arrival = 0.0;
  std::vector<TimingSlackPoint> points;
};

}  // namespace ista

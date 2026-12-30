// SPDX-License-Identifier: MulanPSL-2.0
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
  // Delay contributed by this arc alone, in ns.
  double arc_delay = 0.0;
  // Cumulative arrival at this point, in ns.
  double arrival = 0.0;
};

struct TimingSlackData
{
  // Path endpoint, e.g. "regB/D".
  std::string endpoint;
  // The actual check, independent of the analysis mode.
  std::string check;
  double slack = 0.0;
  double required = 0.0;
  double arrival = 0.0;
  std::vector<TimingSlackPoint> points;
  std::string analysis_type;
  std::string path_group;
  std::string startpoint;
  std::string launch_clock;
  std::string capture_clock;
};

}  // namespace ista

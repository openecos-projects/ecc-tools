// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <vector>

namespace imj {
class ACViolation;
inline constexpr double kAntennaRepairEps = 1e-9;

bool isNetRepairProgress(const std::vector<const ACViolation*>& before, const std::vector<ACViolation>& after);
}  // namespace imj

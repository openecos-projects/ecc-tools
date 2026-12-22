// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <any>
#include <cstdint>
#include <map>
#include <span>
#include <string>

namespace imj {

class ACViolation;
void writeAntennaDisplay(const std::map<std::string, std::any>& config, int32_t dbu, std::span<const ACViolation> violations);

}  // namespace imj

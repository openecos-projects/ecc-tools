// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <string>

namespace irt {
class Summary;
}

namespace ecc::scripting {

void writeCtsStep(const std::string& path);
void writeCtsTiming(const std::string& path);
void writeRoutingStep(const std::string& path, const irt::Summary& summary);

}  // namespace ecc::scripting

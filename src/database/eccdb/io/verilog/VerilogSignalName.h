// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>

#include "design/netlist/storage/DesignNetlistStorage.h"

namespace eccdb::verilog_detail {

// The DEF net and the port may refer to different signals. Keep the port's
// spelling, and reserve a unique wire name in the Verilog module namespace.
// Derive it from the source names so LVS can reproduce it without a sidecar.
inline std::string internalWireName(const DesignNetlistStorage& netlist, const std::string& name)
{
  const auto base = name + "_internal";
  auto candidate = base;
  for (unsigned suffix = 1; netlist.findBlockTerm(candidate) || netlist.findNet(candidate) || netlist.findInstance(candidate); ++suffix) {
    candidate = base + "_" + std::to_string(suffix);
  }
  return candidate;
}

}  // namespace eccdb::verilog_detail

// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO, NON-INFRINGEMENT,
// FITNESS FOR A PARTICULAR PURPOSE, OR NONINFRINGEMENT.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "SDCClockTraceAlgorithm.hh"

namespace icts::clock_trace {

auto OutputFunctionUsesInput(eccdb::LibCell* lib_cell, const TracePin* output_pin, const TracePin* input_pin) -> bool;
auto HasDirectClockGateSink(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> bool;
auto NetHasDirectClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net) -> bool;
auto NetLeadsToClockSinks(const SdcLibertyCellLookup& liberty_cell_lookup, const TraceNet* net, const CaseConstraintSet& case_constraints = {}) -> bool;

}  // namespace icts::clock_trace

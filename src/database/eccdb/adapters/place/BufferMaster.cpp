// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "BufferMaster.h"

#include <unordered_set>

#include "Lib.hh"
#include "LibParserCpp.hh"
#include "library/LibraryStore.h"

namespace eccdb {
namespace {

BufferMasterResult qualify_liberty_cell(LibCell* cell, const BufferPins& physical_pins)
{
  if (cell->isSequentialCell() || !cell->get_sequentials().empty() || !cell->get_latches().empty()
      || cell->has_unmodeled_resize_semantics()) {
    return BufferValidationError{"BUFFER_MASTER_SEQUENTIAL", "buffer master must not be a sequential or unmodeled state cell"};
  }
  if (cell->isMacroCell()) {
    return BufferValidationError{"BUFFER_MASTER_MACRO", "buffer master must not be a macro cell"};
  }
  if (cell->isICG() || cell->get_is_clock_gating_integrated_cell()) {
    return BufferValidationError{"BUFFER_MASTER_CLOCK_GATING", "buffer master must not be a clock-gating cell"};
  }
  if (!cell->get_cell_buses().empty()) {
    return BufferValidationError{"BUFFER_MASTER_BUS_PORT", "buffer master must not declare bus ports"};
  }

  LibPort* input_port = nullptr;
  LibPort* output_port = nullptr;
  for (const auto& port_ptr : cell->get_cell_ports()) {
    LibPort* port = port_ptr.get();
    if (port == nullptr) {
      return BufferValidationError{"BUFFER_MASTER_INVALID_LIBERTY_PORT", "buffer master contains an invalid Liberty port"};
    }
    if (!port->get_three_state_expr_str().empty()) {
      return BufferValidationError{"BUFFER_MASTER_TRISTATE", "tristate cells are not valid buffer masters"};
    }
    if (port->get_is_clock() || port->get_is_clock_pin() || port->get_clock_gate_clock_pin() || port->get_clock_gate_enable_pin()
        || port->get_clock_gate_test_pin() || port->get_clock_gate_out_pin()) {
      return BufferValidationError{"BUFFER_MASTER_CLOCK_PORT", "buffer master must not declare clock or clock-gating pins"};
    }
    const auto port_type = port->get_port_type();
    if (port_type == LibPort::LibertyPortType::kInput) {
      if (input_port != nullptr) {
        return BufferValidationError{"BUFFER_MASTER_MULTI_INPUT", "buffer master must have exactly one Liberty input port"};
      }
      input_port = port;
    } else if (port_type == LibPort::LibertyPortType::kOutput) {
      if (output_port != nullptr) {
        return BufferValidationError{"BUFFER_MASTER_MULTI_OUTPUT", "buffer master must have exactly one Liberty output port"};
      }
      output_port = port;
    } else {
      return BufferValidationError{"BUFFER_MASTER_UNSUPPORTED_PORT", "buffer master contains an inout or unsupported Liberty port"};
    }
  }

  if (input_port == nullptr || output_port == nullptr) {
    return BufferValidationError{"BUFFER_MASTER_MISSING_LIBERTY_IO", "buffer master must have exactly one Liberty input and output port"};
  }

  const std::string lib_input = input_port->get_port_name() == nullptr ? std::string{} : std::string(input_port->get_port_name());
  const std::string lib_output = output_port->get_port_name() == nullptr ? std::string{} : std::string(output_port->get_port_name());
  if (lib_input != physical_pins.input || lib_output != physical_pins.output) {
    return BufferValidationError{"BUFFER_MASTER_PIN_MISMATCH", "buffer master LEF and Liberty signal pin names do not match"};
  }

  const auto* func_expr = output_port->get_func_expr();
  if (func_expr == nullptr || func_expr->op != LibertyExprOp::kBuffer || func_expr->port_name == nullptr
      || lib_input != func_expr->port_name) {
    return BufferValidationError{"BUFFER_MASTER_NOT_NONINVERTING_BUFFER",
                                 "buffer master must be a noninverting Liberty buffer driving its output directly from its input"};
  }

  return physical_pins;
}

}  // namespace

BufferMasterResult BufferMasterResolver::resolve(LibraryCellMasterId id) const
{
  if (!id)
    return BufferValidationError{"BUFFER_MASTER_MISSING", "buffer master does not exist"};
  const auto& master = _library.cellMasterStorage().cellMaster(id);
  if (master.type != LibraryCellMasterType::kCore || master.core_filler || !master.width || !master.height)
    return BufferValidationError{"BUFFER_MASTER_NOT_STANDARD_CELL", "buffer master must be an ordinary sized standard core cell"};

  BufferPins pins;
  std::unordered_set<std::string_view> names;
  for (auto terminal : master.terms) {
    const auto& term = _library.masterTermStorage().masterTerm(terminal);
    if (term.name.empty() || !names.insert(term.name).second)
      return BufferValidationError{"BUFFER_MASTER_DUPLICATE_TERM", "empty or duplicate terminal name"};
    using Use = LibraryMasterTermUse;
    if (term.use == Use::kPower || term.use == Use::kGround)
      continue;
    // LEF 5.8 defaults omitted USE to SIGNAL. Preserve the omission for export.
    if (term.use != Use::kNone && term.use != Use::kSignal)
      return BufferValidationError{"BUFFER_MASTER_NON_SIGNAL_TERM", "buffer functional terminals must be signal pins"};
    using Direction = LibraryMasterTermDirection;
    if (term.direction == Direction::kOutputTriState)
      return BufferValidationError{"BUFFER_MASTER_TRISTATE", "tristate buffer terminal"};
    if (term.direction != Direction::kInput && term.direction != Direction::kOutput)
      return BufferValidationError{"BUFFER_MASTER_UNSUPPORTED_DIRECTION", "unsupported buffer terminal direction"};
    const bool input = term.direction == Direction::kInput;
    auto& name = input ? pins.input : pins.output;
    if (!name.empty())
      return BufferValidationError{input ? "BUFFER_MASTER_MULTI_INPUT" : "BUFFER_MASTER_MULTI_OUTPUT",
                                   "expected one signal input and one signal output"};
    name = term.name;
  }
  if (pins.input.empty() || pins.output.empty())
    return BufferValidationError{"BUFFER_MASTER_MISSING_IO", "expected one signal input and one signal output"};
  if (_libraries.empty())
    return BufferValidationError{"LIBERTY_NOT_INITIALIZED", "buffer qualification requires Liberty libraries"};

  bool found = false;
  for (auto* library : _libraries) {
    if (!library) {
      continue;
    }
    if (auto* cell = library->findCell(master.name.c_str())) {
      found = true;
      auto result = qualify_liberty_cell(cell, pins);
      if (std::holds_alternative<BufferValidationError>(result))
        return result;
    }
  }
  if (!found)
    return BufferValidationError{"BUFFER_MASTER_MISSING_LIBERTY", "buffer master is missing from loaded Liberty libraries"};
  return pins;
}

BufferPins BufferMasterResolver::require(LibraryCellMasterId master, const std::string& input, const std::string& output) const
{
  auto result = resolve(master);
  if (auto* error = std::get_if<BufferValidationError>(&result))
    throw *error;
  auto pins = std::get<BufferPins>(std::move(result));
  if (input.empty() && output.empty())
    return pins;
  if (input.empty() || output.empty())
    throw BufferValidationError{"INCOMPLETE_BUFFER_PIN_DECLARATION", "declare buffer input and output pins together"};
  if (input == output)
    throw BufferValidationError{"DUPLICATE_BUFFER_PINS", "buffer input and output pins must differ"};
  if (input == pins.output && output == pins.input)
    throw BufferValidationError{"REVERSED_BUFFER_PINS", "buffer input and output pins are reversed"};
  if (input != pins.input)
    throw BufferValidationError{"BUFFER_INPUT_PIN_MISMATCH", "buffer input pin does not match master"};
  if (output != pins.output)
    throw BufferValidationError{"BUFFER_OUTPUT_PIN_MISMATCH", "buffer output pin does not match master"};
  return pins;
}

}  // namespace eccdb

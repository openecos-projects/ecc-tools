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
#include <utility>
#include <vector>

#include "IdbEnum.h"
#include "IdbTerm.h"
#include "liberty/Lib.hh"

namespace python_interface {

namespace {

bool is_buffer_eligible_master(idb::IdbCellMaster* master)
{
  return master != nullptr && master->get_type() == idb::CellMasterType::kCore && !master->is_core_filler() && !master->is_endcap()
         && master->get_width() > 0 && master->get_height() > 0;
}

BufferMasterResult qualify_liberty_cell(idb::LibCell* cell, const BufferPins& physical_pins)
{
  if (cell == nullptr) {
    return BufferValidationError{"BUFFER_MASTER_MISSING_LIBERTY", "buffer master is missing from loaded Liberty libraries"};
  }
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

  idb::LibPort* input_port = nullptr;
  idb::LibPort* output_port = nullptr;
  for (const auto& port_ptr : cell->get_cell_ports()) {
    idb::LibPort* port = port_ptr.get();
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
    if (port_type == idb::LibPort::LibertyPortType::kInput) {
      if (input_port != nullptr) {
        return BufferValidationError{"BUFFER_MASTER_MULTI_INPUT", "buffer master must have exactly one Liberty input port"};
      }
      input_port = port;
    } else if (port_type == idb::LibPort::LibertyPortType::kOutput) {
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

  return ResolvedBufferMaster{nullptr, physical_pins};
}

}  // namespace

BufferMasterResolver::BufferMasterResolver(std::shared_ptr<const idm::RawLibertyGeneration> liberty_generation)
    : _liberty_generation(std::move(liberty_generation))
{
}

bool BufferMasterResolver::has_liberty() const
{
  return _liberty_generation != nullptr && !_liberty_generation->get_libraries().empty();
}

BufferMasterResult BufferMasterResolver::resolve(idb::IdbCellMaster* master)
{
  if (master == nullptr) {
    return BufferValidationError{"BUFFER_MASTER_MISSING", "buffer master does not exist as a standard cell"};
  }
  auto it = _cache.find(master);
  if (it != _cache.end()) {
    return it->second;
  }
  BufferMasterResult result = resolve_uncached(master);
  _cache.emplace(master, result);
  return result;
}

BufferMasterResult BufferMasterResolver::resolve_uncached(idb::IdbCellMaster* master) const
{
  if (!is_buffer_eligible_master(master)) {
    return BufferValidationError{"BUFFER_MASTER_NOT_STANDARD_CELL", "buffer master must be an ordinary sized standard core cell"};
  }

  std::string input_pin;
  std::string output_pin;
  std::unordered_set<std::string> seen_term_names;
  for (auto* term : master->get_term_list()) {
    if (term == nullptr) {
      return BufferValidationError{"BUFFER_MASTER_INVALID_TERM", "buffer master contains a null terminal"};
    }
    const std::string& term_name = term->get_name();
    if (term_name.empty() || !seen_term_names.insert(term_name).second) {
      return BufferValidationError{"BUFFER_MASTER_DUPLICATE_TERM", "buffer master contains an empty or duplicate terminal name"};
    }
    const auto connect_type = term->get_type();
    if (connect_type == idb::IdbConnectType::kPower || connect_type == idb::IdbConnectType::kGround) {
      continue;
    }
    if (connect_type != idb::IdbConnectType::kSignal) {
      return BufferValidationError{"BUFFER_MASTER_NON_SIGNAL_TERM", "buffer master functional terminals must all be signal pins"};
    }
    const auto direction = term->get_direction();
    if (direction == idb::IdbConnectDirection::kInput) {
      if (!input_pin.empty()) {
        return BufferValidationError{"BUFFER_MASTER_MULTI_INPUT", "buffer master must have exactly one signal input and output"};
      }
      input_pin = term_name;
    } else if (direction == idb::IdbConnectDirection::kOutput) {
      if (!output_pin.empty()) {
        return BufferValidationError{"BUFFER_MASTER_MULTI_OUTPUT", "buffer master must have exactly one signal input and output"};
      }
      output_pin = term_name;
    } else if (direction == idb::IdbConnectDirection::kOutputTriState) {
      return BufferValidationError{"BUFFER_MASTER_TRISTATE", "tristate outputs are not valid buffer master terminals"};
    } else {
      return BufferValidationError{"BUFFER_MASTER_UNSUPPORTED_DIRECTION",
                                   "buffer master must not declare inout, feedthrough, or undirected functional terminals"};
    }
  }

  if (input_pin.empty() || output_pin.empty()) {
    return BufferValidationError{"BUFFER_MASTER_MISSING_IO", "buffer master must have exactly one signal input and output"};
  }

  if (!has_liberty()) {
    return BufferValidationError{"LIBERTY_NOT_INITIALIZED", "buffer qualification requires initialized Liberty libraries"};
  }

  const BufferPins physical_pins{input_pin, output_pin};
  std::vector<idb::LibCell*> matching_cells;
  for (const auto& library : _liberty_generation->get_libraries()) {
    if (library == nullptr) {
      continue;
    }
    if (auto* cell = library->findCell(master->get_name().c_str()); cell != nullptr) {
      matching_cells.push_back(cell);
    }
  }
  if (matching_cells.empty()) {
    return BufferValidationError{"BUFFER_MASTER_MISSING_LIBERTY", "buffer master is missing from loaded Liberty libraries"};
  }

  for (auto* cell : matching_cells) {
    const BufferMasterResult lib_result = qualify_liberty_cell(cell, physical_pins);
    if (const auto* err = std::get_if<BufferValidationError>(&lib_result); err != nullptr) {
      return *err;
    }
  }

  return ResolvedBufferMaster{master, physical_pins};
}

}  // namespace python_interface

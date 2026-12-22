// SPDX-License-Identifier: MulanPSL-2.0
#include "StaHierarchyEccdb.h"

#include <charconv>
#include <map>
#include <stdexcept>
#include <string_view>

#include "ReadHierarchy.hpp"
#include "network/Network.hpp"
#include "service/geometry/PhysicalDesignService.h"
#include "storage/library/LibraryStore.h"
#include "verilog/VerilogFrontend.hh"
#include "verilog/VerilogImportPlan.hh"

namespace ista {
namespace {

namespace verilog = eccdb::verilog;

verilog::Direction direction(eccdb::LibraryMasterTermDirection value)
{
  using enum eccdb::LibraryMasterTermDirection;
  switch (value) {
    case kInput: return verilog::Direction::input;
    case kOutput:
    case kOutputTriState: return verilog::Direction::output;
    case kInOut:
    case kFeedThru: return verilog::Direction::inout;
    default: return verilog::Direction::none;
  }
}

verilog::ImportCellInterface cellInterface(const eccdb::PhysicalDesignService& physical, eccdb::LibraryCellMasterId id)
{
  verilog::ImportCellInterface cell;
  std::map<std::string, std::map<int32_t, std::string, std::greater<>>, std::less<>> indexed_ports;
  for (const auto term_id : physical.master(id).terms) {
    const auto& term = physical.masterTerm(term_id);
    cell.ports.emplace(term.name, verilog::ImportCellPort{{term.name}, direction(term.direction), {}});
    const auto open = term.name.rfind('[');
    if (open == std::string::npos || open == 0 || !term.name.ends_with(']')) continue;
    int32_t index = 0;
    const auto* end = term.name.data() + term.name.size() - 1;
    const auto result = std::from_chars(term.name.data() + open + 1, end, index);
    if (result.ec == std::errc{} && result.ptr == end && index >= 0) {
      indexed_ports[term.name.substr(0, open)].emplace(index, term.name);
    }
  }
  for (const auto& [name, bits] : indexed_ports) {
    if (cell.ports.contains(name)) continue;
    const int32_t high = bits.begin()->first;
    const int32_t low = bits.rbegin()->first;
    if (static_cast<int64_t>(high) - low + 1 != static_cast<int64_t>(bits.size())) continue;
    verilog::ImportCellPort port{{}, cell.ports.at(bits.begin()->second).direction, std::pair{high, low}};
    for (const auto& [index, bit] : bits) {
      if (cell.ports.at(bit).direction != port.direction) {
        throw std::invalid_argument("inconsistent master bus directions for " + name);
      }
      port.pins.push_back(bit);
    }
    cell.ports.emplace(name, std::move(port));
    cell.has_buses = true;
  }
  for (const auto& [name, port] : cell.ports) {
    cell.semantic.ports.emplace(name, verilog::PortShape{
        .direction = port.direction, .width = static_cast<uint32_t>(port.pins.size()), .range = port.range});
  }
  return cell;
}

}  // namespace

void readEccdbHierarchy(Network& network, const eccdb::PhysicalDesignService& physical, const std::string& file)
{
  std::map<std::string, verilog::ImportCellInterface, std::less<>> cells;
  const auto lookup = [&](std::string_view name) -> const verilog::ImportCellInterface* {
    if (const auto it = cells.find(name); it != cells.end()) return &it->second;
    const auto id = physical.library().cellMasterStorage().findCellMaster(name);
    return id ? &cells.emplace(name, cellInterface(physical, id)).first->second : nullptr;
  };
  const auto flat = verilog::compileFiles({file}, network.name(), {}, [&](std::string_view name) {
    const auto* cell = lookup(name);
    return cell ? &cell->semantic : nullptr;
  });
  if (!flat) {
    throw std::invalid_argument("hierarchy Verilog: " + flat.diagnostics.front().text());
  }
  const auto plan = verilog::makeImportPlan(*flat.design, lookup);
  if (!plan) {
    throw std::invalid_argument("hierarchy connectivity: " + plan.diagnostics.front().text());
  }
  linkHierarchy(network, *plan.plan);
}

}  // namespace ista

// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include "topology/SpefNameResolver.hh"

#include <algorithm>
#include <cctype>
#include <optional>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ircx::run_rcx_from_topology {
namespace {

enum class BusSelection
{
  kKeepDeclared,
  kUseSquare,
  kAmbiguous,
};

struct FileProbeResult
{
  bool has_ambiguous = false;
  std::size_t missing_net_count = 0;
  std::vector<std::optional<int32_t>> nets;
  std::vector<const std::string*> pins;
  bool has_square_bus_bit = false;
};

// Temporarily overrides a header entry's value and restores it on scope exit.
class ScopedHeaderValue
{
 public:
  ScopedHeaderValue(std::string& target, std::string temporary)
      : _target(target), _saved(std::exchange(target, std::move(temporary)))
  {
  }
  ~ScopedHeaderValue() { _target = std::move(_saved); }

  ScopedHeaderValue(const ScopedHeaderValue&) = delete;
  ScopedHeaderValue& operator=(const ScopedHeaderValue&) = delete;

 private:
  std::string& _target;
  std::string _saved;
};

bool isIdentifierChar(char ch)
{
  return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
}

bool hasSquareBusBit(std::string_view name)
{
  for (std::size_t pos = 0; pos < name.size(); ++pos) {
    if (name[pos] == '\\') {
      ++pos;
      continue;
    }
    if (name[pos] != '[') {
      continue;
    }
    std::size_t digits = pos + 1;
    if (digits + 1 < name.size() && name[digits] == '\\' && name[digits + 1] == '-') {
      digits += 2;
    } else if (digits < name.size() && name[digits] == '-') {
      ++digits;
    }
    std::size_t end = digits;
    while (end < name.size() && name[end] >= '0' && name[end] <= '9') {
      ++end;
    }
    if (end > digits && end < name.size() && name[end] == ']') {
      return true;
    }
  }
  return false;
}

UniqueNameIndex<int32_t> buildNetIndex(LayoutData& layout, const SpefDelimiters& delimiters)
{
  UniqueNameIndex<int32_t> index;
  auto& net_list = layout.get_net_list();
  index.reserve(net_list.size());
  for (int32_t net_idx = 0; net_idx < static_cast<int32_t>(net_list.size()); ++net_idx) {
    const std::string& net_name = net_list[net_idx].get_net_name();
    if (!net_name.empty()) {
      index.insert(delimiters.toFileKey(net_name), net_idx);
    }
  }
  return index;
}

UniqueNameIndex<const std::string*> buildNetPinIndex(Net& net, const SpefDelimiters& delimiters)
{
  UniqueNameIndex<const std::string*> index;
  auto& pin_list = net.get_pin_list();
  index.reserve(pin_list.size());
  for (Pin& pin : pin_list) {
    index.insert(delimiters.toFileKey(pin.get_pin_name()), &pin.get_pin_name());
  }
  return index;
}

// Probe the entire file without early exit so missing nets never mask
// ambiguities and results are independent of SPEF net ordering.
FileProbeResult probeFileNames(LayoutData& layout, const spef::Exchange& exchange, const SpefDelimiters& delimiters)
{
  FileProbeResult result;
  const auto net_index = buildNetIndex(layout, delimiters);
  std::vector<bool> seen_nets(layout.get_net_list().size(), false);
  result.nets.reserve(exchange.nets.size());

  for (const auto& spef_net : exchange.nets) {
    const std::string decoded_net = spef::stripQuotes(spef::expandName(exchange, spef_net.name, spef::NameExpansion::kPreserveStructure));
    const auto net_lookup = net_index.find(decoded_net);
    std::optional<int32_t> matched_net;
    if (net_lookup.isMissing()) {
      ++result.missing_net_count;
    } else if (net_lookup.isAmbiguous() || seen_nets[net_lookup.value]) {
      result.has_ambiguous = true;
    } else {
      seen_nets[net_lookup.value] = true;
      matched_net = net_lookup.value;
      result.has_square_bus_bit |= hasSquareBusBit(decoded_net);
    }
    result.nets.push_back(matched_net);

    if (!matched_net.has_value()) {
      for (const auto& conn : spef_net.conns) {
        if (SpefNameResolver::isPinConnection(conn)) {
          result.pins.push_back(nullptr);
        }
      }
      continue;
    }

    const auto pin_index = buildNetPinIndex(layout.get_net_list()[*matched_net], delimiters);
    std::unordered_set<const std::string*> seen_pins;
    for (const auto& conn : spef_net.conns) {
      if (!SpefNameResolver::isPinConnection(conn)) {
        continue;
      }
      const std::string terminal = spef::stripQuotes(spef::expandName(exchange, conn.pin_port_name, spef::NameExpansion::kPreserveStructure));
      const auto pin_lookup = pin_index.find(terminal);
      if (pin_lookup.isAmbiguous()) {
        result.has_ambiguous = true;
        result.pins.push_back(nullptr);
        continue;
      }
      const std::string* matched_pin = pin_lookup.isUnique() ? pin_lookup.value : nullptr;
      if (matched_pin != nullptr && !seen_pins.insert(matched_pin).second) {
        result.has_ambiguous = true;
      }
      result.pins.push_back(matched_pin);
      result.has_square_bus_bit |= (matched_pin != nullptr && hasSquareBusBit(terminal));
    }
  }
  return result;
}

// Compare declared "<>" vs fallback "[]" probes to decide whether the file
// retains square-bracket bus indices despite declaring *BUS_DELIMITER <>.
// Reject mixed syntax when adopting either convention would drop resolvable
// nets or pins.
BusSelection selectBusSyntax(const FileProbeResult& declared, const FileProbeResult& square, bool strict)
{
  const bool square_usable = !square.has_ambiguous && square.has_square_bus_bit && (!strict || square.missing_net_count == 0);
  if (!square_usable) {
    return declared.has_ambiguous ? BusSelection::kAmbiguous : BusSelection::kKeepDeclared;
  }

  bool declared_has_extra = false;
  bool square_has_extra = false;
  for (std::size_t i = 0; i < square.nets.size(); ++i) {
    if (declared.nets[i] == square.nets[i]) {
      continue;
    }
    if (declared.nets[i].has_value() && square.nets[i].has_value()) {
      return BusSelection::kAmbiguous;
    }
    declared_has_extra |= declared.nets[i].has_value();
    square_has_extra |= square.nets[i].has_value();
  }
  for (std::size_t i = 0; i < square.pins.size(); ++i) {
    if (declared.pins[i] == square.pins[i]) {
      continue;
    }
    if (declared.pins[i] != nullptr && square.pins[i] != nullptr) {
      return BusSelection::kAmbiguous;
    }
    declared_has_extra |= (declared.pins[i] != nullptr);
    square_has_extra |= (square.pins[i] != nullptr);
  }

  if (declared_has_extra && square_has_extra) {
    return BusSelection::kAmbiguous;
  }
  if (square_has_extra) {
    return BusSelection::kUseSquare;
  }
  return declared.has_ambiguous ? BusSelection::kAmbiguous : BusSelection::kKeepDeclared;
}

}  // namespace

SpefDelimiters SpefDelimiters::fromExchange(const spef::Exchange& exchange)
{
  SpefDelimiters delimiters;
  for (const auto& entry : exchange.header) {
    std::string chars;
    for (unsigned char ch : entry.value) {
      if (!std::isspace(ch)) {
        chars.push_back(static_cast<char>(ch));
      }
    }
    if (chars.empty()) {
      continue;
    }
    if (entry.key == "*DIVIDER") {
      delimiters.hierarchy = chars.front();
    } else if (entry.key == "*DELIMITER") {
      delimiters.pin = chars.front();
    } else if (entry.key == "*BUS_DELIMITER") {
      delimiters.bus = std::move(chars);
    }
  }
  return delimiters;
}

std::string SpefDelimiters::toFileKey(std::string_view layout_name) const
{
  std::string key;
  key.reserve(layout_name.size());
  for (std::size_t i = 0; i < layout_name.size(); ++i) {
    char ch = layout_name[i];
    if (ch == '/') {
      key.push_back(hierarchy);
    } else if (ch == ':') {
      key.push_back(pin);
    } else if (ch == '[') {
      key.push_back(bus.front());
    } else if (ch == ']') {
      if (bus.size() > 1) {
        key.push_back(bus[1]);
      }
    } else if (ch == '\\' && i + 1 < layout_name.size()) {
      const char next = layout_name[++i];
      // Match SpefReader::expandName(): retain backslash escapes before
      // structural delimiters and literal identifier characters.
      if (next == '\\' || next == hierarchy || next == pin || bus.find(next) != std::string::npos || isIdentifierChar(next)) {
        key.push_back('\\');
      }
      key.push_back(next);
    } else {
      if (ch == '\\' || ch == hierarchy || ch == pin || bus.find(ch) != std::string::npos) {
        key.push_back('\\');
      }
      key.push_back(ch);
    }
  }
  return key;
}

bool SpefNameResolver::prepare(LayoutData& layout, spef::Exchange& exchange, bool strict)
{
  _delimiters = SpefDelimiters::fromExchange(exchange);

  if (_delimiters.bus == "<>") {
    const auto header_it = std::find_if(exchange.header.rbegin(), exchange.header.rend(),
                                        [](const auto& entry) { return entry.key == "*BUS_DELIMITER"; });
    if (header_it != exchange.header.rend()) {
      const FileProbeResult declared = probeFileNames(layout, exchange, _delimiters);
      SpefDelimiters square_delimiters = _delimiters;
      square_delimiters.bus = "[]";
      FileProbeResult square;
      {
        ScopedHeaderValue temporary_bus(header_it->value, square_delimiters.bus);
        square = probeFileNames(layout, exchange, square_delimiters);
      }

      const BusSelection decision = selectBusSyntax(declared, square, strict);
      if (decision == BusSelection::kAmbiguous) {
        return false;
      }
      if (decision == BusSelection::kUseSquare) {
        _delimiters = std::move(square_delimiters);
        header_it->value = _delimiters.bus;
      }
    }
  }

  _net_index = buildNetIndex(layout, _delimiters);
  return true;
}

LookupResult<int32_t> SpefNameResolver::lookupNet(const std::string& raw_spef_name) const
{
  return _net_index.find(spef::stripQuotes(raw_spef_name));
}

UniqueNameIndex<const std::string*> SpefNameResolver::buildPinIndex(Net& net) const
{
  return buildNetPinIndex(net, _delimiters);
}

bool SpefNameResolver::isPinConnection(const spef::ConnEntry& conn)
{
  return conn.conn_type == spef::ConnectionType::kExternal
         || conn.conn_direction == spef::ConnectionDirection::kInput
         || conn.conn_direction == spef::ConnectionDirection::kOutput
         || conn.conn_direction == spef::ConnectionDirection::kInout;
}

}  // namespace ircx::run_rcx_from_topology

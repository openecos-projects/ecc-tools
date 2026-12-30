// SPDX-License-Identifier: MulanPSL-2.0
#include "LibParserStateTable.hh"

#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CppLibertyDriver.hh"
#include "Lib.hh"

namespace eccdb {
namespace {
auto stateTokens(std::string text) -> std::vector<std::string>
{
  std::istringstream stream(std::move(text));
  std::vector<std::string> tokens;
  for (std::string token; stream >> token;)
    tokens.push_back(std::move(token));
  return tokens;
}

auto parseStateTable(const LibSequential& group) -> std::optional<LibStateTable>
{
  if (group.state_variables.size() != 2 || group.attributes.size() != 1)
    return std::nullopt;
  LibStateTable table;
  table.input_nodes = stateTokens(group.state_variables[0]);
  table.internal_nodes = stateTokens(group.state_variables[1]);
  auto body = group.get_attribute("table");
  for (auto pos = body.find('\\'); pos != std::string::npos; pos = body.find('\\', pos + 1))
    if (pos + 1 < body.size() && (body[pos + 1] == '\n' || body[pos + 1] == '\r'))
      body[pos] = ' ';
  if (table.input_nodes.empty() || table.internal_nodes.empty() || body.empty() || body.back() == ',')
    return std::nullopt;
  std::istringstream rows(body);
  for (std::string row; std::getline(rows, row, ',');) {
    std::istringstream fields(row);
    std::vector<std::string> tokens;
    for (auto width : {table.input_nodes.size(), table.internal_nodes.size(), table.internal_nodes.size()}) {
      std::string field;
      if (!std::getline(fields, field, ':'))
        return std::nullopt;
      auto values = stateTokens(std::move(field));
      if (values.size() != width)
        return std::nullopt;
      tokens.insert(tokens.end(), values.begin(), values.end());
    }
    if (!fields.eof())
      return std::nullopt;
    table.rows.emplace_back(std::move(tokens));
  }
  return table;
}
}  // namespace

auto storeStateTable(LibCell& cell, const LibSequential& group) -> void
{
  if (cell.get_state_table())
    return;
  if (auto table = parseStateTable(group))
    cell.set_state_table(std::move(*table));
  else
    cell.set_unmodeled_resize_semantics();
}

auto finishStateTable(LibCell& cell, LibSequential& group) -> unsigned
{
  storeStateTable(cell, group);
  return 1;
}

auto applyInternalPortAttribute(LibPort* port, const char* attribute, void* value) -> bool
{
  if (port == nullptr || attribute == nullptr)
    return false;
  const std::string_view name(attribute);
  if (name != "internal_node" && name != "state_function")
    return false;
  auto* converted = liberty_convert_string_value(value);
  if (name == "internal_node")
    port->set_internal_node(converted->value);
  else
    port->set_state_function(converted->value);
  liberty_free_string_value(converted);
  return true;
}
}  // namespace eccdb

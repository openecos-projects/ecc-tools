#include "SpefText.hh"

#include <cerrno>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>

#include "utility/logger/Logger.hpp"

namespace spef {
namespace {

auto stripValuePunctuation(std::string_view value) -> std::string_view
{
  while (!value.empty() && (value.back() == ',' || value.back() == ';')) {
    value.remove_suffix(1);
  }
  return value;
}

}  // namespace

namespace text {

auto trimView(std::string_view value) -> std::string_view
{
  const auto first = value.find_first_not_of(" \t\n\r\f\v");
  if (first == std::string_view::npos) {
    return {};
  }

  const auto last = value.find_last_not_of(" \t\n\r\f\v");
  return value.substr(first, last - first + 1);
}

auto startsWith(std::string_view value,
                std::string_view prefix) -> bool
{
  return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

auto takeToken(std::string_view& value) -> std::string_view
{
  value = trimView(value);
  if (value.empty()) {
    return {};
  }

  const auto end = value.find_first_of(" \t\n\r\f\v");
  if (end == std::string_view::npos) {
    const auto token = value;
    value = {};
    return token;
  }

  const auto token = value.substr(0, end);
  value = value.substr(end + 1);
  return token;
}

auto parseDouble(std::string_view value) -> std::optional<double>
{
  value = stripValuePunctuation(trimView(value));
  if (value.empty()) {
    return std::nullopt;
  }

  const std::string text(value);
  char* end = nullptr;
  errno = 0;
  const double number = std::strtod(text.c_str(), &end);
  if (errno != 0 || end != text.c_str() + text.size()) {
    return std::nullopt;
  }
  return number;
}

auto parseInt(std::string_view value) -> std::optional<int>
{
  const auto number = parseDouble(value);
  if (!number.has_value()) {
    return std::nullopt;
  }
  return static_cast<int>(*number);
}

auto joinHeaderValues(const std::vector<std::string>& values) -> std::string
{
  std::string result;
  for (const auto& value : values) {
    if (!result.empty()) {
      result += ' ';
    }
    result += value;
  }
  return result;
}

auto startsWithNameIndex(const std::string& name) -> bool
{
  return name.size() >= 2
         && name.front() == '*'
         && std::isdigit(static_cast<unsigned char>(name[1]));
}

}  // namespace text

double toDouble(const char* text)
{
  return parseParValue(text).selected();
}

ParValue parseParValue(const char* text)
{
  ParValue value;
  if (text == nullptr) {
    return value;
  }

  auto parse_one = [](const char*& cursor) {
    errno = 0;
    char* end = nullptr;
    const double number = std::strtod(cursor, &end);
    if (errno != 0 || end == cursor) {
      return 0.0;
    }
    cursor = end;
    return number;
  };

  const char* cursor = text;
  value.first = parse_one(cursor);
  value.second = value.first;
  value.third = value.first;
  if (*cursor != ':') {
    return value;
  }

  ++cursor;
  value.second = parse_one(cursor);
  if (*cursor != ':') {
    return value;
  }

  ++cursor;
  value.third = parse_one(cursor);
  value.is_triple = true;
  return value;
}

int toInt(const char* text)
{
  if (text == nullptr) {
    return 0;
  }
  return static_cast<int>(std::strtol(text, nullptr, 10));
}

std::size_t toSize(const char* text)
{
  if (text == nullptr) {
    return 0;
  }
  return static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
}

std::string tokenToString(const char* text)
{
  return text == nullptr ? std::string{} : std::string{text};
}

std::string stripQuotes(std::string text)
{
  if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
    std::string result;
    result.reserve(text.size() - 2);
    for (std::size_t index = 1; index + 1 < text.size(); ++index) {
      if (text[index] == '\\' && index + 2 < text.size()) {
        result.push_back(text[++index]);
      } else {
        result.push_back(text[index]);
      }
    }
    return result;
  }
  return text;
}

ConnectionDirection parseDirection(const char* text)
{
  if (text == nullptr) {
    return ConnectionDirection::kUninitialized;
  }
  if (std::strcmp(text, "I") == 0) {
    return ConnectionDirection::kInput;
  }
  if (std::strcmp(text, "O") == 0) {
    return ConnectionDirection::kOutput;
  }
  if (std::strcmp(text, "B") == 0) {
    return ConnectionDirection::kInout;
  }
  return ConnectionDirection::kUninitialized;
}

ConnectionType parseConnectionType(const char* text)
{
  if (text == nullptr) {
    return ConnectionType::kUninitialized;
  }
  if (std::strcmp(text, "*P") == 0) {
    return ConnectionType::kExternal;
  }
  if (std::strcmp(text, "*I") == 0 || std::strcmp(text, "*N") == 0) {
    return ConnectionType::kInternal;
  }
  return ConnectionType::kInternal;
}

std::string removeEscapes(const std::string& name)
{
  std::string result;
  result.reserve(name.size());
  for (std::size_t index = 0; index < name.size(); ++index) {
    // SPEF identifiers use a slash only as an escape marker for the
    // following character.  Removing every slash merges a literal escaped
    // slash ("\\\\") with no slash at all.  Keep an unmatched trailing slash
    // visible rather than silently dropping input data.
    if (name[index] == '\\' && index + 1u < name.size()) {
      ++index;
    }
    result.push_back(name[index]);
  }
  return result;
}

namespace {

char firstNonSpace(const std::string& text, char fallback)
{
  for (unsigned char ch : text) {
    if (!std::isspace(ch)) {
      return static_cast<char>(ch);
    }
  }
  return fallback;
}

char declaredPinDelimiter(const Exchange& exchange)
{
  for (const auto& entry : exchange.header) {
    if (entry.key == "*DELIMITER") {
      return firstNonSpace(entry.value, ':');
    }
  }
  return ':';
}

std::string structuralDelimiters(const Exchange& exchange)
{
  char divider = '/';
  char delimiter = ':';
  std::string bus = "[]";
  for (const auto& entry : exchange.header) {
    if (entry.key == "*DIVIDER") {
      divider = firstNonSpace(entry.value, divider);
    } else if (entry.key == "*DELIMITER") {
      delimiter = firstNonSpace(entry.value, delimiter);
    } else if (entry.key == "*BUS_DELIMITER") {
      std::string parsed;
      for (unsigned char ch : entry.value) {
        if (!std::isspace(ch)) {
          parsed.push_back(static_cast<char>(ch));
        }
      }
      if (!parsed.empty()) {
        bus = std::move(parsed);
      }
    }
  }
  std::string delims;
  delims.push_back(divider);
  delims.push_back(delimiter);
  delims.push_back('\\');
  delims += bus;
  return delims;
}

std::string unescapeNonStructural(std::string_view name, const std::string& structural, bool mapped = false)
{
  std::string result;
  result.reserve(name.size());
  for (std::size_t idx = 0; idx < name.size(); ++idx) {
    if (name[idx] == '\\' && idx + 1 < name.size()) {
      const char next = name[idx + 1];
      // An escape before an identifier character in a map value quotes that
      // character. In a direct name or pin suffix the backslash is literal.
      if (structural.find(next) != std::string::npos) {
        result.push_back('\\');
      } else if (std::isalnum(static_cast<unsigned char>(next)) || next == '_') {
        if (!mapped)
          result.push_back('\\');
      }
      result.push_back(next);
      ++idx;
      continue;
    }
    result.push_back(name[idx]);
  }
  return result;
}

std::string expandNameWith(const Exchange& exchange, const std::string& name, char pin_delimiter, const std::string& structural)
{
  if (!text::startsWithNameIndex(name)) {
    return unescapeNonStructural(name, structural);
  }

  std::size_t index = 0;
  const char* end = name.data() + name.size();
  const auto [suffix, error] = std::from_chars(name.data() + 1, end, index);
  const auto map_it = exchange.index_to_name_map.find(index);
  if (error != std::errc{} || (suffix != end && (*suffix != pin_delimiter || suffix + 1 == end))
      || map_it == exchange.index_to_name_map.end()) {
    ECCLOG.warn(ecc::Loc::current(), exchange.file_name, " invalid or undefined NAME_MAP reference ", name);
    return name;
  }

  std::string expanded = unescapeNonStructural(map_it->second, structural, true);
  if (suffix != end) {
    expanded += unescapeNonStructural(std::string_view(suffix, end), structural);
  }
  return expanded;
}

}  // namespace

std::string expandName(const Exchange& exchange, const std::string& name, NameExpansion mode)
{
  if (mode == NameExpansion::kPreserveStructure) {
    return expandNameWith(exchange, name, declaredPinDelimiter(exchange), structuralDelimiters(exchange));
  }
  if (!text::startsWithNameIndex(name)) {
    return removeEscapes(name);
  }

  const std::size_t begin = 1;
  const std::size_t colon = name.find(':', begin);
  const std::size_t index = static_cast<std::size_t>(
      std::strtoull(name.substr(begin, colon - begin).c_str(), nullptr, 10));
  const auto map_it = exchange.index_to_name_map.find(index);
  if (map_it == exchange.index_to_name_map.end()) {
    return removeEscapes(name);
  }

  std::string expanded = removeEscapes(map_it->second);
  if (colon != std::string::npos) {
    // The suffix is still a SPEF identifier fragment.  It can therefore
    // contain escaped pin text rather than only a numeric parasitic node.
    expanded += removeEscapes(name.substr(colon));
  }
  return expanded;
}

void expandAllNames(Exchange& exchange, NameExpansion mode)
{
  const bool preserve = mode == NameExpansion::kPreserveStructure;
  const char delimiter = preserve ? declaredPinDelimiter(exchange) : ':';
  const std::string structural = preserve ? structuralDelimiters(exchange) : std::string{};
  const auto expand = [&](const std::string& name) {
    return preserve ? expandNameWith(exchange, name, delimiter, structural) : expandName(exchange, name);
  };
  for (auto& port : exchange.ports) {
    port.name = expand(port.name);
  }

  for (auto& net : exchange.nets) {
    const std::string current_net_name = net.name;
    net.name = expand(net.name);
    for (auto& conn : net.conns) {
      conn.pin_port_name = expand(conn.pin_port_name);
    }
    for (auto& cap : net.caps) {
      cap.node1 = expand(cap.node1);
      if (!cap.node2.empty()) {
        cap.node2 = expand(cap.node2);
      } else if (cap.node1 == current_net_name) {
        cap.node1 = net.name;
      }
    }
    for (auto& res : net.ress) {
      res.node1 = expand(res.node1);
      if (!res.node2.empty()) {
        res.node2 = expand(res.node2);
      }
    }
    for (auto& inductance : net.inductances) {
      inductance.node1 = expand(inductance.node1);
      if (!inductance.node2.empty()) {
        inductance.node2 = expand(inductance.node2);
      }
    }
  }

  for (auto& reduced_net : exchange.reduced_nets) {
    reduced_net.name = expand(reduced_net.name);
    for (auto& driver : reduced_net.drivers) {
      driver.pin_name = expand(driver.pin_name);
      for (auto& load : driver.loads) {
        load.pin_name = expand(load.pin_name);
      }
    }
  }
}

std::string getSpefCapUnit(const Exchange& exchange)
{
  for (const auto& header : exchange.header) {
    if (header.key == "*C_UNIT") {
      return header.value;
    }
  }
  return "";
}

std::string getSpefResUnit(const Exchange& exchange)
{
  for (const auto& header : exchange.header) {
    if (header.key == "*R_UNIT") {
      return header.value;
    }
  }
  return "";
}

}  // namespace spef

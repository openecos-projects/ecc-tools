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

std::string unescapeNonStructural(std::string_view name, const std::string& structural, bool mapped = false,
                                  bool* quoted_identifier = nullptr)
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
        else if (quoted_identifier)
          *quoted_identifier = true;
      }
      result.push_back(next);
      ++idx;
      continue;
    }
    result.push_back(name[idx]);
  }
  return result;
}

// Distinct entries can expand to the same text. Key by the original map index.
struct LiteralPrefixes
{
  std::vector<std::string>& names;
  std::unordered_map<std::size_t, std::uint32_t> ids;

  std::uint32_t intern(std::size_t index, const std::string& raw, const std::string& structural)
  {
    auto [it, inserted] = ids.try_emplace(index, names.size() + 1);
    if (inserted)
      names.push_back(unescapeNonStructural(raw, structural));
    return it->second;
  }
};

std::string expandNameWith(const Exchange& exchange, const std::string& name, char pin_delimiter, const std::string& structural,
                           NameOrigin* origin = nullptr, LiteralPrefixes* literals = nullptr)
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
    if (origin)
      origin->mapped_prefix_length = NameOrigin::kUnresolved;
    ECCLOG.warn(ecc::Loc::current(), exchange.file_name, " invalid or undefined NAME_MAP reference ", name);
    return name;
  }

  bool quoted_identifier = false;
  std::string expanded = unescapeNonStructural(map_it->second, structural, true, &quoted_identifier);
  if (origin) {
    origin->mapped_prefix_length = expanded.size();
    if (quoted_identifier && literals)
      origin->literal_prefix_id = literals->intern(index, map_it->second, structural);
  }
  if (suffix != end) {
    expanded += unescapeNonStructural(std::string_view(suffix, end), structural);
  }
  return expanded;
}

}  // namespace

std::string removeEscapes(const std::string& name)
{
  std::string result;
  result.reserve(name.size());
  for (std::size_t idx = 0; idx < name.size(); ++idx) {
    if (name[idx] == '\\' && idx + 1 < name.size()) {
      ++idx;
    }
    result.push_back(name[idx]);
  }
  return result;
}

std::string expandName(const Exchange& exchange, const std::string& name)
{
  return expandNameWith(exchange, name, declaredPinDelimiter(exchange), structuralDelimiters(exchange));
}

void expandAllNames(Exchange& exchange)
{
  if (exchange.names_expanded)
    return;
  const char pin_delimiter = declaredPinDelimiter(exchange);
  const std::string structural = structuralDelimiters(exchange);
  LiteralPrefixes literals{exchange.literal_prefixes, {}};
  const auto expand = [&](const std::string& name, NameOrigin* origin = nullptr) {
    return expandNameWith(exchange, name, pin_delimiter, structural, origin, &literals);
  };

  for (auto& port : exchange.ports) {
    port.name = expand(port.name, &port.origin);
  }

  for (auto& net : exchange.nets) {
    net.name = expand(net.name, &net.origin);
    for (auto& conn : net.conns) {
      conn.pin_port_name = expand(conn.pin_port_name, &conn.origin);
    }
    for (auto* elements : {&net.caps, &net.ress, &net.inductances}) {
      for (auto& element : *elements) {
        element.node1 = expand(element.node1, &element.node1_origin);
        if (!element.node2.empty())
          element.node2 = expand(element.node2, &element.node2_origin);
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
  exchange.names_expanded = true;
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

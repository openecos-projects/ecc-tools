// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// ***************************************************************************************
#include "ObjectFilter.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#if __has_include(<tcl8.6/tcl.h>)
#include <tcl8.6/tcl.h>
#else
#include <tcl.h>
#endif

namespace ista::sdc {

namespace {

std::string trimFilterText(std::string text)
{
  const std::size_t first = text.find_first_not_of(" \t\r\n");
  if (first == std::string::npos)
    return {};
  const std::size_t last = text.find_last_not_of(" \t\r\n");
  text = text.substr(first, last - first + 1);
  while (text.size() >= 2 && ((text.front() == '{' && text.back() == '}') || (text.front() == '(' && text.back() == ')'))) {
    int depth = 0;
    bool encloses_all = true;
    for (std::size_t index = 0; index < text.size(); ++index) {
      if (text[index] == text.front())
        ++depth;
      if (text[index] == text.back())
        --depth;
      if (depth == 0 && index + 1 < text.size()) {
        encloses_all = false;
        break;
      }
    }
    if (!encloses_all)
      break;
    text = trimFilterText(text.substr(1, text.size() - 2));
  }
  if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') || (text.front() == '\'' && text.back() == '\''))) {
    text = text.substr(1, text.size() - 2);
  }
  return text;
}

std::size_t findFilterOperator(const std::string& expression, std::string_view operation)
{
  int parentheses = 0;
  int braces = 0;
  char quote = '\0';
  for (std::size_t index = 0; index + operation.size() <= expression.size(); ++index) {
    const char value = expression[index];
    if (quote != '\0') {
      if (value == quote && (index == 0 || expression[index - 1] != '\\'))
        quote = '\0';
      continue;
    }
    if (value == '"' || value == '\'') {
      quote = value;
      continue;
    }
    if (value == '(')
      ++parentheses;
    if (value == ')')
      --parentheses;
    if (value == '{')
      ++braces;
    if (value == '}')
      --braces;
    if (parentheses == 0 && braces == 0 && expression.compare(index, operation.size(), operation) == 0)
      return index;
  }
  return std::string::npos;
}

bool parseFilterNumber(const std::string& text, double& value)
{
  char* end = nullptr;
  value = std::strtod(text.c_str(), &end);
  return end != text.c_str() && *end == '\0' && std::isfinite(value);
}

std::string toLowerCopy(std::string text)
{
  std::transform(text.begin(), text.end(), text.begin(), [](unsigned char value) { return static_cast<char>(std::tolower(value)); });
  return text;
}

}  // namespace

struct CompiledFilter::Node
{
  enum class Kind
  {
    kOr,
    kAnd,
    kNot,
    kMatch,
    kNotMatch,
    kEq,
    kNeq,
    kGe,
    kLe,
    kGt,
    kLt,
    kTruthy
  };
  Kind kind = Kind::kTruthy;
  std::unique_ptr<Node> left;
  std::unique_ptr<Node> right;
  std::string attribute;
  std::string expected;
  std::string raw_expression;
  std::optional<double> expected_number;
  Tcl_RegExp compiled_regexp = nullptr;
};

std::unique_ptr<CompiledFilter::Node> CompiledFilter::parseNode(Tcl_Interp* interp, const std::string& raw_expression, bool regexp, bool nocase)
{
  const std::string expression = trimFilterText(raw_expression);
  if (expression.empty())
    return nullptr;
  for (std::string_view operation : {std::string_view("||"), std::string_view("&&")}) {
    const std::size_t position = findFilterOperator(expression, operation);
    if (position != std::string::npos) {
      auto node = std::make_unique<Node>();
      node->kind = operation == "||" ? Node::Kind::kOr : Node::Kind::kAnd;
      node->left = parseNode(interp, expression.substr(0, position), regexp, nocase);
      node->right = parseNode(interp, expression.substr(position + operation.size()), regexp, nocase);
      return node;
    }
  }
  if (expression.front() == '!') {
    auto node = std::make_unique<Node>();
    node->kind = Node::Kind::kNot;
    node->left = parseNode(interp, expression.substr(1), regexp, nocase);
    return node;
  }

  for (std::string_view operation : {std::string_view("!~"), std::string_view("=~"), std::string_view("!="), std::string_view("=="), std::string_view(">="),
                                     std::string_view("<="), std::string_view(">"), std::string_view("<")}) {
    const std::size_t position = findFilterOperator(expression, operation);
    if (position == std::string::npos)
      continue;
    auto node = std::make_unique<Node>();
    node->attribute = trimFilterText(expression.substr(0, position));
    node->expected = trimFilterText(expression.substr(position + operation.size()));
    node->raw_expression = expression;
    if (operation == "=~" || operation == "!~") {
      node->kind = operation == "=~" ? Node::Kind::kMatch : Node::Kind::kNotMatch;
      if (regexp) {
        const std::string pattern = std::string(nocase ? "(?i)" : "") + "^(?:" + node->expected + ")$";
        node->compiled_regexp = Tcl_RegExpCompile(interp, pattern.c_str());
        if (node->compiled_regexp == nullptr) {
          throw std::invalid_argument("invalid filter regular expression: " + node->expected);
        }
      } else if (nocase) {
        node->expected = toLowerCopy(std::move(node->expected));
      }
      return node;
    }
    if (operation == "==" || operation == "!=") {
      node->kind = operation == "==" ? Node::Kind::kEq : Node::Kind::kNeq;
      return node;
    }
    double parsed = 0.0;
    if (parseFilterNumber(node->expected, parsed))
      node->expected_number = parsed;
    if (operation == ">=")
      node->kind = Node::Kind::kGe;
    else if (operation == "<=")
      node->kind = Node::Kind::kLe;
    else if (operation == ">")
      node->kind = Node::Kind::kGt;
    else
      node->kind = Node::Kind::kLt;
    return node;
  }
  auto node = std::make_unique<Node>();
  node->kind = Node::Kind::kTruthy;
  node->attribute = expression;
  return node;
}

bool CompiledFilter::evalNode(const Node* node, Tcl_Interp* interp, const AttributeLookup& lookup, bool regexp, bool nocase)
{
  if (!node)
    return true;
  using Kind = Node::Kind;
  switch (node->kind) {
    case Kind::kOr: {
      const bool left = evalNode(node->left.get(), interp, lookup, regexp, nocase);
      return left || evalNode(node->right.get(), interp, lookup, regexp, nocase);
    }
    case Kind::kAnd: {
      const bool left = evalNode(node->left.get(), interp, lookup, regexp, nocase);
      return left && evalNode(node->right.get(), interp, lookup, regexp, nocase);
    }
    case Kind::kNot:
      return !evalNode(node->left.get(), interp, lookup, regexp, nocase);
    case Kind::kTruthy: {
      const auto actual = lookup(node->attribute);
      return actual.has_value() && *actual != "false" && *actual != "0" && !actual->empty();
    }
    default:
      break;
  }
  const auto actual_opt = lookup(node->attribute);
  if (!actual_opt.has_value())
    throw std::invalid_argument("unknown filter attribute: " + node->attribute);
  const std::string& actual = *actual_opt;
  if (node->kind == Kind::kMatch || node->kind == Kind::kNotMatch) {
    bool match = false;
    if (regexp) {
      match = Tcl_RegExpExec(interp, node->compiled_regexp, actual.c_str(), actual.c_str()) == 1;
    } else if (nocase) {
      const std::string folded_actual = toLowerCopy(actual);
      match = Tcl_StringMatch(folded_actual.c_str(), node->expected.c_str()) != 0;
    } else {
      match = Tcl_StringMatch(actual.c_str(), node->expected.c_str()) != 0;
    }
    return node->kind == Kind::kMatch ? match : !match;
  }
  if (node->kind == Kind::kEq || node->kind == Kind::kNeq) {
    const bool match = actual == node->expected;
    return node->kind == Kind::kEq ? match : !match;
  }
  double left = 0.0;
  if (!node->expected_number.has_value() || !parseFilterNumber(actual, left)) {
    throw std::invalid_argument("numeric filter comparison requires numbers: " + node->raw_expression);
  }
  const double right = *node->expected_number;
  if (node->kind == Kind::kGe)
    return left >= right;
  if (node->kind == Kind::kLe)
    return left <= right;
  if (node->kind == Kind::kGt)
    return left > right;
  return left < right;
}

CompiledFilter::CompiledFilter(Tcl_Interp* interp, const std::string& expression, bool regexp, bool nocase)
    : _root(parseNode(interp, expression, regexp, nocase)), _interp(interp), _regexp(regexp), _nocase(nocase)
{
}

CompiledFilter::~CompiledFilter() = default;
CompiledFilter::CompiledFilter(CompiledFilter&&) noexcept = default;
CompiledFilter& CompiledFilter::operator=(CompiledFilter&&) noexcept = default;

bool CompiledFilter::empty() const
{
  return !_root;
}

bool CompiledFilter::matches(const AttributeLookup& lookup) const
{
  return evalNode(_root.get(), _interp, lookup, _regexp, _nocase);
}

bool matchesFilter(Tcl_Interp* interp, const std::string& expression, const std::map<std::string, std::string>& attributes, bool regexp, bool nocase)
{
  const CompiledFilter filter(interp, expression, regexp, nocase);
  if (filter.empty())
    return true;
  return filter.matches([&attributes](std::string_view key) -> std::optional<std::string> {
    const auto found = attributes.find(std::string(key));
    if (found == attributes.end())
      return std::nullopt;
    return found->second;
  });
}

}  // namespace ista::sdc

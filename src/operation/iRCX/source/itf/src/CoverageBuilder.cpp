#include <algorithm>
#include <set>

#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {

Status resistanceTables(const Field& field, Via& via)
{
  CoverageResistance result;
  result.post_etch = field.key == "RPV_VS_SI_COVERAGE";
  if (!field.modifiers.empty()) {
    const auto& option = field.modifiers.front();
    if (field.modifiers.size() != 1 || !isOneOf(option, {"UPPER_LAYER_ONLY", "LOWER_LAYER_ONLY"}))
      return fail(field, "invalid_option", "invalid coverage layer selector");
    result.layer = option == "UPPER_LAYER_ONLY" ? CoverageLayer::kUpper : CoverageLayer::kLower;
  }
  for (const auto& other : via.resistance_by_coverage) {
    if (other.post_etch != result.post_etch || result.layer == CoverageLayer::kBoth || other.layer == CoverageLayer::kBoth || other.layer == result.layer)
      return fail(field, "conflicting_resistance", "coverage tables require one basis and distinct upper and lower selectors");
  }
  const auto& children = field.children;
  if (!field.values.empty() || children.empty() || children.size() % 4)
    return fail(field, "invalid_table", "expected VIA_SIZE, COV_X, COV_Y and VALUES");
  std::set<std::pair<double, double>> sizes;
  for (std::size_t i = 0; i < children.size(); i += 4) {
    const auto& size = children[i];
    if (size.key != "VIA_SIZE" || !size.is_block || !numericRows(size, 2) || size.values.size() != 2 || children[i + 1].key != "COV_X"
        || children[i + 2].key != "COV_Y" || children[i + 3].key != "VALUES")
      return fail(size, "invalid_table", "expected VIA_SIZE {x y}, COV_X, COV_Y and VALUES in order");
    const double x = size.values[0].value, y = size.values[1].value;
    if (x <= 0 || y <= 0 || !sizes.emplace(x, y).second)
      return fail(size, "invalid_table", "via sizes must be positive and unique");
    Field grid;
    grid.key = field.key;
    grid.position = size.position;
    grid.children.assign(children.begin() + i + 1, children.begin() + i + 4);
    auto table = matrix(grid, "COV_X", "COV_Y", true);
    if (!table)
      return table.error;
    result.sizes.push_back({x, y, std::move(*table)});
  }
  via.resistance_by_coverage.push_back(std::move(result));
  return {};
}

template <std::size_t N>
Status parameters(const Field& field, std::string_view key, std::array<double, N>& values)
{
  if (field.key != key || !numericRows(field, N) || field.values.size() != N || !field.is_tuple)
    return fail(field, "invalid_table", "expected " + std::string(key) + " with " + std::to_string(N) + " parameters");
  for (std::size_t i = 0; i < N; ++i) {
    values[i] = field.values[i].value;
    if (key == "RPV" && values[i] <= 0)
      return fail(field, "invalid_value", "coverage resistances must be positive");
  }
  return {};
}

Result<ViaCoverageMode> coverageMode(const Field& field)
{
  using Mode = ViaCoverageMode;
  Mode result;
  if (field.key != "MODE" || !field.values.empty() || field.children.size() < 2 || field.children.size() > 3)
    return fail(field, "invalid_table", "MODE requires LANDING, COVERAGE and optional RPV");
  if (!field.modifiers.empty()) {
    const auto& options = field.modifiers;
    if (options.size() != 2 || !isOneOf(options[0], {"LANDING", "COVERAGE"}))
      return fail(field, "invalid_option", "expected a coverage side and direction");
    result.side = options[0] == "LANDING" ? Mode::Side::kLanding : Mode::Side::kCoverage;
    if (options[1] == "BIDIRECTIONAL")
      result.direction = Mode::Direction::kBidirectional;
    else if (options[1] == "HORIZONTAL")
      result.direction = Mode::Direction::kHorizontal;
    else if (options[1] == "VERTICAL")
      result.direction = Mode::Direction::kVertical;
    else
      return fail(field, "invalid_option", "invalid coverage direction");
  }
  if (auto status = parameters(field.children[0], "LANDING", result.landing); !status)
    return status.error;
  if (auto status = parameters(field.children[1], "COVERAGE", result.coverage); !status)
    return status.error;
  if (field.children.size() == 3) {
    if (auto status = parameters(field.children[2], "RPV", result.resistance.emplace()); !status)
      return status.error;
  }
  return result;
}

}  // namespace

Status buildViaCoverage(const Field& field, Via& via)
{
  if (field.key != "VIA_COVERAGE")
    return resistanceTables(field, via);
  if (field.children.empty())
    return fail(field, "invalid_table", "VIA_COVERAGE requires VIA_SIZE ranges");
  for (const auto& group : field.children) {
    if (group.key != "VIA_SIZE" || group.values.size() != 4 || group.children.empty())
      return fail(group, "invalid_table", "expected VIA_SIZE range with at least one MODE");
    ViaCoverageRange range{group.values[0].value, group.values[1].value, group.values[2].value, group.values[3].value, {}};
    if (range.xmin <= 0 || range.ymin <= 0 || range.xmin > range.xmax || range.ymin > range.ymax)
      return fail(group, "invalid_table", "invalid VIA_SIZE limits");
    for (const auto& previous : via.coverage)
      if (range.xmin <= previous.xmax && range.xmax >= previous.xmin && range.ymin <= previous.ymax && range.ymax >= previous.ymin)
        return fail(group, "invalid_table", "overlapping VIA_SIZE ranges");
    for (const auto& child : group.children) {
      auto mode = coverageMode(child);
      if (!mode)
        return mode.error;
      for (const auto& other : range.modes)
        if (other.side == mode->side && other.direction == mode->direction)
          return fail(child, "duplicate_field", "duplicate coverage MODE");
      range.modes.push_back(std::move(*mode));
    }
    via.coverage.push_back(std::move(range));
  }
  return {};
}

}  // namespace ircx::itf::detail

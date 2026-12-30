#include <algorithm>
#include <map>

#include "Builder.hpp"

namespace ircx::itf::detail {
namespace {

bool isDirection(std::string_view option)
{
  return isOneOf(option, {"PARALLEL_TO_REFERENCE", "PERPENDICULAR_TO_REFERENCE"});
}

Result<Orientation> orientation(const Field& field, std::optional<ReferenceDirection> reference)
{
  if (!reference || *reference == ReferenceDirection::kGate)
    return fail(field, "invalid_option", "directional tables require a horizontal or vertical REFERENCE_DIRECTION");
  const auto direction = std::ranges::find_if(field.modifiers, isDirection);
  if (direction == field.modifiers.end() || std::ranges::count_if(field.modifiers, isDirection) != 1)
    return fail(field, "invalid_option", "expected exactly one reference direction modifier");
  const bool vertical = (*reference == ReferenceDirection::kVertical) == (*direction == "PARALLEL_TO_REFERENCE");
  return vertical ? Orientation::kVertical : Orientation::kHorizontal;
}

bool sameAxes(const Table2D& first, const Table2D& second)
{
  return first.rows == second.rows && first.columns == second.columns;
}

Result<EtchTable> buildEtch(const Field& field, std::optional<ReferenceDirection> reference)
{
  EtchTable result;
  for (const auto& option : field.modifiers) {
    if (isDirection(option)) {
      auto direction = orientation(field, reference);
      if (!direction)
        return direction.error;
      result.orientation = *direction;
    } else {
      if (result.effect != EffectDomain::kBoth || !isOneOf(option, {"RESISTIVE_ONLY", "CAPACITIVE_ONLY", "ETCH_FROM_TOP"}))
        return fail(field, "invalid_option", "invalid or conflicting etch modifiers");
      result.from_top = option == "ETCH_FROM_TOP";
      result.effect = option == "RESISTIVE_ONLY" ? EffectDomain::kResistance : EffectDomain::kCapacitance;
    }
  }
  if (result.from_top && result.orientation)
    return fail(field, "invalid_option", "ETCH_FROM_TOP cannot be directional");
  auto selection = maskGroups(field, MaskUse::kEtch);
  if (!selection)
    return selection.error;
  result.masks.count = selection->count;
  std::map<MaskPair, std::size_t> indices;
  for (auto& group : selection->groups) {
    const auto& source = *group.data;
    if ((result.orientation || selection->count)
        && (!find(source, "WIDTHS") || !find(source, "SPACINGS") || std::ranges::any_of(source.children, [](const auto& list) { return !list.is_block; })))
      return fail(source, "invalid_table", "directional and masked etch require WIDTHS and SPACINGS");
    auto table = table2D(source, "WIDTHS", "SPACINGS");
    if (!table)
      return table.error;
    if (!selection->count) {
      result.table = std::move(*table);
      break;
    }
    const auto index = result.masks.groups.size();
    result.masks.groups.push_back({std::move(group.pairs), std::move(*table)});
    for (auto pair : result.masks.groups.back().pairs) {
      indices.emplace(pair, index);
      const auto reverse = indices.find({pair.second, pair.first});
      if (reverse != indices.end() && !sameAxes(result.masks.groups[reverse->second].data, result.masks.groups.back().data))
        return fail(source, "invalid_table", "reversed mask pairs must use identical width and spacing axes");
    }
  }
  return result;
}

Result<LineEndExtension> lineEnds(const Field& field, Orientation direction)
{
  LineEndExtension result{direction, {}, {}};
  if (!field.values.empty() || field.children.empty())
    return fail(field, "invalid_table", "expected line-end width tables");
  // The enclosure distance belongs to the whole definition, outside any mask group.
  Field body = field;
  if (const auto* enclosure = find(field, "VIA_ENCLOSURE_DISTANCE")) {
    auto value = scalar(*enclosure);
    if (!value || *value < 0 || &field.children.front() != enclosure)
      return fail(*enclosure, "invalid_value", "VIA_ENCLOSURE_DISTANCE must come first and be nonnegative");
    result.via_enclosure_distance = *value;
    body.children.erase(body.children.begin());
  }
  auto masks = maskGroups(body, MaskUse::kExtension);
  if (!masks)
    return masks.error;
  result.widths.count = masks->count;
  for (auto& group : masks->groups) {
    const auto& fields = group.data->children;
    if (!group.data->values.empty() || fields.size() < 2 || fields.front().key != "NUMBER_OF_WIDTHS")
      return fail(*group.data, "invalid_table", "expected NUMBER_OF_WIDTHS and WIDTH1 blocks");
    auto count = scalar(fields.front());
    if (!count || *count != static_cast<double>(fields.size() - 1))
      return fail(fields.front(), "invalid_table", "NUMBER_OF_WIDTHS must match the WIDTH1 blocks");
    auto& widths = result.widths.groups.emplace_back(std::move(group.pairs), std::vector<LineEndWidth>{}).data;
    for (std::size_t i = 1; i < fields.size(); ++i) {
      const auto& width = fields[i];
      if (!width.width || width.width->value <= 0 || (!widths.empty() && width.width->value <= widths.back().width))
        return fail(width, "invalid_table", "expected positive ascending WIDTH1 values");
      if (width.children.size() != 3 || width.children[0].key != "SPACINGS" || width.children[1].key != "WIDTH2S")
        return fail(width, "invalid_table", "expected SPACINGS, WIDTH2S and VALUES in order");
      auto values = matrix(width, "WIDTH2S", "SPACINGS");
      if (!values)
        return values.error;
      const auto& first = result.widths.groups.front().data;
      if (!first.empty() && !sameAxes(first.front().extension, *values))
        return fail(width, "invalid_table", "line-end tables require identical spacing and width axes");
      widths.push_back({width.width->value, std::move(*values)});
    }
    const auto& first = result.widths.groups.front().data;
    if (!std::ranges::equal(first, widths, {}, &LineEndWidth::width, &LineEndWidth::width))
      return fail(*group.data, "invalid_table", "line-end mask groups require identical WIDTH1 values");
  }
  return result;
}

Result<CutEndExtension> cutEnds(const Field& field, Orientation direction)
{
  auto masks = maskGroups(field, MaskUse::kExtension);
  if (!masks)
    return masks.error;
  CutEndExtension result{direction, {}};
  result.extensions.count = masks->count;
  for (auto& group : masks->groups) {
    const auto& children = group.data->children;
    if (children.size() != 2 || children.front().key != "SPACINGS" || !children[0].is_block || !children[1].is_block)
      return fail(*group.data, "invalid_table", "expected SPACINGS and VALUES");
    auto values = table2D(*group.data, "WIDTHS", "SPACINGS");
    if (!values)
      return values.error;
    Table1D table;
    for (std::size_t i = 0; i < values->columns.size(); ++i)
      table.entries.push_back({values->columns[i], values->values[i]});
    if (!result.extensions.groups.empty()
        && !std::ranges::equal(result.extensions.groups.front().data.entries, table.entries, {}, &Table1D::Entry::key, &Table1D::Entry::key))
      return fail(*group.data, "invalid_table", "cut-end tables require identical spacing axes");
    result.extensions.groups.push_back({std::move(group.pairs), std::move(table)});
  }
  return result;
}

}  // namespace

Status buildPatternTables(const Field& layer, Conductor& model, std::optional<ReferenceDirection> reference, std::vector<Diagnostic>& diagnostics)
{
  std::map<EffectDomain, unsigned> mask_counts;
  for (const auto& field : layer.children) {
    if (field.key == "ETCH_VS_WIDTH_AND_SPACING") {
      auto etch = buildEtch(field, reference);
      if (!etch)
        return etch.error;
      if (mask_counts.emplace(etch->effect, etch->masks.count).first->second != etch->masks.count)
        return fail(field, "invalid_table", "inconsistent NUMBER_OF_MASKS for this etch domain");
      model.has_top_etch |= etch->from_top;
      if (etch->from_top || etch->orientation || etch->masks.count) {
        const auto message = etch->from_top      ? "top-edge etch is unavailable"
                             : etch->masks.count ? "etch requires mask assignments"
                                                 : "etch requires wire orientation";
        deferEvaluation(field, etch->effect, message, model.evaluation_issues, diagnostics,
                        etch->from_top && !etch->masks.count ? EvaluationStage::kExtraction : EvaluationStage::kNominalStack);
      }
      model.etch_tables.push_back(std::move(*etch));
    } else if (isOneOf(field.key, {"LINE_END_EXTENSION_TABLE", "CUT_END_EXTENSION_TABLE"})) {
      auto direction = orientation(field, reference);
      if (!direction)
        return direction.error;
      if (field.modifiers.size() != 1)
        return fail(field, "invalid_option", "extension tables only accept a direction modifier");
      if (field.key == "LINE_END_EXTENSION_TABLE") {
        auto result = lineEnds(field, *direction);
        if (!result)
          return result.error;
        model.line_end_extension = std::move(*result);
      } else {
        auto result = cutEnds(field, *direction);
        if (!result)
          return result.error;
        model.cut_end_extension = std::move(*result);
      }
      deferEvaluation(field, EffectDomain::kBoth, "line-end geometry is unavailable", model.evaluation_issues, diagnostics);
    }
  }

  const auto& line = model.line_end_extension;
  const auto& cut = model.cut_end_extension;
  if (cut && (!line || cut->orientation != line->orientation || cut->extensions.count != line->widths.count))
    return fail(layer, "invalid_option", "CUT_END_EXTENSION_TABLE requires a matching LINE_END_EXTENSION_TABLE");
  const EtchTable* pending = nullptr;
  for (const auto& table : model.etch_tables) {
    if (line) {
      if (!table.orientation || table.orientation == line->orientation)
        return fail(layer, "invalid_option", "etch and line-end extension must use opposite directions");
    } else if (pending) {
      if (!table.orientation || table.orientation == pending->orientation || table.effect != pending->effect)
        return fail(layer, "invalid_option", "directional etch requires opposite directions in the same effect domain");
      pending = nullptr;
    } else if (table.orientation) {
      pending = &table;
    }
  }
  if (pending)
    return fail(layer, "missing_field", "directional etch requires a complementary table");
  return {};
}

}  // namespace ircx::itf::detail

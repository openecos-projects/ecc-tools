#include <algorithm>
#include <cmath>

#include "Builder.hpp"

namespace ircx::itf::detail {
Result<EffectDomain> effect(const Field& field)
{
  if (field.modifiers.size() > 1)
    return fail(field, "invalid_option", "conflicting effect options");
  if (field.modifiers.empty())
    return EffectDomain::kBoth;
  const auto& option = field.modifiers.front();
  if (option == "RESISTIVE_ONLY")
    return EffectDomain::kResistance;
  if (option == "CAPACITIVE_ONLY")
    return EffectDomain::kCapacitance;
  if (option == "ETCH_FROM_TOP" && field.key == "ETCH_VS_WIDTH_AND_SPACING")
    return EffectDomain::kCapacitance;
  return fail(field, "invalid_option", "invalid effect option for " + field.key);
}
namespace {
Result<std::vector<double>> axis(const Field* field)
{
  if (!field)
    return std::vector<double>{0};  // Independent of the missing dimension.
  if (field->values.empty() || !field->children.empty() || field->reference)
    return fail(*field, "invalid_table", "axis must be a nonempty numeric list");
  std::vector<double> values;
  for (const auto& q : field->values) {
    auto value = finiteValue(q, *field);
    if (!value)
      return value.error;
    if (isOneOf(field->key, {"DENSITIES", "SI_DENSITIES"})) {
      if (*value < 0 || *value > 1)
        return fail(*field, "invalid_table", "densities must be within [0,1]");
    } else if (auto valid = positive(*value, *field); !valid)
      return valid.error;
    if (!values.empty() && *value <= values.back())
      return fail(*field, "invalid_table", "axis must be strictly increasing");
    values.push_back(*value);
  }
  return values;
}
}  // namespace
Result<Table2D> table2D(const Field& field, std::string_view row, std::string_view column, bool positive_values, Table2D* second)
{
  auto unique = uniqueFields(field);
  if (!unique)
    return unique.error;
  for (const auto& child : field.children)
    if (!isOneOf(child.key, {row, column, "VALUES"}) || !child.modifiers.empty())
      return fail(child, "invalid_table", "unexpected table field " + child.key);
  const auto* rows = find(field, row);
  const auto* columns = find(field, column);
  const auto* data = find(field, "VALUES");
  if ((!rows && !columns) || !data || !field.values.empty() || field.reference)
    return fail(field, "invalid_table", "table requires an axis and VALUES");
  auto row_values = axis(rows);
  if (!row_values)
    return row_values.error;
  auto column_values = axis(columns);
  if (!column_values)
    return column_values.error;
  const std::size_t stride = second ? 2 : 1;
  const std::size_t cells = row_values->size() * column_values->size();
  if (!data->children.empty() || data->reference || data->values.size() != cells * stride)
    return fail(*data, "invalid_table", "matrix dimensions do not match axes");
  std::vector<double> values;
  values.reserve(cells);
  if (second) {
    *second = Table2D{*row_values, *column_values, {}};
    second->values.reserve(cells);
  }
  for (std::size_t i = 0; i < data->values.size(); i += stride) {
    const auto& q = data->values[i];
    auto value = finiteValue(q, *data);
    if (!value)
      return value.error;
    if (positive_values) {
      auto valid = positive(*value, *data);
      if (!valid)
        return valid.error;
    }
    values.push_back(*value);
    if (second)
      second->values.push_back(data->values[i + 1].value);
  }
  return Table2D{std::move(*row_values), std::move(*column_values), std::move(values)};
}
Status table1D(const Field& field, Table1D& first, Table1D* second, bool positive_values)
{
  const std::size_t stride = second ? 3 : 2;
  if (field.values.empty() || field.values.size() % stride || !field.children.empty() || field.reference || !field.modifiers.empty())
    return fail(field, "invalid_table", "expected complete numeric rows");
  double previous = 0;
  for (std::size_t i = 0; i < field.values.size(); i += stride) {
    auto key = finiteValue(field.values[i], field);
    if (!key)
      return key.error;
    auto valid = positive(*key, field);
    if (!valid)
      return valid;
    if (i && *key <= previous)
      return fail(field, "invalid_table", "axis must be strictly increasing");
    previous = *key;
    auto value = finiteValue(field.values[i + 1], field);
    if (!value)
      return value.error;
    if (positive_values) {
      auto status = positive(*value, field);
      if (!status)
        return status;
    }
    first.entries.emplace_back(*key, *value);
    if (second) {
      auto other = finiteValue(field.values[i + 2], field);
      if (!other)
        return other.error;
      second->entries.emplace_back(*key, *other);
    }
  }
  return {};
}

Status numericRows(const Field& field, std::size_t stride, bool allow_modifiers)
{
  if (field.values.empty() || field.values.size() % stride || field.reference || !field.children.empty() || !field.name.empty())
    return fail(field, "invalid_table", "expected complete numeric rows");
  if (!allow_modifiers && !field.modifiers.empty())
    return fail(field, "invalid_option", "table does not accept modifiers");
  for (const auto& quantity : field.values) {
    auto value = finiteValue(quantity, field);
    if (!value)
      return value.error;
  }
  return {};
}

namespace {

Status contactEtch(const Field& field)
{
  auto unique = uniqueFields(field);
  if (!unique)
    return unique;
  auto domain = effect(field);
  if (!domain)
    return domain.error;
  if (*domain != EffectDomain::kCapacitance)
    return fail(field, "invalid_option", "contact etch requires CAPACITIVE_ONLY");
  if (!field.values.empty() || field.reference)
    return fail(field, "invalid_table", "contact etch requires table fields");
  auto validate_table = [&](const Field& table) -> Status {
    if (!find(table, "CONTACT_TO_CONTACT_SPACINGS") || !find(table, "GATE_TO_CONTACT_SPACINGS"))
      return fail(table, "invalid_table", "contact etch requires both spacing axes");
    auto values = table2D(table, "CONTACT_TO_CONTACT_SPACINGS", "GATE_TO_CONTACT_SPACINGS");
    if (!values)
      return values.error;
    return {};
  };
  const auto* count = find(field, "NUMBER_OF_TABLES");
  if (!count)
    return validate_table(field);
  auto number = scalar(*count);
  if (!number)
    return number.error;
  if (*number < 1 || std::floor(*number) != *number || *number != static_cast<double>(field.children.size() - 1))
    return fail(*count, "invalid_table", "NUMBER_OF_TABLES must match the named table count");
  for (const auto& table : field.children) {
    if (&table == count)
      continue;
    if (!table.modifiers.empty())
      return fail(table, "invalid_option", "named contact table does not accept modifiers");
    auto valid = validate_table(table);
    if (!valid)
      return valid;
  }
  return {};
}
}  // namespace

Status validateDeferredModel(const Field& field)
{
  if (field.key == "ETCH_VS_CONTACT_AND_GATE_SPACINGS")
    return contactEtch(field);
  if (field.key == "WIDTH_SI_VS_WIDTH_AND_SPACING") {
    auto table = table2D(field, "WIDTHS", "SPACINGS", true);
    if (!table)
      return table.error;
    return {};
  }
  if (field.key == "RPV_VS_NUM") {
    Table1D table;
    auto valid = table1D(field, table, nullptr, true);
    if (!valid)
      return valid;
    for (std::size_t i = 0; i < field.values.size(); i += 2)
      if (std::floor(field.values[i].value) != field.values[i].value)
        return fail(field, "invalid_table", "via counts must be integers");
    return {};
  }
  if (field.key == "THICKNESS_VS_DENSITY_AND_WIDTH") {
    const auto density = find(field, "SI_DENSITIES") ? "SI_DENSITIES" : "DENSITIES";
    const auto width = find(field, "SI_WIDTHS") ? "SI_WIDTHS" : "WIDTHS";
    if (!find(field, density) || !find(field, width))
      return fail(field, "invalid_table", "density and width axes are required");
    auto values = table2D(field, density, width);
    if (!values)
      return values.error;
    for (double change : values->values)
      if (change <= -1)
        return fail(field, "invalid_value", "fractional thickness change must be greater than -1");
    return {};
  }
  if (field.key == "THICKNESS_VS_DENSITY")
    return numericRows(field, 2, true);
  if (field.key == "BOTTOM_THICKNESS_VS_SI_WIDTH")
    return numericRows(field, 2, true);
  if (field.key == "DENSITY_BOX_WEIGHTING_FACTOR")
    return numericRows(field, 2);
  return fail(field, "unknown_field", "unsupported deferred model " + field.key);
}
}  // namespace ircx::itf::detail

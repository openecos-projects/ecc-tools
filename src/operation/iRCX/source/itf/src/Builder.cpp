#include "Builder.hpp"

#include <algorithm>
#include <cmath>
#include <set>

namespace ircx::itf::detail {
std::string upper(std::string_view text)
{
  std::string result(text);
  for (char& c : result) {
    if (c >= 'a' && c <= 'z')
      c = static_cast<char>(c - 'a' + 'A');
  }
  return result;
}
bool isOneOf(std::string_view key, std::initializer_list<std::string_view> keys)
{
  return std::find(keys.begin(), keys.end(), key) != keys.end();
}
Failure fail(const Field& field, std::string code, std::string message)
{
  return {std::move(code), field.position, field.key, std::move(message)};
}
const Field* find(const Field& field, std::string_view key)
{
  for (const auto& child : field.children)
    if (child.key == key)
      return &child;
  return nullptr;
}
Status uniqueFields(const Field& field, std::initializer_list<std::string_view> repeatable)
{
  std::set<std::string> seen;
  for (const auto& child : field.children) {
    if (!seen.insert(child.key).second && !isOneOf(child.key, repeatable))
      return fail(child, "duplicate_field", "duplicate " + child.key);
  }
  return {};
}
Result<double> finiteValue(const Quantity& quantity, const Field& field)
{
  if (!std::isfinite(quantity.value))
    return Failure{"invalid_number", quantity.position, field.key, "value is not finite"};
  return quantity.value;
}
Result<double> scalar(const Field& field)
{
  if (field.is_tuple || field.is_block || field.values.size() != 1 || field.reference || !field.children.empty() || !field.modifiers.empty())
    return fail(field, "invalid_value", "expected one numeric value for " + field.key);
  return finiteValue(field.values.front(), field);
}
Status positive(double value, const Field& field)
{
  if (!std::isfinite(value) || value <= 0)
    return fail(field, "invalid_value", field.key + " must be positive and finite");
  return {};
}
void ignored(const Field& field, std::vector<Diagnostic>& diagnostics)
{
  diagnostics.push_back(
      {Severity::kWarning, "unused_metadata", {}, field.position, field.position, field.key, field.key + " is not used by the current evaluator"});
}
void deferEvaluation(const Field& field, EffectDomain effect, std::string message, std::vector<EvaluationIssue>& issues, std::vector<Diagnostic>& diagnostics,
                     EvaluationStage stage)
{
  issues.push_back({field.key, effect, std::move(message), stage});
  diagnostics.push_back(
      {Severity::kWarning, "unevaluated_model", {}, field.position, field.position, field.key, field.key + " was validated but " + issues.back().message});
}

Result<std::string> reference(const Field& field)
{
  if (!field.reference || field.reference->empty())
    return fail(field, "invalid_value", field.key + " requires one name");
  return *field.reference;
}

Result<LayerType> layerType(const Field& field)
{
  auto value = reference(field);
  if (!value)
    return value.error;
  const auto type = upper(*value);
  if (type == "ROUTING")
    return LayerType::kRouting;
  if (type == "GATE")
    return LayerType::kGate;
  if (type == "FIELD_POLY")
    return LayerType::kFieldPoly;
  if (type == "DIFFUSION")
    return LayerType::kDiffusion;
  if (type == "BUMP")
    return LayerType::kBump;
  if (type == "TRENCH_CONTACT")
    return LayerType::kTrenchContact;
  if (type == "CAPACITOR")
    return LayerType::kCapacitor;
  if (type == "RESISTOR")
    return LayerType::kResistor;
  if (type == "TALL_CONTACT")
    return LayerType::kTallContact;
  if (type == "ROUTING_VIA")
    return LayerType::kRoutingVia;
  return fail(field, "invalid_value", "unknown LAYER_TYPE " + *value);
}

namespace {
Status readGlobal(const Field& field, Globals& globals)
{
  const auto& key = field.key;
  if (key == "TECHNOLOGY" || key == "USE_SI_DENSITY" || key == "REFERENCE_DIRECTION") {
    const auto name = reference(field);
    if (!name)
      return name.error;
    const auto value = upper(*name);
    if (key == "TECHNOLOGY") {
      globals.technology = *name;
    } else if (key == "USE_SI_DENSITY") {
      if (!isOneOf(value, {"YES", "NO"}))
        return fail(field, "invalid_value", "USE_SI_DENSITY requires YES or NO");
      globals.use_si_density = value == "YES";
    } else if (value == "VERTICAL")
      globals.reference_direction = ReferenceDirection::kVertical;
    else if (value == "HORIZONTAL")
      globals.reference_direction = ReferenceDirection::kHorizontal;
    else if (value == "GATE")
      globals.reference_direction = ReferenceDirection::kGate;
    else
      return fail(field, "invalid_value", "REFERENCE_DIRECTION requires VERTICAL, HORIZONTAL or GATE");
    return {};
  }
  if (!isOneOf(key, {"GLOBAL_TEMPERATURE", "HALF_NODE_SCALE_FACTOR", "BACKGROUND_ER", "DROP_FACTOR_LATERAL_SPACING"}))
    return fail(field, "unknown_field", "unsupported process field " + key);
  const auto value = scalar(field);
  if (!value)
    return value.error;
  if (key == "GLOBAL_TEMPERATURE")
    globals.temperature_c = *value;
  else if (key == "DROP_FACTOR_LATERAL_SPACING") {
    if (*value < 0.5 || *value > 4.0)
      return fail(field, "invalid_value", key + " must be within [0.5, 4.0]");
    globals.drop_lateral_spacing = *value;
  } else {
    if (auto valid = positive(*value, field); !valid)
      return valid;
    if (key == "HALF_NODE_SCALE_FACTOR")
      globals.half_node_scale = *value;
    else
      globals.background_er = *value;
  }
  return {};
}

constexpr std::string_view kProcessFields[] = {"PROCESS_FOUNDRY", "PROCESS_NODE", "PROCESS_TYPE", "PROCESS_VERSION", "PROCESS_CORNER"};

Result<ProcessInfo> readProcessInfo(const Document& document, std::size_t start)
{
  if (start == 0 || document[start - 1].key != "TECHNOLOGY")
    return fail(document[start], "invalid_process_info", "process description must immediately follow TECHNOLOGY");
  for (std::size_t j = 0; j < std::size(kProcessFields); ++j) {
    if (start + j >= document.size() || document[start + j].key != kProcessFields[j])
      return fail(document[std::min(start + j, document.size() - 1)], "invalid_process_info", "expected " + std::string(kProcessFields[j]));
  }
  auto foundry = reference(document[start]);
  if (!foundry)
    return foundry.error;
  auto node = scalar(document[start + 1]);
  if (!node)
    return node.error;
  if (*node < 0)
    return fail(document[start + 1], "invalid_process_info", "PROCESS_NODE must be nonnegative");
  auto type = reference(document[start + 2]);
  if (!type)
    return type.error;
  auto version = scalar(document[start + 3]);
  if (!version)
    return version.error;
  if (*version < 0)
    return fail(document[start + 3], "invalid_process_info", "PROCESS_VERSION must be nonnegative");
  auto corner = reference(document[start + 4]);
  if (!corner)
    return corner.error;
  return ProcessInfo{std::move(*foundry), *node, std::move(*type), *version, std::move(*corner)};
}

bool validLayerName(std::string_view name)
{
  const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
  return !name.empty() && letter(name.front()) && std::ranges::all_of(name, [&](char c) { return letter(c) || (c >= '0' && c <= '9') || c == '_'; });
}

Status addLayer(Technology& model, const Field& field, bool strict, std::vector<Diagnostic>& diagnostics)
{
  using Kind = LayerRef::Kind;
  if (strict) {
    for (const auto& property : field.children)
      if (property.key.starts_with("GATE_TO_") || property.key == "ETCH_VS_CONTACT_AND_GATE_SPACINGS")
        return fail(property, "unknown_field", "unsupported gate-level field " + property.key);
  }
  if (field.key == "CONDUCTOR") {
    if (strict && (!find(field, "WMIN") || !find(field, "SMIN")))
      return fail(field, "missing_field", "conductor requires WMIN and SMIN");
    auto conductor = buildConductor(field, strict, model.globals.reference_direction, diagnostics);
    if (!conductor)
      return conductor.error;
    model.declaration_order.push_back({Kind::kConductor, model.conductors.size()});
    model.conductors.push_back(std::move(*conductor));
  } else if (field.key == "DIELECTRIC") {
    auto dielectric = buildDielectric(field, strict, diagnostics);
    if (!dielectric)
      return dielectric.error;
    model.declaration_order.push_back({Kind::kDielectric, model.dielectrics.size()});
    model.dielectrics.push_back(std::move(*dielectric));
  } else if (field.key == "TSV") {
    auto tsv = buildTsv(field, diagnostics);
    if (!tsv)
      return tsv.error;
    model.declaration_order.push_back({Kind::kTsv, model.tsvs.size()});
    model.tsvs.push_back(std::move(*tsv));
  } else {
    if (strict && (!find(field, "FROM") || !find(field, "TO") || (!find(field, "AREA") && !find(field, "RPV_VS_AREA"))))
      return fail(field, "missing_field", "via requires FROM, TO and AREA or RPV_VS_AREA");
    auto via = buildVia(field, diagnostics);
    if (!via)
      return via.error;
    model.declaration_order.push_back({Kind::kVia, model.vias.size()});
    model.vias.push_back(std::move(*via));
  }
  return {};
}
}  // namespace

Result<Technology> buildTechnology(const Document& document, const ParseOptions& options, std::vector<Diagnostic>& diagnostics)
{
  Technology model;
  // Directional geometry can precede its global reference in an abbreviated file.
  for (const auto& field : document) {
    if (field.key == "REFERENCE_DIRECTION") {
      if (auto status = readGlobal(field, model.globals); !status)
        return status.error;
      break;
    }
  }
  std::set<std::string> layers, globals;
  for (std::size_t i = 0; i < document.size(); ++i) {
    const auto& field = document[i];
    if (isOneOf(field.key, {"CONDUCTOR", "DIELECTRIC", "VIA", "TSV"})) {
      if (field.name.empty())
        return fail(field, "invalid_layer", "layer name must not be empty");
      if (options.strict && !validLayerName(field.name))
        return fail(field, "invalid_layer", "layer name must match [A-Za-z][A-Za-z0-9_]*");
      if (!layers.insert(field.name).second)
        return fail(field, "duplicate_layer", "duplicate layer " + field.name);
      auto status = addLayer(model, field, options.strict, diagnostics);
      if (!status) {
        status.error.field = field.key + "[" + field.name + "]." + status.error.field;
        return status.error;
      }
    } else if (field.key.starts_with("PROCESS_")) {
      auto info = readProcessInfo(document, i);
      if (!info)
        return info.error;
      model.globals.process_info = std::move(*info);
      i += std::size(kProcessFields) - 1;
    } else if (field.key == "SUBSTRATE") {
      ignored(field, diagnostics);
    } else {
      if (!globals.insert(field.key).second)
        return fail(field, "duplicate_field", "duplicate " + field.key);
      if (field.key != "REFERENCE_DIRECTION") {
        if (auto status = readGlobal(field, model.globals); !status)
          return status.error;
      }
    }
  }
  if (model.conductors.empty() && model.vias.empty())
    return Failure{"empty_process", {}, {}, "document contains no conductor or via resistance model"};
  if (options.strict && (model.globals.technology.empty() || !model.globals.reference_direction))
    return Failure{"missing_field", {}, {}, "strict ITF requires TECHNOLOGY and REFERENCE_DIRECTION"};
  if (auto status = applyDefaults(model, document); !status)
    return status.error;
  if (auto status = resolveStack(model, document, options.strict); !status)
    return status.error;
  return model;
}

}  // namespace ircx::itf::detail

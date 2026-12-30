#pragma once

#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "ircx/itf/Reader.hpp"

namespace ircx::itf::detail {

struct Quantity
{
  double value;
  Position position;
};

// Private syntax records live only until the typed technology has been built.
struct Field
{
  std::string key;
  std::string name;
  std::optional<std::string> reference;
  std::vector<Quantity> values;
  std::vector<std::size_t> row_sizes;
  std::vector<std::pair<Quantity, Quantity>> mask_pairs;
  std::optional<Quantity> width;
  bool is_block = false;
  bool is_tuple = false;
  std::vector<std::string> modifiers;
  std::vector<Field> children;
  Position position;
};
using Document = std::vector<Field>;

struct Failure
{
  std::string code;
  Position position;
  std::string field;
  std::string message;
  std::optional<Position> end = std::nullopt;
};

template <typename T>
struct [[nodiscard]] Result
{
  std::optional<T> value;
  Failure error;

  Result(T data) : value(std::move(data)) {}
  Result(Failure failure) : error(std::move(failure)) {}
  explicit operator bool() const { return value.has_value(); }
  T& operator*() { return *value; }
  T* operator->() { return &*value; }
  const T& operator*() const { return *value; }
  const T* operator->() const { return &*value; }
};

struct [[nodiscard]] Status
{
  Failure error;
  Status() = default;
  Status(Failure failure) : error(std::move(failure)) {}
  explicit operator bool() const { return error.code.empty(); }
};

Result<Document> parseSyntax(std::string_view input, const ParseOptions& options);
Result<Technology> buildTechnology(const Document& document, const ParseOptions& options, std::vector<Diagnostic>& diagnostics);
Status applyDefaults(Technology& model, const Document& document);
Status resolveStack(Technology& model, const Document& document, bool strict);
std::string upper(std::string_view text);
Result<std::string> reference(const Field& field);
Result<LayerType> layerType(const Field& field);
Result<Dielectric> buildDielectric(const Field& layer, bool strict, std::vector<Diagnostic>& diagnostics);
Result<Tsv> buildTsv(const Field& layer, std::vector<Diagnostic>& diagnostics);
Status buildViaCoverage(const Field& field, Via& via);
enum class MaskUse
{
  kEtch,
  kExtension,
  kScaling
};
Result<MaskTables<const Field*>> maskGroups(const Field& field, MaskUse use);
Result<Table1D> pairs(const Field& field);
Result<Table2D> matrix(const Field& field, std::string_view row, std::string_view column, bool positive_values = false);
Status buildPatternTables(const Field& layer, Conductor& model, std::optional<ReferenceDirection> reference_direction, std::vector<Diagnostic>& diagnostics);
Status buildConductorGeometry(const Field& layer, Conductor& model, bool strict, std::vector<Diagnostic>& diagnostics);
bool isOneOf(std::string_view key, std::initializer_list<std::string_view> keys);
Failure fail(const Field& field, std::string code, std::string message);
const Field* find(const Field& field, std::string_view key);
Status uniqueFields(const Field& field, std::initializer_list<std::string_view> repeatable = {});
Result<double> finiteValue(const Quantity& quantity, const Field& field);
Result<double> scalar(const Field& field);
Status positive(double value, const Field& field);
Status numericRows(const Field& field, std::size_t stride, bool allow_modifiers = false);
Status validateDeferredModel(const Field& field);
Result<ThicknessPolynomial> buildThicknessPolynomial(const Field& field);
Status resolveThicknessPolynomial(Conductor& model, const Field& layer, bool use_si_density);
Result<EffectDomain> effect(const Field& field);
Result<Table2D> table2D(const Field& field, std::string_view row, std::string_view column, bool positive_values = false, Table2D* second = nullptr);
Status table1D(const Field& field, Table1D& first, Table1D* second = nullptr, bool positive_values = false);
Result<Conductor> buildConductor(const Field& field, bool strict, std::optional<ReferenceDirection> reference_direction, std::vector<Diagnostic>& diagnostics);
Result<Via> buildVia(const Field& field, std::vector<Diagnostic>& diagnostics);
void ignored(const Field& field, std::vector<Diagnostic>& diagnostics);
void deferEvaluation(const Field& field, EffectDomain effect, std::string message, std::vector<EvaluationIssue>& issues, std::vector<Diagnostic>& diagnostics,
                     EvaluationStage stage = EvaluationStage::kNominalStack);

}  // namespace ircx::itf::detail

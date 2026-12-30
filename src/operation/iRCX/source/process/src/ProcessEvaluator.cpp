#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

#include "ircx/process/Evaluator.hpp"

namespace ircx::process {
namespace {
bool positive(double value)
{
  return std::isfinite(value) && value > 0;
}
double spacing(double value)
{
  return value < 0 ? std::numeric_limits<double>::infinity() : value;
}
bool applies(itf::EffectDomain table, itf::EffectDomain query)
{
  return table == itf::EffectDomain::kBoth || table == query;
}
Result<double> temperatureAdjusted(double base, double temperature, double nominal, double first, double second, const std::string& description)
{
  const double delta = temperature - nominal;
  const double factor = 1 + first * delta + second * delta * delta;
  if (!positive(factor))
    return std::string("invalid resistance temperature factor");
  const double resistance = base * factor;
  if (!positive(resistance))
    return "invalid " + description;
  return resistance;
}
}  // namespace

const itf::EvaluationIssue* findEvaluationIssue(std::span<const itf::EvaluationIssue> issues, itf::EffectDomain effect)
{
  for (const auto& issue : issues)
    if (applies(issue.effect, effect))
      return &issue;
  return nullptr;
}

Result<void> validateProcessEvaluation(const itf::Technology& technology, itf::EffectDomain effect, itf::EvaluationStage stage, CapacitanceScope scope)
{
  if (effect != itf::EffectDomain::kResistance && effect != itf::EffectDomain::kCapacitance)
    return std::string("process validation requires one effect domain");
  auto check = [&](const auto& layers) -> Result<void> {
    for (const auto& layer : layers)
      for (const auto& issue : layer.evaluation_issues)
        if (applies(issue.effect, effect) && issue.stage <= stage)
          return "cannot evaluate " + layer.name + ": " + issue.field + ": " + issue.message;
    return {};
  };
  if (effect == itf::EffectDomain::kCapacitance && scope == CapacitanceScope::kViasOnly)
    return check(technology.vias);
  if (auto status = check(technology.tsvs); !status)
    return status;
  if (technology.stack) {
    for (const auto& issue : technology.stack->evaluation_issues)
      if (applies(issue.effect, effect) && issue.stage <= stage)
        return "cannot evaluate stack: " + issue.field + ": " + issue.message;
  }
  if (auto status = check(technology.dielectrics); !status)
    return status;
  if (auto status = check(technology.conductors); !status)
    return status;
  if (effect == itf::EffectDomain::kCapacitance && scope == CapacitanceScope::kWiresOnly)
    return {};
  return check(technology.vias);
}

Result<double> queryDielectricPermittivity(const itf::Dielectric& film, double si_spacing)
{
  if (!positive(si_spacing) || !positive(film.er))
    return "invalid dielectric spacing or permittivity on " + film.name;
  if (!film.er_table.empty())
    return "ER_TABLE requires a device type on " + film.name;
  // Each entry is an inclusive upper spacing bound. Beyond the last bound use ER.
  const auto& entries = film.er_by_si_spacing.entries;
  const auto entry = std::ranges::lower_bound(entries, si_spacing, {}, &itf::Table1D::Entry::key);
  return entry == entries.end() ? film.er : entry->value;
}

Result<double> queryTsvResistance(const itf::Tsv& tsv, double temperature)
{
  if (!positive(tsv.resistivity) || !positive(tsv.thickness) || !positive(tsv.area))
    return "invalid TSV dimensions or resistivity on " + tsv.name;
  return temperatureAdjusted(tsv.resistivity * tsv.thickness / tsv.area, temperature, tsv.nominal_c, tsv.crt1, tsv.crt2, "TSV resistance on " + tsv.name);
}

Result<double> queryClassifiedViaResistance(const itf::ViaCoverageMode& mode, CoverageClass landing, CoverageClass coverage)
{
  const auto row = static_cast<std::size_t>(landing), column = static_cast<std::size_t>(coverage);
  if (!mode.resistance || row >= 4 || column >= 4)
    return std::string("missing VIA_COVERAGE resistance for this classification");
  const double value = (*mode.resistance)[4 * row + column];
  if (!positive(value))
    return std::string("invalid VIA_COVERAGE resistance");
  return value;
}

Result<double> queryViaCoverageResistance(const itf::Via& via, const ViaCoverageQuery& query)
{
  if (!positive(query.x) || !positive(query.y) || via.resistance_by_coverage.empty())
    return "invalid coverage query or missing coverage tables for " + via.name;
  if (!via.coverage.empty())
    return "VIA_COVERAGE requires a classified mode for " + via.name;
  double best = std::numeric_limits<double>::infinity();
  for (const auto& table : via.resistance_by_coverage) {
    if (table.post_etch != query.post_etch)
      return "incorrect coverage geometry basis for " + via.name;
    auto match = [&](double x, double y) { return std::ranges::find_if(table.sizes, [&](const auto& size) { return size.x == x && size.y == y; }); };
    auto size = match(query.x, query.y);
    const bool rotate = size == table.sizes.end();
    if (rotate)
      size = match(query.y, query.x);
    if (size == table.sizes.end())
      continue;
    constexpr auto infinity = std::numeric_limits<double>::infinity();
    CoverageBox box{infinity, infinity};
    auto intersect = [&](const std::optional<CoverageBox>& enclosure) {
      if (!enclosure || !positive(enclosure->x) || !positive(enclosure->y))
        return false;
      box.x = std::min(box.x, enclosure->x);
      box.y = std::min(box.y, enclosure->y);
      return true;
    };
    if ((table.layer != itf::CoverageLayer::kLower && !intersect(query.upper)) || (table.layer != itf::CoverageLayer::kUpper && !intersect(query.lower)))
      return "missing or invalid enclosure for " + via.name;
    if (rotate)
      std::swap(box.x, box.y);
    const auto resistance = size->resistance.query(box.x, box.y);
    if (!resistance || !positive(*resistance))
      return "invalid coverage resistance for " + via.name;
    best = std::min(best, *resistance);
  }
  if (positive(best))
    return best;
  const double area = query.x * query.y;
  if (positive(area)) {
    if (auto fallback = via.resistance_by_area.queryReciprocal(area); fallback && positive(*fallback))
      return *fallback;
  }
  return "no matching VIA_SIZE or RPV_VS_AREA fallback for " + via.name;
}

void queryConductorTmprCoeff(const itf::Conductor& conductor, double width, double& crt1, double& crt2)
{
  const auto& t = conductor.temperature;
  crt1 = t.crt1_by_width.query(width).value_or(t.crt1);
  crt2 = t.crt2_by_width.query(width).value_or(t.crt2);
}

void queryViaTmprCoeff(const itf::Via& via, double area, double& crt1, double& crt2)
{
  const auto& t = via.temperature;
  crt1 = t.crt1_by_area.query(area).value_or(t.crt1);
  crt2 = t.crt2_by_area.query(area).value_or(t.crt2);
}

Result<double> queryViaResistance(const itf::Via& via, double area)
{
  if (const auto* issue = findEvaluationIssue(via.evaluation_issues, itf::EffectDomain::kResistance))
    return "cannot evaluate via " + via.name + ": " + issue->field + ": " + issue->message;
  if (!positive(area))
    return "invalid resistance cut area for via " + via.name;
  if (via.resistance > 0.0) {
    if (!positive(via.area))
      return "RPV requires a positive finite AREA for via " + via.name;
    // The reference cut area applies only to scalar RPV.
    const double resistance = via.resistance * (via.area / area);
    if (!positive(resistance))
      return "invalid area-scaled resistance for via " + via.name;
    return resistance;
  }
  const auto resistance = via.resistance_by_area.queryReciprocal(area);
  if (!resistance)
    return "missing via resistance table: " + via.name;
  return *resistance;
}

Result<itf::ViaEtch> queryViaEtch(const itf::Via& via, itf::EffectDomain effect, double width, double length)
{
  if (effect != itf::EffectDomain::kResistance && effect != itf::EffectDomain::kCapacitance)
    return std::string("via geometry query requires one effect domain");
  if (const auto* issue = findEvaluationIssue(via.evaluation_issues, effect))
    return "cannot evaluate via " + via.name + ": " + issue->field + ": " + issue->message;
  if (!positive(width) || !positive(length))
    return "invalid etch query dimensions for via " + via.name;
  itf::ViaEtch etch;
  for (const auto& table : via.etch_tables) {
    if (!applies(table.effect, effect))
      continue;
    const auto dl = table.length_table.query(width, length);
    const auto dw = table.width_table.query(width, length);
    if (!dl || !dw)
      return "missing or out-of-range via etch table: " + via.name;
    etch.length += *dl;
    etch.width += *dw;
  }
  if (!std::isfinite(etch.length) || !std::isfinite(etch.width))
    return "nonfinite etch for via " + via.name;
  return etch;
}

namespace {
Result<EffectiveWireGeometry> initialGeometry(const itf::Conductor& conductor, const WireGeometryQuery& query, itf::EffectDomain domain)
{
  if (domain != itf::EffectDomain::kResistance && domain != itf::EffectDomain::kCapacitance)
    return std::string("geometry query requires one effect domain");
  const auto& name = conductor.name;
  if (const auto* issue = findEvaluationIssue(conductor.evaluation_issues, domain))
    return "cannot evaluate conductor " + name + ": " + issue->field + ": " + issue->message;
  if (!positive(query.width))
    return "invalid drawn width on " + name;
  if (!positive(conductor.thickness))
    return "invalid thickness on " + name;
  if (!std::isfinite(query.lower_spacing) || !std::isfinite(query.upper_spacing))
    return std::string("nonfinite wire spacing");
  double fractional_change = 0;
  for (const auto& table : conductor.thickness_change_tables) {
    if (!applies(table.effect, domain))
      continue;
    const auto change = table.table.query(query.width, std::min(spacing(query.lower_spacing), spacing(query.upper_spacing)));
    if (!change || !std::isfinite(*change))
      return "invalid thickness variation table on " + name;
    fractional_change += *change;
  }
  const double thickness = conductor.thickness * (1 + fractional_change);
  if (!positive(thickness))
    return "invalid effective thickness on " + name;
  return EffectiveWireGeometry{query.width, thickness};
}
Result<EffectiveWireGeometry> etchStep(const itf::EtchTable& table, EffectiveWireGeometry geometry, double lower, double upper)
{
  const auto lower_etch = table.table.query(geometry.width, spacing(lower));
  const auto upper_etch = table.table.query(geometry.width, spacing(upper));
  if (!lower_etch || !upper_etch || !std::isfinite(*lower_etch) || !std::isfinite(*upper_etch))
    return std::string("invalid etch table");
  geometry.width -= *lower_etch + *upper_etch;
  geometry.center_shift += (*lower_etch - *upper_etch) / 2;
  if (!positive(geometry.width) || !std::isfinite(geometry.center_shift))
    return std::string("invalid geometry after etch table");
  return geometry;
}
Result<EffectiveWireGeometry> scalarEtch(const itf::Conductor& conductor, EffectiveWireGeometry geometry, itf::EffectDomain domain)
{
  const double scalar = conductor.etch + (domain == itf::EffectDomain::kResistance ? conductor.resistive_only_etch : conductor.capacitive_only_etch);
  geometry.width -= 2 * scalar;
  if (!positive(geometry.width))
    return std::string(domain == itf::EffectDomain::kResistance ? "invalid resistance wire width after ETCH/RESISTIVE_ONLY_ETCH on "
                                                                : "invalid capacitance wire width after ETCH/CAPACITIVE_ONLY_ETCH on ")
           + conductor.name;
  return geometry;
}
}  // namespace
Result<EffectiveWireGeometry> evaluateWireGeometry(const itf::Conductor& conductor, const WireGeometryQuery& query, itf::EffectDomain domain)
{
  auto result = initialGeometry(conductor, query, domain);
  if (!result)
    return result.error;
  double lower = query.lower_spacing, upper = query.upper_spacing;
  for (const auto& table : conductor.etch_tables) {
    if (!applies(table.effect, domain))
      continue;
    const auto previous = *result;
    result = etchStep(table, previous, lower, upper);
    if (!result)
      return result.error + " on " + conductor.name;
    const double shrink = (previous.width - result->width) / 2;
    const double shift = result->center_shift - previous.center_shift;
    if (lower >= 0)
      lower += shrink + shift;
    if (upper >= 0)
      upper += shrink - shift;
    if ((query.lower_spacing >= 0 && lower < -1e-12) || (query.upper_spacing >= 0 && upper < -1e-12))
      return "overlapping wires after etch on " + conductor.name;
  }
  const auto final = scalarEtch(conductor, *result, domain);
  if (!final)
    return final.error;
  const double shrink = (result->width - final->width) / 2;
  if ((query.lower_spacing >= 0 && lower + shrink < -1e-12) || (query.upper_spacing >= 0 && upper + shrink < -1e-12))
    return "overlapping wires after scalar etch on " + conductor.name;
  auto geometry = finalizeWireGeometry(conductor, query, *final, domain);
  if (!geometry)
    return geometry.error;
  const double side_expansion = std::abs(geometry->side_tangent) * geometry->thickness / 2;
  if ((query.lower_spacing >= 0 && lower + shrink - side_expansion < -1e-12) || (query.upper_spacing >= 0 && upper + shrink - side_expansion < -1e-12))
    return "final sidewalls overlap fixed neighbors on " + conductor.name;
  return geometry;
}

namespace {
const EffectiveWireSegment* segmentAt(const std::vector<EffectiveWireSegment>& segments, double coordinate)
{
  const auto it
      = std::lower_bound(segments.begin(), segments.end(), coordinate, [](const EffectiveWireSegment& segment, double point) { return segment.end <= point; });
  return it != segments.end() && it->start <= coordinate ? &*it : nullptr;
}

enum class ProfileView : std::uint8_t
{
  kDrawn,
  kEtched,
  kResistanceClamped
};

Result<WireGeometryQuery> profileQuery(std::span<const WireGeometryInput> wires, const WireGeometryProfiles& profiles, std::size_t wire_index,
                                       const EffectiveWireSegment& segment, ProfileView view)
{
  const auto& wire = wires[wire_index];
  const auto& span = wire.spans[segment.source_span];
  WireGeometryQuery query{segment.geometry.width};
  for (bool lower : {true, false}) {
    const auto neighbor_index = lower ? span.lower_neighbor : span.upper_neighbor;
    if (neighbor_index == kNoWireNeighbor)
      continue;
    const auto& neighbor = wires[neighbor_index];
    const EffectiveWireSegment* adjacent = nullptr;
    if (view != ProfileView::kDrawn) {
      adjacent = segmentAt(profiles[neighbor_index], (segment.start + segment.end) / 2);
      if (!adjacent || adjacent->start > segment.start + 1e-12 || adjacent->end < segment.end - 1e-12)
        return std::string("neighbor geometry does not cover wire span");
    }
    const double center = wire.center + segment.geometry.center_shift;
    const double neighbor_center = neighbor.center + (adjacent ? adjacent->geometry.center_shift : 0);
    const double neighbor_width = adjacent ? adjacent->geometry.width : neighbor.width;
    const double gap = (lower ? center - neighbor_center : neighbor_center - center) - (segment.geometry.width + neighbor_width) / 2;
    const double drawn_gap = (lower ? wire.center - neighbor.center : neighbor.center - wire.center) - (wire.width + neighbor.width) / 2;
    const bool clamp_closed = view == ProfileView::kResistanceClamped;
    if (!std::isfinite(gap) || (!clamp_closed && drawn_gap > 1e-12 && gap < -1e-12 && !sameWireOwner(wire, neighbor)))
      return std::string("etch creates overlapping or nonfinite adjacent wire geometry");
    (lower ? query.lower_spacing : query.upper_spacing) = std::max(0.0, gap);
  }
  return query;
}

Result<WireGeometryProfiles> etchProfiles(std::span<const WireGeometryInput> wires, itf::EffectDomain domain, EtchDimensions dimensions, ProfileView output)
{
  if (domain != itf::EffectDomain::kResistance && domain != itf::EffectDomain::kCapacitance)
    return std::string("geometry query requires one effect domain");
  std::size_t stage_count = 0;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    if (!wire.conductor || !positive(wire.width) || !std::isfinite(wire.center) || wire.spans.empty())
      return "invalid wire geometry input " + std::to_string(i);
    stage_count = std::max(stage_count, wire.conductor->etch_tables.size());
    double previous_end = -std::numeric_limits<double>::infinity();
    for (const auto& span : wire.spans) {
      if (!std::isfinite(span.start) || !std::isfinite(span.end) || span.end <= span.start || span.start < previous_end)
        return "invalid or unsorted wire span on " + wire.conductor->name;
      previous_end = span.end;
      for (auto neighbor : {span.lower_neighbor, span.upper_neighbor}) {
        if (neighbor == kNoWireNeighbor)
          continue;
        if (neighbor >= wires.size() || neighbor == i || wires[neighbor].conductor != wire.conductor)
          return std::string("invalid neighbor index or mismatched process layer");
      }
    }
  }
  WireGeometryProfiles profiles(wires.size());
  for (std::size_t i = 0; i < wires.size(); ++i) {
    const auto& wire = wires[i];
    for (std::size_t j = 0; j < wire.spans.size(); ++j) {
      const auto& span = wire.spans[j];
      EffectiveWireSegment segment{j, span.start, span.end, {wire.width, wire.conductor->thickness}};
      if (dimensions == EtchDimensions::kCrossSection) {
        const auto query = profileQuery(wires, profiles, i, segment, ProfileView::kDrawn);
        if (!query)
          return query.error + " on wire " + std::to_string(i);
        const auto geometry = initialGeometry(*wire.conductor, *query, domain);
        if (!geometry)
          return geometry.error;
        segment.geometry = *geometry;
      }
      profiles[i].push_back(segment);
    }
  }
  // The final pass records gaps from the completed scalar-etch snapshot.
  for (std::size_t stage = 0; stage <= stage_count + 1; ++stage) {
    WireGeometryProfiles next(wires.size());
    for (std::size_t i = 0; i < wires.size(); ++i) {
      const auto& wire = wires[i];
      const auto& tables = wire.conductor->etch_tables;
      // A following etch table needs physical spacing. Once this layer's
      // tables finish, additional stages on other layers must not affect it.
      const auto view = stage < tables.size() ? ProfileView::kEtched : output;
      for (const auto& segment : profiles[i]) {
        const auto& span = wire.spans[segment.source_span];
        std::vector<double> boundaries{segment.start, segment.end};
        for (auto neighbor : {span.lower_neighbor, span.upper_neighbor}) {
          if (neighbor == kNoWireNeighbor)
            continue;
          const auto& adjacent = profiles[neighbor];
          auto it = std::lower_bound(adjacent.begin(), adjacent.end(), segment.start,
                                     [](const EffectiveWireSegment& item, double point) { return item.end <= point; });
          for (; it != adjacent.end() && it->start < segment.end; ++it) {
            if (it->start > segment.start)
              boundaries.push_back(it->start);
            if (it->end < segment.end)
              boundaries.push_back(it->end);
          }
        }
        std::sort(boundaries.begin(), boundaries.end());
        boundaries.erase(std::unique(boundaries.begin(), boundaries.end()), boundaries.end());
        for (std::size_t j = 1; j < boundaries.size(); ++j) {
          auto piece = segment;
          piece.start = boundaries[j - 1];
          piece.end = boundaries[j];
          const auto query = profileQuery(wires, profiles, i, piece, view);
          if (!query)
            return query.error + " on wire " + std::to_string(i);
          if (stage < tables.size() && applies(tables[stage].effect, domain)) {
            const auto geometry = etchStep(tables[stage], piece.geometry, query->lower_spacing, query->upper_spacing);
            if (!geometry)
              return geometry.error + " on " + wire.conductor->name;
            piece.geometry = *geometry;
          } else if (stage == stage_count) {
            const auto geometry = scalarEtch(*wire.conductor, piece.geometry, domain);
            if (!geometry)
              return geometry.error;
            piece.geometry = *geometry;
          }
          piece.lower_spacing = query->lower_spacing;
          piece.upper_spacing = query->upper_spacing;
          next[i].push_back(piece);
        }
      }
    }
    profiles = std::move(next);
  }
  return profiles;
}
}  // namespace

Result<WireGeometryProfiles> evaluateWireEtchProfiles(std::span<const WireGeometryInput> wires, itf::EffectDomain domain, EtchDimensions dimensions)
{
  return etchProfiles(wires, domain, dimensions, ProfileView::kEtched);
}

Result<WireGeometryProfiles> evaluateResistanceEtchProfiles(std::span<const WireGeometryInput> wires)
{
  return etchProfiles(wires, itf::EffectDomain::kResistance, EtchDimensions::kCrossSection, ProfileView::kResistanceClamped);
}

Result<WireGeometryProfiles> evaluateWireGeometryProfiles(std::span<const WireGeometryInput> wires, itf::EffectDomain domain)
{
  auto profiles = evaluateWireEtchProfiles(wires, domain);
  if (!profiles)
    return profiles.error;
  for (std::size_t i = 0; i < wires.size(); ++i) {
    for (auto& segment : (*profiles)[i]) {
      const auto geometry = finalizeWireGeometry(*wires[i].conductor, {wires[i].width}, segment.geometry, domain);
      if (!geometry)
        return geometry.error;
      segment.geometry = *geometry;
    }
  }
  const auto valid = validateWireGeometryProfiles(wires, *profiles, domain);
  if (!valid)
    return valid.error;
  return profiles;
}
Result<double> evaluateWireResistance(const itf::Conductor& conductor, const WireGeometryQuery& query, double length, double temperature,
                                      double nominal_temperature)
{
  const auto geometry = evaluateWireGeometry(conductor, query, itf::EffectDomain::kResistance);
  if (!geometry)
    return geometry.error;
  return evaluateWireResistanceFromGeometry(conductor, query, *geometry, length, temperature, nominal_temperature);
}
Result<double> evaluateWireResistanceFromGeometry(const itf::Conductor& conductor, const WireGeometryQuery& query, const EffectiveWireGeometry& geometry,
                                                  double length, double temperature, double nominal_temperature,
                                                  std::optional<itf::WireResistanceModel> selection)
{
  const auto model = selection.value_or(conductor.resistance_model);
  if (const auto* issue = findEvaluationIssue(conductor.evaluation_issues, itf::EffectDomain::kResistance))
    return "cannot evaluate conductor " + conductor.name + ": " + issue->field + ": " + issue->message;
  if (!positive(geometry.width) || !positive(geometry.thickness))
    return std::string("invalid finalized wire geometry");
  if (!std::isfinite(query.lower_spacing) || !std::isfinite(query.upper_spacing))
    return std::string("nonfinite wire spacing");
  const auto& name = conductor.name;
  if (!positive(length))
    return "invalid wire length on " + name;
  const double width = geometry.width, thickness = geometry.thickness;
  const double space = std::min(spacing(query.lower_spacing), spacing(query.upper_spacing));
  double rho = 0, sheet = 0;
  std::optional<double> table;
  bool rho_table = false;
  switch (model) {
    case itf::WireResistanceModel::kResistivity:
      rho = conductor.resistivity;
      break;
    case itf::WireResistanceModel::kSheet:
      sheet = conductor.sheet_resistance;
      break;
    case itf::WireResistanceModel::kSheetByWidth:
      table = conductor.sheet_resistance_by_width.query(width);
      break;
    case itf::WireResistanceModel::kSheetByWidthSpacing:
      table = conductor.sheet_resistance_by_width_spacing.query(width, space);
      break;
    case itf::WireResistanceModel::kResistivityByWidthSpacing:
      table = conductor.resistivity_by_width_spacing.query(width, space);
      rho_table = true;
      break;
    case itf::WireResistanceModel::kResistivityByWidthThickness:
      table = conductor.resistivity_by_width_thickness.query(thickness, width);
      rho_table = true;
      break;
    case itf::WireResistanceModel::kNone:
      return "missing resistance model on " + name;
  }
  if (model != itf::WireResistanceModel::kResistivity && model != itf::WireResistanceModel::kSheet) {
    if (!table)
      return "missing or out-of-range resistance table on " + name;
    if (!positive(*table))
      return "invalid resistance value on " + name;
    (rho_table ? rho : sheet) = *table;
  }
  const double base = rho > 0 ? rho * length / (width * thickness) : sheet * length / width * conductor.thickness / thickness;
  double first = 0, second = 0;
  queryConductorTmprCoeff(conductor, width, first, second);
  const double nominal = conductor.temperature.has_explicit_t0 ? conductor.temperature.nominal_c : nominal_temperature;
  return temperatureAdjusted(base, temperature, nominal, first, second, "wire resistance on " + name);
}
Result<double> evaluateViaResistance(const itf::Via& via, double width, double length, double temperature, double nominal_temperature)
{
  const auto& name = via.name;
  if (const auto* issue = findEvaluationIssue(via.evaluation_issues, itf::EffectDomain::kResistance))
    return "cannot evaluate via " + name + ": " + issue->field + ": " + issue->message;
  if (!positive(width))
    return "invalid via width on " + name;
  if (!positive(length))
    return "invalid via length on " + name;
  const auto etch = queryViaEtch(via, itf::EffectDomain::kResistance, width, length);
  if (!etch)
    return etch.error;
  width -= 2 * etch->width;
  length -= 2 * etch->length;
  if (!positive(width))
    return "invalid via width after etch on " + name;
  if (!positive(length))
    return "invalid via length after etch on " + name;
  const double area = width * length;
  if (!positive(area))
    return "invalid via area on " + name;
  auto base = queryViaResistance(via, area);
  if (!base)
    return base.error;
  if (!positive(*base))
    return "invalid resistance value on " + name;
  double first = 0, second = 0;
  queryViaTmprCoeff(via, area, first, second);
  const double nominal = via.temperature.has_explicit_t0 ? via.temperature.nominal_c : nominal_temperature;
  return temperatureAdjusted(*base, temperature, nominal, first, second, "via resistance on " + name);
}
}  // namespace ircx::process

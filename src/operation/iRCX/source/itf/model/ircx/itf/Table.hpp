// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ircx::itf {

enum class EffectDomain
{
  kNone,
  kBoth,
  kResistance,
  kCapacitance
};

// Builders validate strictly increasing axes. Queries clamp to the endpoints.
struct Table1D
{
  struct Entry
  {
    double key;
    double value;
  };
  std::vector<Entry> entries;

  [[nodiscard]] std::optional<double> query(double key) const
  {
    return interpolate(key, [](double low, double high, double alpha) { return std::lerp(low, high, alpha); });
  }

  // RPV_VS_AREA stores positive resistances. Interpolate conductance and return resistance.
  [[nodiscard]] std::optional<double> queryReciprocal(double key) const
  {
    return interpolate(key, [](double low, double high, double alpha) { return 1.0 / std::lerp(1.0 / low, 1.0 / high, alpha); });
  }

 private:
  std::optional<double> interpolate(double key, auto between) const
  {
    if (entries.empty() || std::isnan(key))
      return std::nullopt;
    if (key <= entries.front().key)
      return entries.front().value;
    if (key >= entries.back().key)
      return entries.back().value;
    const auto high = std::ranges::lower_bound(entries, key, {}, &Entry::key);
    if (high->key == key)
      return high->value;
    const auto low = std::prev(high);
    return between(low->value, high->value, (key - low->key) / (high->key - low->key));
  }
};

struct Table2D
{
  std::vector<double> rows;
  std::vector<double> columns;
  std::vector<double> values;  // Row major.

  [[nodiscard]] std::optional<double> query(double row, double column) const
  {
    if (rows.empty() || columns.empty() || std::isnan(row) || std::isnan(column) || values.size() / rows.size() != columns.size()
        || values.size() % rows.size() != 0)
      return std::nullopt;
    const auto r = bracket(rows, row);
    const auto c = bracket(columns, column);
    const auto interpolate = [&](std::size_t index) {
      const auto offset = index * columns.size();
      const double low = values[offset + c.low];
      return c.low == c.high ? low : std::lerp(low, values[offset + c.high], c.ratio);
    };
    const double low = interpolate(r.low);
    return r.low == r.high ? low : std::lerp(low, interpolate(r.high), r.ratio);
  }

 private:
  struct Bracket
  {
    std::size_t low;
    std::size_t high;
    double ratio;
  };

  static Bracket bracket(const std::vector<double>& axis, double value)
  {
    if (value <= axis.front())
      return {0, 0, 0};
    if (value >= axis.back())
      return {axis.size() - 1, axis.size() - 1, 0};
    const auto high = static_cast<std::size_t>(std::lower_bound(axis.begin(), axis.end(), value) - axis.begin());
    if (axis[high] == value)
      return {high, high, 0};
    return {high - 1, high, (value - axis[high - 1]) / (axis[high] - axis[high - 1])};
  }
};

enum class Orientation
{
  kHorizontal,
  kVertical
};

using MaskPair = std::pair<unsigned, unsigned>;

template <class T>
struct MaskGroup
{
  // An empty selection denotes the single table of an uncolored layer.
  std::vector<MaskPair> pairs;
  T data;
};

template <class T>
struct MaskTables
{
  unsigned count = 0;
  std::vector<MaskGroup<T>> groups;
};

struct EtchTable
{
  EffectDomain effect = EffectDomain::kBoth;
  Table2D table;
  std::optional<Orientation> orientation = std::nullopt;
  MaskTables<Table2D> masks = {};
  bool from_top = false;
};

struct ViaEtchTable
{
  EffectDomain effect = EffectDomain::kBoth;
  Table2D length_table;
  Table2D width_table;
};

struct ViaEtch
{
  double length = 0.0;
  double width = 0.0;
};

// Some models still have a well-defined nominal cross section. Their constraints
// must be enforced when the geometry is consumed for extraction.
enum class EvaluationStage
{
  kNominalStack,
  kExtraction
};

struct EvaluationIssue
{
  std::string field;
  EffectDomain effect = EffectDomain::kBoth;
  std::string message;
  EvaluationStage stage = EvaluationStage::kNominalStack;
};

}  // namespace ircx::itf

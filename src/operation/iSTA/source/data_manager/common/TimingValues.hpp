// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include "common/AnalysisType.hpp"
#include "common/EnumTable.hpp"
#include "common/TransType.hpp"
namespace ista {
using AnalysisEdgeValues = EnumTable<double, AnalysisType, TransType>;
using ArcDelayValues = EnumTable<double, AnalysisType, TransType, TransType>;
using TransitionValues = EnumTable<TransType, TransType>;
struct TimingArcValues : ArcDelayValues {
  using ArcDelayValues::operator=;
  bool operator==(const TimingArcValues& other) const { return ArcDelayValues::operator==(static_cast<const ArcDelayValues&>(other)); }
  std::uint32_t initialization = 0;
  static std::uint32_t bit(AnalysisType mode, TransType input, TransType output) {
    return std::uint32_t{1} << (static_cast<unsigned>(mode) * 9 + static_cast<unsigned>(input) * 3 + static_cast<unsigned>(output));
  }
};
}  // namespace ista

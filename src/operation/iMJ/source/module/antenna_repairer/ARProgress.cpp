// SPDX-License-Identifier: MulanPSL-2.0
#include "ARProgress.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <map>
#include <tuple>

#include "ACViolation.hpp"

namespace imj {
namespace {

ACViolationType canonicalViolationType(ACViolationType type)
{
  switch (type) {
    case ACViolationType::kAntennaDiffPar:
      return ACViolationType::kAntennaPar;
    case ACViolationType::kAntennaDiffCar:
      return ACViolationType::kAntennaCar;
    case ACViolationType::kAntennaDiffPsr:
      return ACViolationType::kAntennaPsr;
    case ACViolationType::kAntennaDiffCsr:
      return ACViolationType::kAntennaCsr;
    case ACViolationType::kAntennaDiffCutPar:
      return ACViolationType::kAntennaCutPar;
    case ACViolationType::kAntennaDiffCutCar:
      return ACViolationType::kAntennaCutCar;
    default:
      return type;
  }
}

double normalizedExcess(const ACViolation& v)
{
  const double raw = std::max(0.0, v.ratio - v.threshold);
  return (v.threshold > kAntennaRepairEps) ? (raw / v.threshold) : raw;
}

}  // namespace

bool isNetRepairProgress(const std::vector<const ACViolation*>& before_viols,
                         const std::vector<ACViolation>& after_viols)
{
  if (before_viols.empty()) {
    return false;
  }
  if (after_viols.empty()) {
    return true;
  }
  using ViolKey = std::tuple<std::string, std::string, std::string, int>;
  std::map<ViolKey, std::vector<double>> before_groups;
  std::map<ViolKey, std::vector<double>> after_groups;
  double before_total_excess = 0.0;
  double after_total_excess = 0.0;

  for (const ACViolation* v : before_viols) {
    if (v == nullptr) {
      continue;
    }
    const double ex = normalizedExcess(*v);
    before_total_excess += ex;
    before_groups[{v->instance_name, v->pin_name, v->layer_name, static_cast<int>(canonicalViolationType(v->type))}]
        .push_back(ex);
  }
  for (const ACViolation& v : after_viols) {
    const double ex = normalizedExcess(v);
    after_total_excess += ex;
    after_groups[{v.instance_name, v.pin_name, v.layer_name, static_cast<int>(canonicalViolationType(v.type))}]
        .push_back(ex);
  }
  for (auto& [k, vec] : before_groups) {
    (void) k;
    std::sort(vec.begin(), vec.end(), std::greater<double>());
  }
  for (auto& [k, avec] : after_groups) {
    auto bit = before_groups.find(k);
    if (bit == before_groups.end() || avec.size() > bit->second.size()) {
      return false;
    }
    std::sort(avec.begin(), avec.end(), std::greater<double>());
    const auto& bvec = bit->second;
    for (size_t i = 0; i < avec.size(); ++i) {
      if (avec[i] > bvec[i] + kAntennaRepairEps) {
        return false;
      }
    }
  }
  if (after_viols.size() < before_viols.size()) {
    return true;
  }
  const double min_step = std::max(1e-4, 1e-3 * before_total_excess);
  return after_total_excess + min_step < before_total_excess;
}


}  // namespace imj

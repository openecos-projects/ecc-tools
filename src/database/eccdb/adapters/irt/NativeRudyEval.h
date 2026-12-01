// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

namespace eccdb {
class DatabaseContext;

namespace adapters {

struct UtilizationStats
{
  double max = 0.0;
  double top_average = 0.0;
};

struct DirectionalUtilization
{
  UtilizationStats horizontal;
  UtilizationStats vertical;
  UtilizationStats combined;
};

struct RudyUtilization
{
  DirectionalUtilization rudy;
  DirectionalUtilization lutrudy;
};

RudyUtilization evaluateNativeRudy(const DatabaseContext& context);

}  // namespace adapters
}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0

#include "NativeRudyEval.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iterator>
#include <numeric>
#include <tuple>
#include <vector>

#include "adapters/common/PinCenter.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {
namespace {

// Legacy wirelength_lut.cpp. Aspect groups are 1, 2–3, 4, and >4.
// Each row contains the four L-ness bins for a pin count.
constexpr double kWirelengthLut[4][16][4] = {
    {
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.330, 1.115, 1.050, 1.020},
        {1.330, 1.150, 1.080, 1.040},
        {1.355, 1.185, 1.110, 1.050},
        {1.390, 1.220, 1.135, 1.065},
        {1.415, 1.250, 1.160, 1.080},
        {1.450, 1.285, 1.185, 1.090},
        {1.490, 1.325, 1.210, 1.105},
        {1.515, 1.355, 1.235, 1.120},
        {1.555, 1.385, 1.260, 1.135},
        {1.590, 1.420, 1.280, 1.145},
        {1.620, 1.450, 1.310, 1.160},
        {1.660, 1.485, 1.330, 1.175},
        {1.660, 1.485, 1.330, 1.175},
    },
    {
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.240, 1.094, 1.047, 1.023},
        {1.240, 1.127, 1.070, 1.037},
        {1.273, 1.155, 1.103, 1.051},
        {1.306, 1.193, 1.127, 1.065},
        {1.348, 1.221, 1.150, 1.080},
        {1.377, 1.259, 1.174, 1.094},
        {1.409, 1.287, 1.197, 1.103},
        {1.447, 1.315, 1.221, 1.117},
        {1.485, 1.344, 1.240, 1.131},
        {1.513, 1.377, 1.263, 1.141},
        {1.546, 1.405, 1.287, 1.150},
        {1.579, 1.433, 1.306, 1.169},
        {1.579, 1.433, 1.306, 1.169},
    },
    {
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.144, 1.064, 1.032, 1.016},
        {1.144, 1.084, 1.052, 1.032},
        {1.172, 1.108, 1.076, 1.044},
        {1.200, 1.128, 1.092, 1.056},
        {1.224, 1.156, 1.116, 1.068},
        {1.252, 1.180, 1.132, 1.076},
        {1.276, 1.204, 1.152, 1.088},
        {1.308, 1.228, 1.164, 1.100},
        {1.332, 1.252, 1.188, 1.108},
        {1.360, 1.276, 1.208, 1.120},
        {1.388, 1.300, 1.220, 1.132},
        {1.416, 1.316, 1.240, 1.144},
        {1.416, 1.316, 1.240, 1.144},
    },
    {
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.00, 1.00, 1.00, 1.00},
        {1.144, 1.064, 1.032, 1.016},
        {1.144, 1.084, 1.052, 1.032},
        {1.172, 1.108, 1.076, 1.044},
        {1.200, 1.128, 1.092, 1.056},
        {1.224, 1.156, 1.116, 1.068},
        {1.252, 1.180, 1.132, 1.076},
        {1.276, 1.204, 1.152, 1.088},
        {1.308, 1.228, 1.164, 1.100},
        {1.332, 1.252, 1.188, 1.108},
        {1.360, 1.276, 1.208, 1.120},
        {1.388, 1.300, 1.220, 1.132},
        {1.416, 1.316, 1.240, 1.144},
        {1.416, 1.316, 1.240, 1.144},
    },
};

double calculateLness(const std::vector<Point>& pins, const Rect& box)
{
  if (!box.hasArea())
    return 1.0;

  // The four legacy corner sweeps track a running extreme on the secondary
  // axis. Keep their sort directions and tie ordering for the LUT bins.
  auto by_x = pins;
  std::sort(by_x.begin(), by_x.end(), [](Point a, Point b) { return std::tie(a.x, a.y) < std::tie(b.x, b.y); });
  auto by_descending_y = pins;
  std::sort(by_descending_y.begin(), by_descending_y.end(), [](Point a, Point b) { return a.y > b.y; });

  int64_t area = 0;
  const auto sweep = [&](auto first, auto last, auto primary_distance, auto secondary_distance) {
    auto previous = secondary_distance(*first);
    for (auto it = std::next(first); it != last; ++it) {
      const auto current = secondary_distance(*it);
      if (current <= previous) {
        area = std::max(area, primary_distance(*it) * previous);
        previous = current;
      }
    }
  };
  const auto left = [&](Point p) { return int64_t{p.x} - box.ll_x; };
  const auto right = [&](Point p) { return int64_t{box.ur_x} - p.x; };
  const auto bottom = [&](Point p) { return int64_t{p.y} - box.ll_y; };
  const auto top = [&](Point p) { return int64_t{box.ur_y} - p.y; };
  sweep(by_x.begin(), by_x.end(), left, bottom);
  sweep(by_x.rbegin(), by_x.rend(), right, bottom);
  sweep(by_descending_y.begin(), by_descending_y.end(), top, left);
  sweep(by_x.rbegin(), by_x.rend(), right, top);
  return static_cast<double>(area) / box.area();
}

double wirelengthFactor(const std::vector<Point>& pins, const Rect& box)
{
  if (pins.size() <= 3)
    return 1.0;
  const auto [short_side, long_side] = std::minmax({box.width(), box.height()});
  const double aspect = short_side ? std::round(static_cast<double>(long_side) / short_side) : 1.0;
  const auto aspect_index = aspect == 1 ? 0 : aspect <= 3 ? 1 : aspect == 4 ? 2 : 3;
  const double lness = pins.size() > 15 ? 0.5 : calculateLness(pins, box);
  const auto lness_index = (lness > 0.25) + (lness > 0.50) + (lness > 0.75);
  return kWirelengthLut[aspect_index][std::min(pins.size(), size_t{15}) - 1][lness_index];
}

int64_t gridPitch(const PhysicalDesignService& physical, const Rect& die)
{
  int64_t row_height = 0;
  physical.forEachRow([&](auto, const DesignRow& row) {
    if (row_height <= 0)
      row_height = physical.site(row.site).height;
  });
  return row_height > 0 ? 5 * row_height : std::max<int64_t>(1, std::min(die.width(), die.height()) / 64);
}

void collectPins(const PhysicalDesignService& physical, DesignNetId net, std::vector<Point>& pins)
{
  physical.forEachNetPin(net, {[&](auto pin, const auto&, const DesignInstance& instance, const auto&) {
                                 if (instance.placement_status == DesignPlacementStatus::kUnplaced)
                                   return;
                                 pins.push_back(pinCenter([&](const auto& visit) {
                                                  physical.forEachPlacedInstancePinGeometry(pin, visit);
                                                }).value_or(instance.origin));
                               },
                               [&](auto io, const DesignBlockTerm&) {
                                 const auto center = pinCenter([&](const auto& visit) {
                                   physical.forEachBlockPin(io, [&](auto pin, const DesignBlockPin& port) {
                                     if (port.placement_status != DesignPlacementStatus::kUnplaced)
                                       physical.forEachBlockPinGeometry(pin, visit);
                                   });
                                 });
                                 if (center)
                                   pins.push_back(*center);
                               }});
}

UtilizationStats summarize(std::vector<double>& values)
{
  const auto count = [&](std::size_t divisor) { return (values.size() - 1) / divisor + 1; };
  std::partial_sort(values.begin(), values.begin() + count(20), values.end(), std::greater<>{});
  const auto sum = [&](std::size_t n) { return std::accumulate(values.begin(), values.begin() + n, 0.0); };
  const double top_average = (0.4 * sum(count(200)) + 0.3 * sum(count(100)) + 0.2 * sum(count(50)) + 0.1 * sum(count(20))) / 4.0;
  return {values.front(), top_average};
}

struct Density
{
  explicit Density(std::size_t size) : horizontal(size), vertical(size), combined(size) {}

  void add(std::size_t cell, int64_t overlap, int64_t grid_area, double h, double v)
  {
    horizontal[cell] += static_cast<double>(overlap) * h / grid_area;
    vertical[cell] += static_cast<double>(overlap) * v / grid_area;
    combined[cell] += static_cast<double>(overlap) * (h + v) / grid_area;
  }

  DirectionalUtilization summarizeDirections() { return {summarize(horizontal), summarize(vertical), summarize(combined)}; }

  std::vector<double> horizontal;
  std::vector<double> vertical;
  std::vector<double> combined;
};

}  // namespace

RudyUtilization evaluateNativeRudy(const DatabaseContext& context)
{
  const auto freeze = context.freezeReads();
  const PhysicalDesignService physical(context);
  if (!physical.hasDieArea())
    return {};
  const Rect die = physical.dieBounds();
  if (!die.hasArea())
    return {};

  const auto pitch = gridPitch(physical, die);
  const auto cols = (die.width() + pitch - 1) / pitch;
  const auto rows = (die.height() + pitch - 1) / pitch;
  Density rudy(cols * rows);
  Density lutrudy(cols * rows);
  const auto index = [pitch](int32_t coordinate, int32_t lower, int32_t upper) {
    return (int64_t{std::clamp(coordinate, lower, upper - 1)} - lower) / pitch;
  };

  std::vector<Point> pins;
  physical.forEachRegularNet([&](auto net, const DesignNet& data) {
    if (data.use == DesignSignalUse::kPower || data.use == DesignSignalUse::kGround)
      return;
    pins.clear();
    collectPins(physical, net, pins);
    if (pins.empty())
      return;

    Rect box{pins.front().x, pins.front().y, pins.front().x, pins.front().y};
    for (auto p : pins)
      box = box.united({p.x, p.y, p.x, p.y});
    const double factor = wirelengthFactor(pins, box);
    const double h = box.height() ? 1.0 / box.height() : 1.0;
    const double v = box.width() ? 1.0 / box.width() : 1.0;
    const double lut_h = box.height() ? factor / box.height() : 1.0;
    const double lut_v = box.width() ? factor / box.width() : 1.0;

    const auto first_row = index(box.ll_y, die.ll_y, die.ur_y);
    const auto last_row = index(box.ur_y, die.ll_y, die.ur_y);
    const auto first_col = index(box.ll_x, die.ll_x, die.ur_x);
    const auto last_col = index(box.ur_x, die.ll_x, die.ur_x);
    for (auto row = first_row; row <= last_row; ++row) {
      const auto ly = die.ll_y + row * pitch;
      const auto uy = std::min(ly + pitch, int64_t{die.ur_y});
      const auto dy = std::min<int64_t>(uy, box.ur_y) - std::max<int64_t>(ly, box.ll_y);
      if (dy < 0)
        continue;
      for (auto col = first_col; col <= last_col; ++col) {
        const auto lx = die.ll_x + col * pitch;
        const auto ux = std::min(lx + pitch, int64_t{die.ur_x});
        const auto dx = std::min<int64_t>(ux, box.ur_x) - std::max<int64_t>(lx, box.ll_x);
        if (dx < 0)
          continue;
        // Legacy treats line overlaps as one DBU wide.
        const int64_t overlap = dx == 0 ? dy : dy == 0 ? dx : dx * dy;
        const int64_t grid_area = (ux - lx) * (uy - ly);
        const auto cell = row * cols + col;
        rudy.add(cell, overlap, grid_area, h, v);
        lutrudy.add(cell, overlap, grid_area, lut_h, lut_v);
      }
    }
  });
  return {rudy.summarizeDirections(), lutrudy.summarizeDirections()};
}

}  // namespace eccdb::adapters

// SPDX-License-Identifier: MulanPSL-2.0
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

#include "PlanarRect.hpp"
#include "Utility.hpp"

namespace {

void require(bool cond, const std::string& msg)
{
  if (!cond) {
    throw std::runtime_error("irt_geometry_overflow_test failed: " + msg);
  }
}

bool almostEqual(double a, double b, double eps = 1e-6)
{
  return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= eps;
}

}  // namespace

int main()
{
  // 1. Utility::minusOffset & getRelativeRectByOriginCoord must preserve legitimate negative relative coordinates
  //    instead of clamping to 0, while saturating safely at int32_t limits.
  {
    irt::PlanarCoord p(100, 0);
    irt::Utility::minusOffset(p, 350, 50000);
    require(p.get_x() == -250 && p.get_y() == -50000, "minusOffset must preserve negative relative coordinates");

    const irt::PlanarRect rel = irt::Utility::getRelativeRectByOriginCoord(irt::PlanarRect(90, 110, 290, 310), irt::PlanarCoord(200, 200));
    require(rel.get_ll_x() == -110 && rel.get_ll_y() == -90 && rel.get_ur_x() == 90 && rel.get_ur_y() == 110,
            "getRelativeRectByOriginCoord must preserve negative lower-left coordinates around via/pin origin");

    irt::PlanarCoord sat_lo(std::numeric_limits<int32_t>::min() + 10, std::numeric_limits<int32_t>::max() - 10);
    irt::Utility::minusOffset(sat_lo, 100, -100);
    require(sat_lo.get_x() == std::numeric_limits<int32_t>::min() && sat_lo.get_y() == std::numeric_limits<int32_t>::max(),
            "minusOffset must saturate to [INT32_MIN, INT32_MAX]");

    irt::PlanarCoord sat_hi(std::numeric_limits<int32_t>::max() - 10, std::numeric_limits<int32_t>::min() + 10);
    irt::Utility::addOffset(sat_hi, 100, -100);
    require(sat_hi.get_x() == std::numeric_limits<int32_t>::max() && sat_hi.get_y() == std::numeric_limits<int32_t>::min(),
            "addOffset must saturate to [INT32_MIN, INT32_MAX]");
  }

  // 2. Euclidean distance & diagonal length above 46,341 DBU (> 23.17 um at 2000 DBU/um) and > 5 mm (10,000,000 DBU)
  //    must never overflow int32_t dx*dx + dy*dy into negative values / NaN.
  {
    const irt::PlanarRect r0(0, 0, 1000, 1000);
    const irt::PlanarRect r_100um(61000, 81000, 62000, 82000);  // dx = 60,000, dy = 80,000 -> dist = 100,000
    const double d_100um = RTUTIL.getEuclideanDistance(r0, r_100um);
    require(almostEqual(d_100um, 100000.0), "100um PlanarRect Euclidean distance overflowed: " + std::to_string(d_100um));

    BGRectInt bg0 = RTUTIL.convertToBGRectInt(r0);
    BGRectInt bg_100um = RTUTIL.convertToBGRectInt(r_100um);
    require(almostEqual(RTUTIL.getEuclideanDistance(bg0, bg_100um), 100000.0), "100um BGRectInt Euclidean distance overflowed");

    const irt::PlanarRect r_10mm(-3000000, -4000000, -2999000, -3999000);
    const irt::PlanarRect r_10mm_far(3001000, 4001000, 3002000, 4002000);  // dx = 6,000,000, dy = 8,000,000 -> dist = 10,000,000
    const double d_10mm = RTUTIL.getEuclideanDistance(r_10mm, r_10mm_far);
    require(almostEqual(d_10mm, 10000000.0), "10mm PlanarRect Euclidean distance overflowed: " + std::to_string(d_10mm));

    BGRectInt diag_box = RTUTIL.convertToBGRectInt(irt::PlanarRect(0, 0, 6000000, 8000000));
    require(almostEqual(RTUTIL.getDiagonalLength(diag_box), 10000000.0), "10mm BGRectInt diagonal length overflowed");
  }

  // 3. crossProduct must return exact int64_t determinant without int32_t overflow.
  {
    const irt::PlanarCoord a(0, 0);
    const irt::PlanarCoord b(100000, 0);
    const irt::PlanarCoord c(100000, 100000);
    const int64_t cp = RTUTIL.crossProduct(a, b, c);
    require(cp == 10000000000LL, "crossProduct int64 overflowed: " + std::to_string(cp));
  }

  // 4. PlanarRect::getMidPoint, getHalfPerimeter, getPerimeter, getArea at multi-mm / near-INT32_MAX coordinates.
  {
    const irt::PlanarRect hi_rect(1400000000, 1500000000, 1600000000, 1900000000);
    const irt::PlanarCoord mid = hi_rect.getMidPoint();
    require(mid.get_x() == 1500000000 && mid.get_y() == 1700000000, "PlanarRect::getMidPoint overflowed on > 1e9 DBU coords");

    const irt::PlanarRect die_rect(0, 0, 6000000, 8000000);
    require(die_rect.getHalfPerimeter() == 14000000LL, "getHalfPerimeter mismatch");
    require(die_rect.getPerimeter() == 28000000LL, "getPerimeter mismatch");
    require(almostEqual(die_rect.getArea(), 4.8e13, 1.0), "getArea overflowed on 6mm x 8mm die");

    const irt::PlanarRect huge_perim(-1200000000, -1200000000, 1200000000, 1200000000);
    require(huge_perim.getHalfPerimeter() == 4800000000LL, "getHalfPerimeter int64 overflowed");
    require(huge_perim.getPerimeter() == 9600000000LL, "getPerimeter int64 overflowed");
  }

  std::cout << "PASS: irt_geometry_overflow_test\n";
  return 0;
}

#pragma once

#include <cstdint>

#include "GeometryTypes.h"

namespace ecc::geometry {

inline Point32 transform_instance_point(Point32 p, int32_t x, int32_t y, int32_t width, int32_t height, uint8_t orient)
{
  int32_t tx = p.x;
  int32_t ty = p.y;
  switch (orient) {
    case 0: break;
    case 1: tx = height - p.y; ty = p.x; break;
    case 2: tx = width - p.x; ty = height - p.y; break;
    case 3: tx = p.y; ty = width - p.x; break;
    case 4: tx = p.x; ty = height - p.y; break;
    case 5: tx = width - p.x; ty = p.y; break;
    case 6: tx = p.y; ty = p.x; break;
    case 7: tx = height - p.y; ty = width - p.x; break;
    default: break;
  }
  return {static_cast<int32_t>(tx + x), static_cast<int32_t>(ty + y)};
}

inline Rect32 transform_instance_rect(Rect32 local, int32_t x, int32_t y, int32_t width, int32_t height, uint8_t orient)
{
  local = normalize(local);
  const Point32 corners[] = {{local.lx, local.ly}, {local.lx, local.hy}, {local.hx, local.ly}, {local.hx, local.hy}};
  Point32 first = transform_instance_point(corners[0], x, y, width, height, orient);
  Rect32 result{first.x, first.y, first.x, first.y};
  for (const Point32 p : corners) {
    const Point32 transformed = transform_instance_point(p, x, y, width, height, orient);
    result.lx = transformed.x < result.lx ? transformed.x : result.lx;
    result.ly = transformed.y < result.ly ? transformed.y : result.ly;
    result.hx = transformed.x > result.hx ? transformed.x : result.hx;
    result.hy = transformed.y > result.hy ? transformed.y : result.hy;
  }
  return normalize(result);
}

inline Rect32 transform_via_rect(Rect32 local, int32_t x, int32_t y, uint8_t orient)
{
  return transform_instance_rect(local, x, y, 0, 0, orient);
}

}  // namespace ecc::geometry

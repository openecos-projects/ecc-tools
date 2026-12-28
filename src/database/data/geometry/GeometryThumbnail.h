#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include "GeometryLayerMetadata.h"
#include "GeometryPayload.h"
#include "GeometryStore.h"

namespace ecc::geometry {
namespace thumbnail {

struct LayerStyle
{
  uint8_t r = 0;
  uint8_t g = 0;
  uint8_t b = 0;
  uint8_t alpha = 150;
};

inline constexpr LayerStyle kBackgroundStyle{170, 170, 170, 120};
LayerStyle layer_style(const GeometryLayerMetadata& layer, std::size_t fallback_index);

class ThumbnailCanvas
{
 public:
  ThumbnailCanvas(uint32_t width, uint32_t height, Rect32 world_rect);
  void fill_rect(Rect32 rect, const LayerStyle& style);
  void draw_line(const LinePayload& line, const LayerStyle& style);
  void draw_point(const PointPayload& point, const LayerStyle& style);
  const std::vector<uint8_t>& pixels() const { return _pixels; }

 private:
  double pixel_x(int32_t world_x) const { return _offset_x + (world_x - _world_lx) * _scale; }
  double pixel_y(int32_t world_y) const { return _offset_y + (_world_ly_max - world_y) * _scale; }
  int clamp_pixel_x(double value) const;
  int clamp_pixel_y(double value) const;
  void blend_pixel(int x, int y, const LayerStyle& style);

  uint32_t _width;
  uint32_t _height;
  double _world_lx = 0.0;
  double _world_ly_max = 0.0;
  double _scale = 0.0;
  double _offset_x = 0.0;
  double _offset_y = 0.0;
  std::vector<uint8_t> _pixels;
};

bool write_png(const std::filesystem::path& png_path, uint32_t width, uint32_t height, const std::vector<uint8_t>& rgba);

}  // namespace thumbnail

bool render_thumbnail_png(const GeometryStore& store, std::span<const GeometryLayerMetadata> layers, const std::filesystem::path& png_path,
                          uint32_t width, uint32_t height, std::span<const std::string> excluded_power_nets = {});

}  // namespace ecc::geometry

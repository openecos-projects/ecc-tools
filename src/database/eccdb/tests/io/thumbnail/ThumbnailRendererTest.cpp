// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>
#include <zlib.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>

#include "ThumbnailRenderer.h"

namespace eccdb {
namespace {

using Renderer = ThumbnailRenderer;
using Bytes = std::vector<uint8_t>;

void decodePng(const Bytes& png, uint32_t width, uint32_t height, Bytes& pixels)
{
  constexpr std::array<uint8_t, 8> signature{137, 80, 78, 71, 13, 10, 26, 10};
  ASSERT_GE(png.size(), signature.size());
  EXPECT_TRUE(std::equal(signature.begin(), signature.end(), png.begin()));
  const auto read32 = [&](size_t offset) {
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
      value = (value << 8) | png.at(offset + i);
    }
    return value;
  };
  std::vector<std::string> types;
  Bytes idat;
  for (size_t pos = signature.size(); pos < png.size();) {
    ASSERT_GE(png.size() - pos, 12u);
    const auto size = read32(pos);
    ASSERT_LE(size, png.size() - pos - 12);
    const std::string type(png.begin() + pos + 4, png.begin() + pos + 8);
    const size_t payload = pos + 8;
    EXPECT_EQ(read32(payload + size), crc32_z(0, png.data() + pos + 4, size + 4));
    types.push_back(type);
    if (type == "IHDR") {
      ASSERT_EQ(size, 13u);
      EXPECT_EQ(read32(payload), width);
      EXPECT_EQ(read32(payload + 4), height);
      EXPECT_EQ(Bytes(png.begin() + payload + 8, png.begin() + payload + 13), (Bytes{8, 6, 0, 0, 0}));
    } else if (type == "IDAT") {
      idat.insert(idat.end(), png.begin() + payload, png.begin() + payload + size);
    } else if (type == "IEND") {
      EXPECT_EQ(size, 0u);
    }
    pos += size + 12;
  }
  EXPECT_EQ(types, (std::vector<std::string>{"IHDR", "IDAT", "IEND"}));

  const size_t stride = width * 4 + 1;
  Bytes raw(stride * height);
  uLongf raw_size = raw.size();
  ASSERT_EQ(uncompress(raw.data(), &raw_size, idat.data(), idat.size()), Z_OK);
  ASSERT_EQ(raw_size, raw.size());
  for (uint32_t y = 0; y < height; ++y) {
    const auto row = raw.begin() + y * stride;
    ASSERT_EQ(*row, 1);  // Sub filter.
    for (size_t x = 1; x < stride; ++x) {
      const uint8_t prior = x <= 4 ? 0 : row[x - 4];
      row[x] = static_cast<uint8_t>(row[x] + prior);
      pixels.push_back(row[x]);
    }
  }
}

TEST(ThumbnailRendererTest, EncodesExactDieCoreAndLayerPixels)
{
  const Renderer::Options options{.width = 4, .height = 2, .die = {20, 40, 60}, .core = {2, 4, 6}};
  const Renderer::Bounds core{1, 0, 3, 1};
  const std::array layers{Renderer::Rectangle{{-2, 1, 2, 2}, {220, 0, 0, 128}}, Renderer::Rectangle{{2, 0, 3, 1}, {1, 2, 3}},
                          Renderer::Rectangle{{0, 0, 0, 2}, {255, 0, 0}}, Renderer::Rectangle{{0, 0, 4, 2}, {255, 0, 0, 0}}};
  Bytes pixels;
  decodePng(Renderer::render({0, 0, 4, 2}, core, layers, options), 4, 2, pixels);
  EXPECT_EQ(pixels, (Bytes{120, 20, 30, 255, 120, 20, 30, 255, 20, 40, 60, 255, 20, 40, 60, 255,
                           20,  40, 60, 255, 2,   4,  6,  255, 1,  2,  3,  255, 20, 40, 60, 255}));
}

TEST(ThumbnailRendererTest, PreservesAspectRatioAndBlendsTransparentColors)
{
  const Renderer::Options options{.width = 3, .height = 1, .die = {0, 0, 0, 0}};
  const std::array layers{Renderer::Rectangle{{0, 0, 1, 1}, {255, 0, 0, 128}}, Renderer::Rectangle{{0, 0, 1, 1}, {0, 0, 255, 128}}};
  Bytes pixels;
  decodePng(Renderer::render({0, 0, 1, 1}, std::nullopt, layers, options), 3, 1, pixels);
  EXPECT_EQ(pixels, (Bytes{0, 0, 0, 0, 85, 0, 170, 192, 0, 0, 0, 0}));
}

TEST(ThumbnailRendererTest, HandlesDegenerateBoundsAndInvalidImageSizes)
{
  const Renderer::Options options{.width = 2, .height = 1, .background = {9, 8, 7, 6}};
  const std::array layers{Renderer::Rectangle{{0, 0, 2, 1}, {255, 0, 0}}};
  for (const Renderer::Bounds die : {Renderer::Bounds{0, 0, 0, 1}, Renderer::Bounds{3, 0, 0, 1}, Renderer::Bounds{}}) {
    Bytes pixels;
    decodePng(Renderer::render(die, std::nullopt, layers, options), 2, 1, pixels);
    EXPECT_EQ(pixels, (Bytes{9, 8, 7, 6, 9, 8, 7, 6}));
  }

  EXPECT_THROW(Renderer::render({}, std::nullopt, {}, {.width = 0}), std::invalid_argument);
  EXPECT_THROW(Renderer::render({}, std::nullopt, {}, {.height = std::numeric_limits<uint32_t>::max()}), std::invalid_argument);
}

TEST(ThumbnailRendererTest, Renders100kRectanglesUnder50ms)
{
  std::vector<Renderer::Rectangle> layers;
  layers.reserve(100000);
  uint32_t state = 42;
  const auto coordinate = [&] {
    state = 1664525u * state + 1013904223u;
    return static_cast<int32_t>(state >> 22);
  };
  for (int i = 0; i < 100000; ++i) {
    const auto x = coordinate();
    const auto y = coordinate();
    layers.push_back({{x, y, x + 3, y + 2}, {static_cast<uint8_t>(i), 145, 210, 128}});
  }

  const auto start = std::chrono::steady_clock::now();
  const auto png = Renderer::render({0, 0, 1024, 1024}, Renderer::Bounds{64, 64, 960, 960}, layers, {});
  const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
  RecordProperty("render_ms", std::to_string(elapsed.count()));
  std::cout << "1024x1024, 100000 rectangles, including PNG encoding: " << elapsed.count() << " ms\n";
  EXPECT_GT(png.size(), 45u);
// Instrumented and debug builds still exercise the full workload.
#if defined(NDEBUG) && !defined(__SANITIZE_ADDRESS__)
  EXPECT_LT(elapsed.count(), 50.0);
#endif
}

}  // namespace
}  // namespace eccdb

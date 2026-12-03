// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <entt/container/dense_map.hpp>
#include <limits>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include "design/DesignStore.h"
#include "design/floorplan/model/FloorplanComponents.h"
#include "design/netlist/model/NetlistComponents.h"
#include "design/routing/component/RoutingComponents.h"
#include "design/via/component/ViaComponents.h"
#include "tech/common/TechLayerTypes.h"
#include "tech/via_master/model/ViaMasterComponents.h"

namespace eccdb::def_detail {

class DefTextOutput
{
  class SmallBuffer
  {
   public:
    template <std::size_t Size>
    void append(const char (&text)[Size])
    {
      append(text, Size - 1u);
    }

    void append(const char* data, std::size_t size)
    {
      if (size > static_cast<std::size_t>(_storage.data() + _storage.size() - _end)) {
        throw std::runtime_error("DEF routing token exceeds formatting buffer");
      }
      std::memcpy(_end, data, size);
      _end += size;
    }

    template <typename Value>
    requires std::is_integral_v<Value>
    void appendInteger(Value value)
    {
      const auto result = std::to_chars(_end, _storage.data() + _storage.size(), value);
      if (result.ec != std::errc{})
        throw std::runtime_error("failed to format DEF routing integer");
      _end = result.ptr;
    }

    [[nodiscard]] const char* data() const noexcept { return _storage.data(); }
    [[nodiscard]] std::size_t size() const noexcept { return static_cast<std::size_t>(_end - _storage.data()); }

   private:
    std::array<char, 128u> _storage{};
    char* _end = _storage.data();
  };

 public:
  explicit DefTextOutput(std::ostream& output) : _output(output) {}

  template <std::size_t Size>
  DefTextOutput& operator<<(const char (&text)[Size])
  {
    append(text, Size - 1u);
    return *this;
  }

  DefTextOutput& operator<<(const char* text)
  {
    append(text, std::strlen(text));
    return *this;
  }

  DefTextOutput& operator<<(std::string_view text)
  {
    append(text.data(), text.size());
    return *this;
  }

  DefTextOutput& operator<<(const std::string& text)
  {
    append(text.data(), text.size());
    return *this;
  }

  DefTextOutput& operator<<(char value)
  {
    append(&value, 1u);
    return *this;
  }

  template <typename Value>
  requires(std::is_integral_v<Value> && !std::is_same_v<std::remove_cv_t<Value>, char>) DefTextOutput& operator<<(Value value)
  {
    std::array<char, std::numeric_limits<std::make_unsigned_t<Value>>::digits10 + 4u> text{};
    const auto result = std::to_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{})
      throw std::runtime_error("failed to format DEF integer");
    append(text.data(), static_cast<std::size_t>(result.ptr - text.data()));
    return *this;
  }

  template <typename Value>
  requires std::is_floating_point_v<Value> DefTextOutput& operator<<(Value value)
  {
    flush();
    _output << value;
    return *this;
  }

  void flush()
  {
    if (_size == 0u)
      return;
    _output.write(_buffer.data(), static_cast<std::streamsize>(_size));
    _size = 0u;
  }

  void writeRoutingPoint(Point point, const Point* previous, uint32_t flags, int32_t extension)
  {
    SmallBuffer text;
    if ((flags & DesignWirePointFlag::kVirtual) != 0u)
      text.append(" VIRTUAL");
    text.append(" ( ");
    if (previous != nullptr && point.x == previous->x) {
      text.append("* ");
      text.appendInteger(point.y);
    } else if (previous != nullptr && point.y == previous->y) {
      text.appendInteger(point.x);
      text.append(" *");
    } else {
      text.appendInteger(point.x);
      text.append(" ");
      text.appendInteger(point.y);
    }
    if ((flags & DesignWirePointFlag::kHasExtension) != 0u) {
      text.append(" ");
      text.appendInteger(extension);
    }
    text.append(" )");
    append(text.data(), text.size());
  }

  void writeRoutingRectangle(Rect rectangle)
  {
    SmallBuffer text;
    text.append(" RECT ( ");
    text.appendInteger(rectangle.ll_x);
    text.append(" ");
    text.appendInteger(rectangle.ll_y);
    text.append(" ");
    text.appendInteger(rectangle.ur_x);
    text.append(" ");
    text.appendInteger(rectangle.ur_y);
    text.append(" )");
    append(text.data(), text.size());
  }

  void writeRoutingViaMask(uint32_t top, uint32_t cut, uint32_t bottom)
  {
    SmallBuffer text;
    text.append(" MASK ");
    text.appendInteger(top);
    text.appendInteger(cut);
    text.appendInteger(bottom);
    append(text.data(), text.size());
  }

  void writeRoutingViaArray(uint32_t columns, uint32_t rows, int32_t step_x, int32_t step_y)
  {
    SmallBuffer text;
    text.append(" DO ");
    text.appendInteger(columns);
    text.append(" BY ");
    text.appendInteger(rows);
    text.append(" STEP ");
    text.appendInteger(step_x);
    text.append(" ");
    text.appendInteger(step_y);
    append(text.data(), text.size());
  }

 private:
  void append(const char* data, std::size_t size)
  {
    while (size != 0u) {
      if (_size == _buffer.size())
        flush();
      const auto count = std::min(size, _buffer.size() - _size);
      std::memcpy(_buffer.data() + _size, data, count);
      data += count;
      size -= count;
      _size += count;
    }
  }

  std::ostream& _output;
  std::array<char, 64u * 1024u> _buffer{};
  std::size_t _size = 0u;
};

class DefNameCache
{
  template <typename Value>
  struct IndexedEntry
  {
    uint64_t packed = std::numeric_limits<uint64_t>::max();
    const Value* value = nullptr;
  };

 public:
  explicit DefNameCache(const DesignStore& design)
  {
    const auto& tech = design.techRegistry().registry();
    const auto layers = tech.view<const TechLayerInfo>();
    for (const auto entity : layers) {
      const auto index = static_cast<std::size_t>(entt::to_entity(entity));
      if (_layers.size() <= index)
        _layers.resize(index + 1u);
      _layers[index] = IndexedEntry<TechLayerInfo>{.packed = entt::to_integral(entity), .value = &layers.get<const TechLayerInfo>(entity)};
    }
    const auto tech_vias = tech.view<const TechViaMaster>();
    for (const auto entity : tech_vias) {
      const auto index = static_cast<std::size_t>(entt::to_entity(entity));
      if (_tech_vias.size() <= index)
        _tech_vias.resize(index + 1u);
      _tech_vias[index]
          = IndexedEntry<std::string>{.packed = entt::to_integral(entity), .value = &tech_vias.get<const TechViaMaster>(entity).name};
    }

    const auto design_vias = design.designRegistry().registry().view<const DesignVia>();
    for (const auto entity : design_vias) {
      _design_vias.emplace(static_cast<uint64_t>(entt::to_integral(entity)), &design_vias.get<const DesignVia>(entity).name);
    }
  }

  [[nodiscard]] const TechLayerInfo& layerInfo(TechLayerId id) const
  {
    if (!id)
      throw std::logic_error("Design references an invalid Tech layer during DEF export");
    const auto entity = id.entity();
    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
    if (index >= _layers.size() || _layers[index].packed != entt::to_integral(entity) || _layers[index].value == nullptr) {
      throw std::logic_error("Design references an invalid Tech layer during DEF export");
    }
    return *_layers[index].value;
  }

  [[nodiscard]] std::string_view layerName(TechRoutingLayerId id) const { return layerInfo(TechLayerId{id.entity()}).name; }

  [[nodiscard]] std::string_view techViaName(uint64_t reference) const
  {
    if (reference > std::numeric_limits<uint32_t>::max()) {
      throw std::logic_error("compact technology VIA reference exceeds uint32_t");
    }
    const auto entity = static_cast<TechEntity>(static_cast<uint32_t>(reference));
    const auto index = static_cast<std::size_t>(entt::to_entity(entity));
    if (index >= _tech_vias.size() || _tech_vias[index].packed != reference || _tech_vias[index].value == nullptr) {
      throw std::logic_error("Design references an invalid Tech VIA during DEF export");
    }
    return *_tech_vias[index].value;
  }

  [[nodiscard]] std::string_view designViaName(uint64_t reference) const
  {
    const auto found = _design_vias.find(reference);
    if (found == _design_vias.end()) {
      throw std::logic_error("Design references an invalid Design VIA during DEF export");
    }
    return *found->second;
  }

  [[nodiscard]] std::string_view viaName(TechViaMasterId id) const
  {
    if (!id)
      throw std::logic_error("Design references an invalid Tech VIA during DEF export");
    return techViaName(id.packed());
  }

  [[nodiscard]] std::string_view viaName(DesignViaId id) const
  {
    if (!id)
      throw std::logic_error("Design references an invalid Design VIA during DEF export");
    return designViaName(id.packed());
  }

  [[nodiscard]] std::string_view viaName(const DesignWireVia& via) const
  {
    if (via.tech_via)
      return viaName(via.tech_via);
    if (via.design_via)
      return viaName(via.design_via);
    throw std::logic_error("wire VIA reference is invalid");
  }

 private:
  std::vector<IndexedEntry<TechLayerInfo>> _layers;
  std::vector<IndexedEntry<std::string>> _tech_vias;
  entt::dense_map<uint64_t, const std::string*> _design_vias;
};

inline std::string_view orientationName(DesignOrientation orientation)
{
  switch (orientation) {
    case DesignOrientation::kN:
      return "N";
    case DesignOrientation::kS:
      return "S";
    case DesignOrientation::kE:
      return "E";
    case DesignOrientation::kW:
      return "W";
    case DesignOrientation::kFN:
      return "FN";
    case DesignOrientation::kFS:
      return "FS";
    case DesignOrientation::kFE:
      return "FE";
    case DesignOrientation::kFW:
      return "FW";
  }
  throw std::logic_error("invalid design orientation during DEF export");
}

inline std::string_view signalUseName(DesignSignalUse use)
{
  switch (use) {
    case DesignSignalUse::kNone:
      return {};
    case DesignSignalUse::kSignal:
      return "SIGNAL";
    case DesignSignalUse::kAnalog:
      return "ANALOG";
    case DesignSignalUse::kPower:
      return "POWER";
    case DesignSignalUse::kGround:
      return "GROUND";
    case DesignSignalUse::kClock:
      return "CLOCK";
    case DesignSignalUse::kTieOff:
      return "TIEOFF";
    case DesignSignalUse::kScan:
      return "SCAN";
    case DesignSignalUse::kReset:
      return "RESET";
  }
  throw std::logic_error("invalid signal use during DEF export");
}

inline void writePolygon(DefTextOutput& output, const std::vector<Point>& polygon)
{
  for (const auto point : polygon) {
    output << " ( " << point.x << ' ' << point.y << " )";
  }
}

void writeProperties(DefTextOutput& output, const std::vector<DesignProperty>& properties);
void writeObjectProperties(DefTextOutput& output, const DesignStore& design, DesignEntity entity);
void writeViasAndNonDefaultRules(DefTextOutput& output, const DesignStore& design, const DefNameCache& names);
void writeNets(DefTextOutput& output, const DesignStore& design, const DefNameCache& names);
void writeFloorplanSections(DefTextOutput& output, const DesignStore& design, const DefNameCache& names,
                            const DefFloorplanExtensions& extensions, const std::vector<DesignInstanceId>& instances,
                            const std::vector<DesignRegionId>& regions, const entt::dense_map<uint64_t, std::string>& inline_region_names);

}  // namespace eccdb::def_detail

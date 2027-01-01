// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <algorithm>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

#include "FastSTAClockTiming.hh"
#include "FastSTATypes.hh"

namespace icts {
class FastStaOutputNets
{
 public:
  FastStaOutputNets() = default;
  FastStaOutputNets(std::initializer_list<FastStaNetId> ids) { assign(ids); }
  FastStaOutputNets(const FastStaOutputNets& other) { assign(other.values()); }
  FastStaOutputNets(FastStaOutputNets&& other) noexcept : _value(std::exchange(other._value, kInvalidFastStaNetId)) {}
  ~FastStaOutputNets() { clear(); }
  auto operator=(const FastStaOutputNets& other) -> FastStaOutputNets&
  {
    if (this != &other) {
      assign(other.values());
    }
    return *this;
  }
  auto operator=(FastStaOutputNets&& other) noexcept -> FastStaOutputNets&
  {
    if (this != &other) {
      clear();
      _value = std::exchange(other._value, kInvalidFastStaNetId);
    }
    return *this;
  }
  auto operator=(const std::vector<FastStaNetId>& ids) -> FastStaOutputNets&
  {
    assign(ids);
    return *this;
  }
  auto operator=(std::initializer_list<FastStaNetId> ids) -> FastStaOutputNets&
  {
    assign(ids);
    return *this;
  }
  [[nodiscard]] auto values() const -> std::span<const FastStaNetId>
  {
    if (isMultiple()) {
      return std::span<const FastStaNetId>(*multipleValues());
    }
    return {&_value, _value == kInvalidFastStaNetId ? 0U : 1U};
  }
  [[nodiscard]] auto begin() const { return values().begin(); }
  [[nodiscard]] auto end() const { return values().end(); }
  [[nodiscard]] auto size() const -> std::size_t { return values().size(); }
  [[nodiscard]] auto empty() const -> bool { return _value == kInvalidFastStaNetId; }
  [[nodiscard]] auto front() const -> FastStaNetId { return values().front(); }
  auto push_back(FastStaNetId id) -> void
  {
    if (isMultiple()) {
      multipleValues()->push_back(id);
    } else if (empty()) {
      setSingle(id);
    } else {
      setMultiple(std::make_unique<NetList>(std::initializer_list<FastStaNetId>{_value, id}));
    }
  }
  auto erase(FastStaNetId id) -> void
  {
    if (isMultiple()) {
      auto* values = multipleValues();
      std::erase(*values, id);
      if (values->size() <= 1U) {
        const auto remaining = values->empty() ? kInvalidFastStaNetId : values->front();
        delete values;
        setSingle(remaining);
      }
    } else if (_value == id) {
      _value = kInvalidFastStaNetId;
    }
  }
  auto clear() noexcept -> void
  {
    if (isMultiple()) {
      delete multipleValues();
    }
    _value = kInvalidFastStaNetId;
  }

 private:
  using NetList = std::vector<FastStaNetId>;
  static constexpr auto kListFlag = FastStaNetId{1} << (std::numeric_limits<FastStaNetId>::digits - 1U);
  static_assert(sizeof(FastStaNetId) == sizeof(std::uintptr_t));
  [[nodiscard]] auto isMultiple() const -> bool { return !empty() && (_value & kListFlag) != 0U; }
  [[nodiscard]] auto multipleValues() const -> NetList* { return reinterpret_cast<NetList*>(_value & ~kListFlag); }
  auto setSingle(FastStaNetId id) -> void
  {
    if (id != kInvalidFastStaNetId && id >= kListFlag) {
      throw std::length_error("FastSTA output net index out of range");
    }
    _value = id;
  }
  auto setMultiple(std::unique_ptr<NetList> values) -> void
  {
    const auto address = reinterpret_cast<std::uintptr_t>(values.get());
    if ((address & kListFlag) != 0U) {
      throw std::overflow_error("FastSTA output net list address out of range");
    }
    clear();
    _value = address | kListFlag;
    (void) values.release();
  }
  auto assign(std::span<const FastStaNetId> ids) -> void
  {
    if (ids.size() > 1U) {
      setMultiple(std::make_unique<NetList>(ids.begin(), ids.end()));
    } else {
      clear();
      setSingle(ids.empty() ? kInvalidFastStaNetId : ids.front());
    }
  }
  FastStaNetId _value = kInvalidFastStaNetId;
};
class FastStaIncomingNet
{
 public:
  FastStaIncomingNet() = default;
  FastStaIncomingNet(FastStaNetId id) { *this = id; }
  auto operator=(FastStaNetId id) -> FastStaIncomingNet&
  {
    if (id == kInvalidFastStaNetId) {
      _id = kInvalidFastStaPointIndex;
    } else if (id < kInvalidFastStaPointIndex) {
      _id = static_cast<FastStaPointIndex>(id);
    } else {
      throw std::length_error("FastSTA incoming net index out of range");
    }
    return *this;
  }
  [[nodiscard]] operator FastStaNetId() const { return _id == kInvalidFastStaPointIndex ? kInvalidFastStaNetId : _id; }

 private:
  FastStaPointIndex _id = kInvalidFastStaPointIndex;
};
}  // namespace icts

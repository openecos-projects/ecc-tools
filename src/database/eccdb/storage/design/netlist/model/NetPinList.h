// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <memory>
#include <stdexcept>
#include <vector>

#include <entt/container/dense_map.hpp>

#include "common/DenseMapCapacity.h"

namespace eccdb {

template <typename Id>
struct NetPinList
{
  std::vector<Id> values;

  void append(Id id)
  {
    if (!_positions && values.size() == kInlineSearchLimit) {
      buildPositions();
    }
    if (_positions) {
      detail::reserveDenseMapInsert(*_positions);
    }
    values.push_back(id);
    if (_positions) {
      try {
        if (!_positions->emplace(id.packed(), values.size() - 1).second) {
          throw std::logic_error("duplicate design net reverse connection");
        }
      } catch (...) {
        values.pop_back();
        throw;
      }
    }
  }

  void erase(Id id)
  {
    if (!_positions) {
      const auto found = std::find(values.begin(), values.end(), id);
      if (found == values.end()) {
        throw std::logic_error("design net reverse connection is inconsistent");
      }
      values.erase(found);
      return;
    }

    const auto found = _positions->find(id.packed());
    if (found == _positions->end()) {
      throw std::logic_error("design net reverse connection is inconsistent");
    }
    const auto position = found->second;
    const auto moved = values.back();
    values[position] = moved;
    _positions->find(moved.packed())->second = position;
    _positions->erase(found);
    values.pop_back();
    if (values.size() <= kInlineSearchLimit) {
      _positions.reset();
    }
  }

  void rebuildPositions()
  {
    if (values.size() > kInlineSearchLimit) {
      buildPositions();
    } else {
      _positions.reset();
    }
  }

 private:
  static constexpr std::size_t kInlineSearchLimit = 32;
  using Positions = entt::dense_map<decltype(Id{}.packed()), std::size_t>;

  void buildPositions()
  {
    auto positions = std::make_unique<Positions>();
    positions->reserve(values.size() + 1);
    for (std::size_t index = 0; index < values.size(); ++index) {
      if (!positions->emplace(values[index].packed(), index).second) {
        throw std::logic_error("duplicate design net reverse connection");
      }
    }
    _positions = std::move(positions);
  }

  std::unique_ptr<Positions> _positions;
};

}  // namespace eccdb

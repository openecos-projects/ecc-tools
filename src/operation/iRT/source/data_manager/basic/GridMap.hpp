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

#include <limits>
#include <memory>
#include <stdexcept>

#include "Logger.hpp"
#include "RTHeader.hpp"

namespace irt {

template <typename T>
class GridMap
{
 public:
  GridMap() = default;
  GridMap(int32_t x_size, int32_t y_size) { init(x_size, y_size); }
  GridMap(int32_t x_size, int32_t y_size, T value) { init(x_size, y_size, value); }
  GridMap(const GridMap& other) { copy(other); }
  GridMap(GridMap&& other) noexcept { swap(other); }
  ~GridMap() = default;
  GridMap& operator=(const GridMap& other)
  {
    if (this != &other) {
      GridMap copy(other);
      swap(copy);
    }
    return *this;
  }
  GridMap& operator=(GridMap&& other) noexcept
  {
    if (this != &other) {
      GridMap moved(std::move(other));
      swap(moved);
    }
    return *this;
  }

  template <typename U>
  class Proxy
  {
   public:
    Proxy(int32_t y_size, U* data_array) : _y_size(y_size), _data_array(data_array) {}

    U& operator[](const size_t i) { return operator[](static_cast<int32_t>(i)); }

    U& operator[](const int32_t i) { return const_cast<U&>(static_cast<const Proxy&>(*this)[i]); }

    const U& operator[](const int32_t i) const
    {
      if (i < 0 || _y_size <= i) {
        RTLOG.error(Loc::current(), "The grid map index y ", i, " is out of bounds!");
      }
      return _data_array[i];
    }

    U& front() { return operator[](0); }

    U& back() { return operator[](_y_size - 1); }

   private:
    int32_t _y_size = 0;
    U* _data_array = nullptr;
  };

  Proxy<T> operator[](const size_t i) const { return operator[](static_cast<int32_t>(i)); }

  Proxy<T> operator[](const int32_t i) const
  {
    if (i < 0 || _x_size <= i) {
      RTLOG.error(Loc::current(), "The grid map index x ", i, " is out of bounds!");
    }
    return Proxy<T>(_y_size, _data_map[i]);
  }

  Proxy<T> front() { return operator[](0); }

  Proxy<T> back() { return operator[](_x_size - 1); }

  // getter
  int32_t get_x_size() const { return _x_size; }
  int32_t get_y_size() const { return _y_size; }
  // function
  inline void init(size_t x_size, size_t y_size);
  inline void init(int32_t x_size, int32_t y_size);
  inline void init(size_t x_size, size_t y_size, T value);
  inline void init(int32_t x_size, int32_t y_size, T value);
  // Borrow an existing element slab and row buffer for the lifetime of this view.
  void attachExternal(size_t x_size, size_t y_size, T* elements, T** rows)
  {
    GridMap view;
    view.setShape(checkedDimension(x_size), checkedDimension(y_size), elements, rows);
    swap(view);
  }
  void free()
  {
    GridMap empty_map;
    swap(empty_map);
  }
  inline bool empty() const;
  inline bool isInside(int32_t x, int32_t y) const;

 private:
  int32_t _x_size = 0;
  int32_t _y_size = 0;
  T** _data_map = nullptr;
  std::unique_ptr<T[]> _elements;
  std::unique_ptr<T*[]> _rows;

  static int32_t checkedDimension(size_t size)
  {
    if (size > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      throw std::length_error("GridMap dimension exceeds int32_t");
    }
    return static_cast<int32_t>(size);
  }
  void setShape(int32_t x_size, int32_t y_size, T* elements, T** rows)
  {
    _x_size = x_size;
    _y_size = y_size;
    _data_map = empty() ? nullptr : rows;
    if (_data_map != nullptr) {
      for (int32_t i = 0; i < _x_size; ++i) {
        _data_map[i] = elements + static_cast<size_t>(i) * _y_size;
      }
    }
  }
  void allocate(int32_t x_size, int32_t y_size)
  {
    if (x_size < 0 || y_size < 0) {
      RTLOG.error(Loc::current(), "The map size setting error!");
    }
    if (x_size != 0 && y_size != 0) {
      _elements.reset(new T[static_cast<size_t>(x_size) * y_size]);
      _rows.reset(new T*[x_size]);
    }
    setShape(x_size, y_size, _elements.get(), _rows.get());
  }
  void swap(GridMap& other) noexcept
  {
    std::swap(_x_size, other._x_size);
    std::swap(_y_size, other._y_size);
    std::swap(_data_map, other._data_map);
    _elements.swap(other._elements);
    _rows.swap(other._rows);
  }
  void copy(const GridMap& other)
  {
    allocate(other._x_size, other._y_size);
    if (!empty()) {
      std::copy_n(other._data_map[0], static_cast<size_t>(_x_size) * _y_size, _elements.get());
    }
  }
  void assignDataMap(const T& value)
  {
    if (!empty()) {
      std::fill_n(_elements.get(), static_cast<size_t>(_x_size) * _y_size, value);
    }
  }
};

template <typename T>
inline void GridMap<T>::init(size_t x_size, size_t y_size)
{
  init(checkedDimension(x_size), checkedDimension(y_size));
}

template <typename T>
inline void GridMap<T>::init(int32_t x_size, int32_t y_size)
{
  GridMap map;
  map.allocate(x_size, y_size);
  if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, double>) {
    map.assignDataMap(0);
  }
  swap(map);
}

template <typename T>
inline void GridMap<T>::init(size_t x_size, size_t y_size, T value)
{
  init(checkedDimension(x_size), checkedDimension(y_size), value);
}

template <typename T>
inline void GridMap<T>::init(int32_t x_size, int32_t y_size, T value)
{
  GridMap map;
  map.allocate(x_size, y_size);
  map.assignDataMap(value);
  swap(map);
}

template <typename T>
inline bool GridMap<T>::empty() const
{
  return _x_size == 0 || _y_size == 0;
}

template <typename T>
inline bool GridMap<T>::isInside(int32_t x, int32_t y) const
{
  return 0 <= x && x < _x_size && 0 <= y && y < _y_size;
}

}  // namespace irt

// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#pragma once

#include <pybind11/numpy.h>

#include <memory>
#include <vector>

namespace python_interface::sdk {

template <typename T>
pybind11::array readonlyArray(const std::vector<T>& values, const pybind11::object& owner,
                              const pybind11::dtype& dtype = pybind11::dtype::of<T>())
{
  static const T empty{};
  pybind11::array array(dtype, {static_cast<pybind11::ssize_t>(values.size())}, {static_cast<pybind11::ssize_t>(sizeof(T))},
                        values.empty() ? &empty : values.data(), owner);
  array.attr("setflags")(false);
  return array;
}

template <typename T>
pybind11::capsule arrayOwner(std::unique_ptr<T> owner)
{
  pybind11::capsule capsule(owner.get(), [](void* data) { delete static_cast<T*>(data); });
  owner.release();
  return capsule;
}

template <typename T>
pybind11::array readonlyArray(std::vector<T> values)
{
  auto owner = std::make_unique<std::vector<T>>(std::move(values));
  const auto& data = *owner;
  return readonlyArray(data, arrayOwner(std::move(owner)));
}

}  // namespace python_interface::sdk

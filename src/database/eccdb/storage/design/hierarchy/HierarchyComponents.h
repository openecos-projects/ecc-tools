// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences;
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "design/netlist/model/NetlistComponents.h"

namespace eccdb {

// Module IDs index the hierarchy's module vector. Net indices in ports,
// bindings and buses refer to the nets of the owning module.
using DesignModuleId = std::size_t;

struct DesignModNet
{
  std::string name;
  DesignSignalUse use = DesignSignalUse::kNone;
};

struct DesignModPort
{
  std::string name;
  std::size_t net;
  DesignBlockTermDirection direction = DesignBlockTermDirection::kNone;
};

struct DesignModBinding
{
  std::string port;
  std::size_t net;
};

struct DesignModInst
{
  std::string name;
  // Exactly one target must be supplied.
  std::optional<DesignModuleId> module;
  LibraryCellMasterId master;
  std::vector<DesignModBinding> bindings;
};

struct DesignBus
{
  std::string name;
  int32_t left = 0;
  int32_t right = 0;
  // Bit-net indices in declared order (left to right).
  std::vector<std::size_t> bits;
};

struct DesignModule
{
  std::string name;
  std::vector<DesignModNet> nets;
  std::vector<DesignModPort> ports;
  std::vector<DesignModInst> instances;
  std::vector<DesignBus> buses;
};

}  // namespace eccdb

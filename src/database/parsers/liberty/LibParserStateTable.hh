// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>
#include <vector>

namespace eccdb {
class LibCell;
struct LibSequential;
struct LibStateTable
{
  std::vector<std::string> input_nodes;
  std::vector<std::string> internal_nodes;
  std::vector<std::vector<std::string>> rows;
  bool operator==(const LibStateTable&) const = default;
};
auto storeStateTable(LibCell& cell, const LibSequential& group) -> void;
auto finishStateTable(LibCell& cell, LibSequential& group) -> unsigned;
auto applyInternalPortAttribute(class LibPort* port, const char* attribute, void* value) -> bool;
}  // namespace eccdb

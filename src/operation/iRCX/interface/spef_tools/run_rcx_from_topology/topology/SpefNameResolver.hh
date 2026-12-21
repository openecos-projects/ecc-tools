// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file SpefNameResolver.hh
 * @brief SPEF delimiter translation and unique layout name matching for topology import.
 */
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>

#include "LayoutData.hpp"
#include "SpefParser.hh"

namespace ircx::run_rcx_from_topology {

enum class LookupStatus
{
  kUnique,
  kMissing,
  kAmbiguous,
};

template <typename T>
struct LookupResult
{
  LookupStatus status = LookupStatus::kMissing;
  T value{};

  bool isUnique() const { return status == LookupStatus::kUnique; }
  bool isMissing() const { return status == LookupStatus::kMissing; }
  bool isAmbiguous() const { return status == LookupStatus::kAmbiguous; }
};

// Maps normalized SPEF keys to layout entries while tracking duplicate collisions
// explicitly instead of silently overwriting or relying on sentinel values.
template <typename T>
class UniqueNameIndex
{
 public:
  void reserve(std::size_t count) { _entries.reserve(count); }

  void insert(std::string key, T value)
  {
    auto [it, inserted] = _entries.try_emplace(std::move(key), Entry{false, std::move(value)});
    if (!inserted) {
      it->second.ambiguous = true;
    }
  }

  LookupResult<T> find(const std::string& key) const
  {
    const auto it = _entries.find(key);
    if (it == _entries.end()) {
      return {LookupStatus::kMissing, T{}};
    }
    if (it->second.ambiguous) {
      return {LookupStatus::kAmbiguous, T{}};
    }
    return {LookupStatus::kUnique, it->second.value};
  }

 private:
  struct Entry
  {
    bool ambiguous = false;
    T value{};
  };

  std::unordered_map<std::string, Entry> _entries;
};

// SPEF file delimiters declared by *DIVIDER, *DELIMITER, and *BUS_DELIMITER.
struct SpefDelimiters
{
  char hierarchy = '/';
  char pin = ':';
  std::string bus = "[]";

  static SpefDelimiters fromExchange(const spef::Exchange& exchange);

  // Translate a LayoutData name ('/' hierarchy, ':' pin, '[]' bus) into the
  // key spelling used by this SPEF file after name expansion.
  std::string toFileKey(std::string_view layout_name) const;
};

// Resolves SPEF net and pin names against LayoutData under the file's declared
// delimiters, disambiguating mismatched *BUS_DELIMITER headers before expansion.
class SpefNameResolver
{
 public:
  // Inspect exchange headers before SpefReader::expandName(), disambiguate
  // *BUS_DELIMITER if needed, and build the layout net lookup index.
  bool prepare(LayoutData& layout, spef::Exchange& exchange, bool strict = true);

  LookupResult<int32_t> lookupNet(const std::string& raw_spef_name) const;
  UniqueNameIndex<const std::string*> buildPinIndex(Net& net) const;

  static bool isPinConnection(const spef::ConnEntry& conn);

 private:
  SpefDelimiters _delimiters;
  UniqueNameIndex<int32_t> _net_index;
};

}  // namespace ircx::run_rcx_from_topology

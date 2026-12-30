// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include <entt/container/dense_map.hpp>

namespace eccdb {

enum class SymbolId : uint32_t { kInvalid = 0 };

class SymbolTable
{
 public:
  static constexpr std::size_t kBlockBytes = 65536;

  struct Range
  {
    uint64_t offset;
    uint32_t length;
  };

  struct BulkData
  {
    std::vector<char> bytes;
    // Entry zero represents kInvalid. Remaining entries are in SymbolId order.
    std::vector<Range> ranges;
  };

  SymbolTable() = default;
  SymbolTable(const SymbolTable&) = delete;
  SymbolTable& operator=(const SymbolTable&) = delete;

  [[nodiscard]] SymbolId intern(std::string_view text);
  [[nodiscard]] SymbolId find(std::string_view text) const noexcept;
  [[nodiscard]] std::string_view view(SymbolId id) const noexcept;
  [[nodiscard]] uint32_t count() const noexcept;
  [[nodiscard]] bool valid(SymbolId id) const noexcept;

  void reserve(uint32_t symbol_count, std::size_t total_bytes);
  [[nodiscard]] BulkData exportBulk() const;
  // Installs a contiguous arena in an empty table, preserving incoming IDs.
  void importBulk(std::span<const char> bytes, std::span<const Range> ranges);

 private:
  std::deque<std::array<char, kBlockBytes>> _blocks;
  std::size_t _block = 0;
  std::size_t _offset = 0;
  std::vector<std::unique_ptr<char[]>> _large;
  std::vector<std::string_view> _entries;
  entt::dense_map<std::string_view, SymbolId> _lookup;
};

}  // namespace eccdb

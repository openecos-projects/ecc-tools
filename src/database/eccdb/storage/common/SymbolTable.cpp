// SPDX-License-Identifier: MulanPSL-2.0

#include "common/SymbolTable.h"

#include <algorithm>
#include <limits>
#include <stdexcept>

#include "common/DenseMapCapacity.h"

namespace eccdb {

SymbolId SymbolTable::intern(std::string_view text)
{
  const auto existing = find(text);
  if (text.empty() || existing != SymbolId::kInvalid) {
    return existing;
  }
  if (text.size() > std::numeric_limits<uint32_t>::max() || count() == std::numeric_limits<uint32_t>::max()) {
    throw std::length_error("symbol table capacity exceeded");
  }

  char* data;
  if (text.size() > kBlockBytes) {
    data = _large.emplace_back(std::make_unique_for_overwrite<char[]>(text.size())).get();
  } else {
    if (text.size() > kBlockBytes - _offset) {
      ++_block;
      _offset = 0;
    }
    if (_block == _blocks.size()) {
      _blocks.emplace_back();
    }
    data = _blocks[_block].data() + _offset;
    _offset += text.size();
  }
  std::copy(text.begin(), text.end(), data);
  const std::string_view stable{data, text.size()};
  const auto id = static_cast<SymbolId>(count() + 1);
  detail::reserveDenseMapInsert(_lookup);
  _entries.push_back(stable);
  try {
    _lookup.emplace(stable, id);
  } catch (...) {
    _entries.pop_back();
    throw;
  }
  return id;
}

SymbolId SymbolTable::find(std::string_view text) const noexcept
{
  const auto found = _lookup.find(text);
  return found == _lookup.end() ? SymbolId::kInvalid : found->second;
}

std::string_view SymbolTable::view(SymbolId id) const noexcept
{
  return valid(id) ? _entries[static_cast<uint32_t>(id) - 1] : std::string_view{};
}

uint32_t SymbolTable::count() const noexcept
{
  return static_cast<uint32_t>(_entries.size());
}

bool SymbolTable::valid(SymbolId id) const noexcept
{
  return id != SymbolId::kInvalid && static_cast<uint32_t>(id) <= count();
}

void SymbolTable::reserve(uint32_t symbol_count, std::size_t total_bytes)
{
  _entries.reserve(symbol_count);
  _lookup.reserve(symbol_count);
  const auto blocks = total_bytes / kBlockBytes + (total_bytes % kBlockBytes != 0);
  while (_blocks.size() < blocks) {
    _blocks.emplace_back();
  }
}

SymbolTable::BulkData SymbolTable::exportBulk() const
{
  BulkData output;
  output.ranges.reserve(_entries.size() + 1);
  output.ranges.push_back({0, 0});
  for (const auto text : _entries) {
    output.ranges.push_back({output.bytes.size(), static_cast<uint32_t>(text.size())});
    output.bytes.insert(output.bytes.end(), text.begin(), text.end());
  }
  return output;
}

void SymbolTable::importBulk(std::span<const char> bytes, std::span<const Range> ranges)
{
  if (count() != 0 || ranges.empty() || ranges.front().offset != 0 || ranges.front().length != 0
      || ranges.size() - 1 > std::numeric_limits<uint32_t>::max()) {
    throw std::invalid_argument("invalid symbol table import");
  }

  auto arena = std::make_unique_for_overwrite<char[]>(bytes.size());
  std::copy(bytes.begin(), bytes.end(), arena.get());
  decltype(_entries) entries;
  decltype(_lookup) lookup;
  entries.reserve(ranges.size() - 1);
  lookup.reserve(ranges.size() - 1);
  std::size_t offset = 0;
  for (const auto range : ranges.subspan(1)) {
    if (range.offset != offset || range.length == 0 || range.length > bytes.size() - offset) {
      throw std::invalid_argument("invalid symbol table range");
    }
    const auto text = entries.emplace_back(arena.get() + offset, range.length);
    if (!lookup.emplace(text, static_cast<SymbolId>(entries.size())).second) {
      throw std::invalid_argument("duplicate symbol table entry");
    }
    offset += range.length;
  }
  if (offset != bytes.size()) {
    throw std::invalid_argument("invalid symbol table arena size");
  }
  _large.push_back(std::move(arena));
  _entries.swap(entries);
  _lookup.swap(lookup);
}

}  // namespace eccdb

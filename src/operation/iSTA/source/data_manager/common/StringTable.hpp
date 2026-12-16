// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace ista {
// IDs are local to their owning table. Zero always denotes the empty string.
struct StringId
{
  std::uint32_t value = 0;
  bool operator==(const StringId&) const = default;
};

// Append-only, session-owned names. A flat index stores IDs rather than owning
// another copy of each key or allocating one hash node per name. Deque keeps
// returned const string references stable across insertions and index growth.
// Mutation is confined to design/graph construction, before parallel analysis.
class StringTable
{
 public:
  StringTable() : _names(1), _slots(16) {}
  StringId intern(std::string_view name)
  {
    if (name.empty())
      return {};
    auto slot = findSlot(name, _slots);
    if (_slots[slot].value != 0)
      return _slots[slot];
    if (_names.size() >= std::numeric_limits<std::uint32_t>::max())
      throw std::length_error("iSTA string ID space exhausted");
    if (_names.size() + 1 > _slots.size() / 2) {
      if (_slots.size() > _slots.max_size() / 2)
        throw std::length_error("iSTA string index capacity exhausted");
      std::vector<StringId> grown(_slots.size() * 2);
      for (std::size_t index = 1; index < _names.size(); ++index)
        grown[findSlot(_names[index], grown)] = StringId{static_cast<std::uint32_t>(index)};
      _slots.swap(grown);
      slot = findSlot(name, _slots);
    }
    const StringId id{static_cast<std::uint32_t>(_names.size())};
    _names.emplace_back(name);
    _slots[slot] = id;
    return id;
  }
  const std::string& get(StringId id) const { return _names.at(id.value); }
  std::size_t size() const { return _names.size(); }

 private:
  std::size_t findSlot(std::string_view name, const std::vector<StringId>& slots) const
  {
    const auto mask = slots.size() - 1;
    auto slot = std::hash<std::string_view>{}(name) & mask;
    while (slots[slot].value != 0 && _names[slots[slot].value] != name)
      slot = (slot + 1) & mask;
    return slot;
  }
  std::deque<std::string> _names;
  std::vector<StringId> _slots;
};
}  // namespace ista

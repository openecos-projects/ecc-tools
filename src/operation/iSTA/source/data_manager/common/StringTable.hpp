// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <array>
#include <atomic>
#include <memory>
#include <optional>
#include <mutex>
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

// Append-only session names. Segments never move; readers of published IDs do
// not lock or touch the mutable hash index. Only interning takes the writer
// mutex, so parallel propagation can create exception tags while other workers
// resolve previously published names. The flat index owns IDs, not strings.
class StringTable
{
 public:
  StringTable() : _slots(16) {}
  StringTable(const StringTable& other) : StringTable()
  {
    std::lock_guard lock(other._mutex);
    for (std::uint32_t i = 1; i < other.size(); ++i)
      intern(other.get(StringId{i}));
  }
  StringTable(StringTable&& other) : StringTable() { swapStorage(other); }
  StringTable& operator=(const StringTable& other)
  {
    if (this != &other) { StringTable copy(other); swapStorage(copy); }
    return *this;
  }
  StringTable& operator=(StringTable&& other)
  {
    if (this != &other) { StringTable moved(std::move(other)); swapStorage(moved); }
    return *this;
  }
  ~StringTable()
  {
    for (auto& entry : _directories)
      if (auto* directory = entry.load(std::memory_order_relaxed)) {
        for (auto& block : directory->blocks)
          delete block.load(std::memory_order_relaxed);
        delete directory;
      }
  }
  StringId intern(std::string_view name)
  {
    if (name.empty()) return {};
    std::lock_guard lock(_mutex);
    auto slot = findSlot(name, _slots);
    if (_slots[slot].value != 0) return _slots[slot];
    const auto count = size();
    if (count >= std::numeric_limits<std::uint32_t>::max())
      throw std::length_error("iSTA string ID space exhausted");
    if (count + 1 > _slots.size() / 2) {
      if (_slots.size() > _slots.max_size() / 2)
        throw std::length_error("iSTA string index capacity exhausted");
      std::vector<StringId> grown(_slots.size() * 2);
      for (std::uint32_t i = 1; i < count; ++i)
        grown[findSlot(get(StringId{i}), grown)] = StringId{i};
      _slots.swap(grown);
      slot = findSlot(name, _slots);
    }
    const StringId id{static_cast<std::uint32_t>(count)};
    auto& directory_slot = _directories[id.value >> 22];
    auto* directory = directory_slot.load(std::memory_order_relaxed);
    if (!directory) {
      directory = new Directory;
      directory_slot.store(directory, std::memory_order_release);
    }
    auto& block_slot = directory->blocks[(id.value >> 12) & 1023];
    auto* block = block_slot.load(std::memory_order_relaxed);
    if (!block) {
      block = new Block;
      block_slot.store(block, std::memory_order_release);
    }
    block->names[id.value & 4095] = name;
    _size.store(count + 1, std::memory_order_release);
    _slots[slot] = id;
    return id;
  }
  std::optional<StringId> find(std::string_view name) const
  {
    if (name.empty()) return StringId{};
    std::lock_guard lock(_mutex);
    const auto slot = findSlot(name, _slots);
    return _slots[slot].value ? std::optional<StringId>(_slots[slot]) : std::nullopt;
  }
  const std::string& get(StringId id) const
  {
    if (id.value >= _size.load(std::memory_order_acquire))
      throw std::out_of_range("iSTA invalid string ID");
    if (!id.value) return _empty;
    auto* directory = _directories[id.value >> 22].load(std::memory_order_acquire);
    auto* block = directory->blocks[(id.value >> 12) & 1023].load(std::memory_order_acquire);
    return block->names[id.value & 4095];
  }
  std::size_t size() const { return _size.load(std::memory_order_acquire); }

 private:
  struct Block { std::array<std::string, 4096> names; };
  struct Directory { std::array<std::atomic<Block*>, 1024> blocks{}; };
  void swapStorage(StringTable& other)
  {
    std::scoped_lock lock(_mutex, other._mutex);
    for (std::size_t i = 0; i < _directories.size(); ++i) {
      auto* old = _directories[i].load(std::memory_order_relaxed);
      _directories[i].store(other._directories[i].load(std::memory_order_relaxed), std::memory_order_relaxed);
      other._directories[i].store(old, std::memory_order_relaxed);
    }
    const auto old = size(); _size.store(other.size()); other._size.store(old);
    _slots.swap(other._slots);
  }
  std::size_t findSlot(std::string_view name, const std::vector<StringId>& slots) const
  {
    const auto mask = slots.size() - 1;
    auto slot = std::hash<std::string_view>{}(name) & mask;
    while (slots[slot].value != 0 && get(slots[slot]) != name)
      slot = (slot + 1) & mask;
    return slot;
  }
  std::string _empty;
  std::array<std::atomic<Directory*>, 1024> _directories{};
  std::atomic<std::size_t> _size{1};
  std::vector<StringId> _slots;
  mutable std::mutex _mutex;
};

// A small record borrows its session table once and holds only IDs. Graph and
// Network keep the shared owner alive, including through Database copies.
template <std::size_t Count>
struct IndexedNames
{
  const std::string& get(std::size_t field) const
  {
    static const std::string empty;
    return table ? table->get(ids[field]) : empty;
  }
  void set(StringTable& strings, std::size_t field, std::string_view value)
  {
    if (table && table != &strings)
      throw std::logic_error("cannot mix iSTA name tables in one record");
    setId(strings, field, strings.intern(value));
  }
  void setId(StringTable& strings, std::size_t field, StringId id)
  {
    if (table && table != &strings)
      throw std::logic_error("cannot mix iSTA name tables in one record");
    table = &strings; ids[field] = id;
  }
  StringTable* table = nullptr;
  std::array<StringId, Count> ids{};
};
}  // namespace ista

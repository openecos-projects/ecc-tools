// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include "common/StringTable.hpp"

namespace ista {
// Ordered name index. Keys borrow canonical strings owned by the shared
// session table; iteration still exposes const string references in lexical
// order. Temporary query strings are never retained.
template <typename T>
class NameMap {
  struct Less {
    using is_transparent = void;
    bool operator()(const std::string* a, const std::string* b) const { return *a < *b; }
    bool operator()(const std::string* a, std::string_view b) const { return *a < b; }
    bool operator()(std::string_view a, const std::string* b) const { return a < *b; }
  };
  using Map = std::map<const std::string*, T, Less>;
 public:
  explicit NameMap(std::shared_ptr<StringTable> strings) : _strings(std::move(strings)) {}
  void bindStrings(const std::shared_ptr<StringTable>& strings) {
    if (_strings == strings) return;
    if (!_map.empty()) throw std::logic_error("cannot rebind a populated name index");
    _strings = strings;
  }
  template <bool Const> class Iterator {
    using Base = std::conditional_t<Const, typename Map::const_iterator, typename Map::iterator>;
   public:
    struct Entry { const std::string& first; std::conditional_t<Const, const T&, T&> second; };
    using iterator_category = std::forward_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = Entry;
    using reference = Entry&;
    using pointer = Entry*;
    explicit Iterator(Base it) : _it(it) {}
    Iterator(const Iterator& other) : _it(other._it) {}
    Iterator& operator=(const Iterator& other) { _it = other._it; _entry.reset(); return *this; }
    Entry& operator*() const { if (!_entry) _entry.emplace(Entry{*_it->first, _it->second}); return *_entry; }
    Entry* operator->() const { return &**this; }
    Iterator& operator++() { ++_it; _entry.reset(); return *this; }
    Iterator operator++(int) { auto old = *this; ++*this; return old; }
    bool operator==(const Iterator& other) const { return _it == other._it; }
   private:
    Base _it;
    mutable std::optional<Entry> _entry;
  };
  auto begin() { return Iterator<false>(_map.begin()); }
  auto end() { return Iterator<false>(_map.end()); }
  auto begin() const { return Iterator<true>(_map.begin()); }
  auto end() const { return Iterator<true>(_map.end()); }
  auto find(std::string_view name) { return Iterator<false>(_map.find(name)); }
  auto find(std::string_view name) const { return Iterator<true>(_map.find(name)); }
  bool contains(std::string_view name) const { return _map.find(name) != _map.end(); }
  std::size_t count(std::string_view name) const { return contains(name); }
  T& operator[](std::string_view name) {
    if (auto it = _map.find(name); it != _map.end()) return it->second;
    return _map[&_strings->get(_strings->intern(name))];
  }
  T& at(std::string_view name) {
    auto it = _map.find(name);
    if (it == _map.end()) throw std::out_of_range("missing iSTA name");
    return it->second;
  }
  const T& at(std::string_view name) const {
    auto it = _map.find(name);
    if (it == _map.end()) throw std::out_of_range("missing iSTA name");
    return it->second;
  }
  template <typename... Args> auto try_emplace(std::string_view name, Args&&... args) {
    auto [it, inserted] = _map.try_emplace(&_strings->get(_strings->intern(name)), std::forward<Args>(args)...);
    return std::pair{Iterator<false>(it), inserted};
  }
  void clear() { _map.clear(); }
  bool empty() const { return _map.empty(); }
  std::size_t size() const { return _map.size(); }
  std::size_t erase(std::string_view name) { auto it = _map.find(name); if (it == _map.end()) return 0; _map.erase(it); return 1; }
 private:
  std::shared_ptr<StringTable> _strings;
  Map _map;
};
}  // namespace ista

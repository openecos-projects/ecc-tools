// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <cstdint>
#include <cstddef>
#include <iterator>
#include <initializer_list>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace ista {
namespace detail {
constexpr std::size_t enumTablePower(std::size_t n) { return n == 0 ? 1 : 3 * enumTablePower(n - 1); }
// Small numeric payloads live inline. Large/sparse objects use a lazy slot
// directory and individually owned values, preserving references on insertion.
// In particular, a non-clock point must not embed three ClockWaveforms or
// eagerly construct 27 empty path-tag maps.
template <typename T, std::size_t N> struct DenseEnumStorage {
  std::array<T, N> values{};
  T& get(std::size_t i) { return values[i]; }
  const T& get(std::size_t i) const { return values[i]; }
  void reset(std::size_t i) { values[i] = T{}; }
};
template <typename T, std::size_t N> struct SparseEnumStorage {
  using Slots = std::array<std::unique_ptr<T>, N>;
  std::unique_ptr<Slots> slots;
  SparseEnumStorage() = default;
  SparseEnumStorage(const SparseEnumStorage& other) {
    if (other.slots) {
      slots = std::make_unique<Slots>();
      for (std::size_t i = 0; i < N; ++i)
        if ((*other.slots)[i]) (*slots)[i] = std::make_unique<T>(*(*other.slots)[i]);
    }
  }
  SparseEnumStorage(SparseEnumStorage&&) noexcept = default;
  SparseEnumStorage& operator=(SparseEnumStorage&&) noexcept = default;
  SparseEnumStorage& operator=(const SparseEnumStorage& other) {
    if (this != &other) { SparseEnumStorage copy(other); slots.swap(copy.slots); }
    return *this;
  }
  T& get(std::size_t i) {
    if (!slots) slots = std::make_unique<Slots>();
    if (!(*slots)[i]) (*slots)[i] = std::make_unique<T>();
    return *(*slots)[i];
  }
  const T& get(std::size_t i) const { return *(*slots)[i]; }
  void reset(std::size_t i) { if (slots) (*slots)[i].reset(); }
};
// Enum values 0, 1 and 2 include the legacy kNone sentinel. Presence is
// independent of the numeric payload, including for empty intermediate maps.
template <typename T, bool Const, typename Storage, typename Key, typename... Rest> class EnumTableView;
template <typename T, bool Const, typename Storage, typename... Keys> struct EnumMapped { using type = EnumTableView<T, Const, Storage, Keys...>; };
template <typename T, bool Const, typename Storage> struct EnumMapped<T, Const, Storage> { using type = std::conditional_t<Const, const T&, T&>; };
template <typename T, bool Const, typename Storage, typename Key, typename... Rest>
class EnumTableView {
  using Pointer = std::conditional_t<Const, const Storage*, Storage*>;
  using Bits = std::conditional_t<Const, const std::uint64_t*, std::uint64_t*>;
  static constexpr auto stride = enumTablePower(sizeof...(Rest));
 public:
  using mapped_reference = typename EnumMapped<T, Const, Storage, Rest...>::type;
  struct Entry { Key first; mapped_reference second; };
  EnumTableView(Pointer data, Bits bits, std::size_t offset = 0, std::size_t node = 0)
      : _data(data), _bits(bits), _offset(offset), _node(node) {}
  bool contains(Key key) const { return (*_bits & bit(index(key))) != 0; }
  std::size_t count(Key key) const { return contains(key); }
  bool empty() const { return size() == 0; }
  std::size_t size() const { return contains(static_cast<Key>(0)) + contains(static_cast<Key>(1)) + contains(static_cast<Key>(2)); }
  decltype(auto) operator[](Key key) requires (!Const) {
    const auto i = index(key);
    decltype(auto) result = value(i);
    *_bits |= bit(i);
    return result;
  }
  decltype(auto) at(Key key) const {
    auto i = index(key);
    if (!contains(key)) throw std::out_of_range("iSTA absent timing dimension");
    return value(i);
  }
  class iterator {
   public:
    using iterator_category = std::forward_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = Entry;
    using reference = Entry&;
    using pointer = Entry*;
    iterator(EnumTableView view, std::size_t i) : _view(view), _index(i) { advance(); }
    iterator(const iterator& other) : _view(other._view), _index(other._index) {}
    iterator& operator=(const iterator& other) { _view = other._view; _index = other._index; _entry.reset(); return *this; }
    Entry& operator*() const { if (!_entry) _entry.emplace(Entry{static_cast<Key>(_index), _view.value(_index)}); return *_entry; }
    Entry* operator->() const { return &**this; }
    iterator& operator++() { ++_index; _entry.reset(); advance(); return *this; }
    iterator operator++(int) { auto old = *this; ++*this; return old; }
    bool operator==(const iterator& other) const { return _view._data == other._view._data && _view._node == other._view._node && _index == other._index; }
   private:
    void advance() { while (_index < 3 && !(_view._bits[0] & _view.bit(_index))) ++_index; }
    EnumTableView _view;
    std::size_t _index;
    mutable std::optional<Entry> _entry;
  };
  iterator begin() const { return iterator(*this, 0); }
  iterator end() const { return iterator(*this, 3); }
  iterator find(Key key) const { return iterator(*this, contains(key) ? index(key) : 3); }
  void clear() requires (!Const) {
    for (std::size_t i = 0; i < 3; ++i) {
      if constexpr (sizeof...(Rest)) value(i).clear();
      else _data->reset(_offset + i);
      *_bits &= ~bit(i);
    }
  }
  std::size_t erase(Key key) requires (!Const) {
    const auto had = count(key); const auto i = index(key);
    if constexpr (sizeof...(Rest)) value(i).clear(); else _data->reset(_offset + i);
    *_bits &= ~bit(i); return had;
  }
  template <typename Map> void assign(const Map& map) requires (!Const) {
    clear();
    for (const auto& [key, item] : map) {
      if constexpr (sizeof...(Rest)) (*this)[key].assign(item);
      else (*this)[key] = item;
    }
  }
  EnumTableView& operator=(std::initializer_list<std::pair<Key, T>> entries) requires (!Const && sizeof...(Rest) == 0) {
    clear();
    for (const auto& [key, item] : entries) (*this)[key] = item;
    return *this;
  }
  template <typename Map> bool equals(const Map& map) const {
    if (size() != map.size()) return false;
    for (auto& entry : *this) {
      auto other = map.find(entry.first);
      if (other == map.end()) return false;
      if constexpr (sizeof...(Rest)) { if (!entry.second.equals(other->second)) return false; }
      else if (entry.second != other->second) return false;
    }
    return true;
  }
 private:
  static std::size_t index(Key key) {
    const auto i = static_cast<std::size_t>(key);
    if (i >= 3) throw std::out_of_range("iSTA invalid timing dimension");
    return i;
  }
  std::uint64_t bit(std::size_t i) const { return std::uint64_t{1} << (_node * 3 + i); }
  decltype(auto) value(std::size_t i) const {
    if constexpr (sizeof...(Rest)) return EnumTableView<T, Const, Storage, Rest...>(_data, _bits, _offset + i * stride, _node * 3 + 1 + i);
    else return (_data->get(_offset + i));
  }
  Pointer _data;
  Bits _bits;
  std::size_t _offset, _node;
};
}  // namespace detail

// Contiguous numeric values, no per-dimension allocations. The views only
// borrow this object; copies and moves copy values and presence, never aliases.
template <typename T, bool Sparse, typename... Keys>
class BasicEnumTable {
  static_assert(sizeof...(Keys) > 0 && sizeof...(Keys) <= 3);
 public:
  using Storage = std::conditional_t<Sparse, detail::SparseEnumStorage<T, detail::enumTablePower(sizeof...(Keys))>,
                                              detail::DenseEnumStorage<T, detail::enumTablePower(sizeof...(Keys))>>;
  using View = detail::EnumTableView<T, false, Storage, Keys...>;
  using ConstView = detail::EnumTableView<T, true, Storage, Keys...>;
  BasicEnumTable() = default;
  BasicEnumTable(const BasicEnumTable&) = default;
  BasicEnumTable& operator=(const BasicEnumTable&) = default;
  BasicEnumTable(BasicEnumTable&& other) noexcept(std::is_nothrow_move_constructible_v<Storage>)
      : _values(std::move(other._values)), _presence(std::exchange(other._presence, 0)) {}
  BasicEnumTable& operator=(BasicEnumTable&& other) noexcept(std::is_nothrow_move_assignable_v<Storage>) {
    if (this != &other) { _values = std::move(other._values); _presence = std::exchange(other._presence, 0); }
    return *this;
  }
  template <typename Map> explicit BasicEnumTable(const Map& map) { view().assign(map); }
  auto view() { return View(&_values, &_presence); }
  auto view() const { return ConstView(&_values, &_presence); }
  template <typename Key> decltype(auto) operator[](Key key) { return view()[key]; }
  template <typename Key> decltype(auto) at(Key key) { return view().at(key); }
  template <typename Key> decltype(auto) at(Key key) const { return view().at(key); }
  template <typename Key> bool contains(Key key) const { return view().contains(key); }
  template <typename Key> auto count(Key key) const { return view().count(key); }
  template <typename Key> auto find(Key key) { return view().find(key); }
  template <typename Key> auto find(Key key) const { return view().find(key); }
  auto begin() { return view().begin(); }
  auto end() { return view().end(); }
  auto begin() const { return view().begin(); }
  auto end() const { return view().end(); }
  bool empty() const { return !_presence; }
  auto size() const { return view().size(); }
  void clear() { _values = {}; _presence = 0; }
  template <typename Key> auto erase(Key key) { return view().erase(key); }
  template <typename Map> BasicEnumTable& operator=(const Map& map) { view().assign(map); return *this; }
  bool operator==(const BasicEnumTable& other) const { return view().equals(other); }
  template <typename Map> bool operator==(const Map& map) const { return view().equals(map); }
 private:
  Storage _values;
  std::uint64_t _presence = 0;
};
template <typename T, typename... Keys> using EnumTable = BasicEnumTable<T, false, Keys...>;
template <typename T, typename... Keys> using SparseEnumTable = BasicEnumTable<T, true, Keys...>;
}  // namespace ista

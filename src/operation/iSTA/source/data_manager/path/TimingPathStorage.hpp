// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>
#include "common/StringTable.hpp"
#include "path/TimingPathPoint.hpp"

namespace ista {
// Immutable path-point snapshot. Parent IDs form a shared acyclic prefix graph.
// The seventh name slot holds either an explicit arc name or its derived owner.
// Numeric snapshots preserve earlier path selections when diversion repair later
// modifies the live propagation states. No snapshot owns strings or containers.
struct TimingPathNode {
  enum Name : std::size_t { kPin, kInstance, kCell, kNet, kSource, kSink, kArc };
  enum Flag : std::uint8_t { kDerivedArc = 1, kRcFailed = 2, kRcNonbounding = 4 };
  std::array<StringId, 7> names{};
  std::uint32_t predecessor = 0;
  double arrival = 0., required = 0., slack = 0., arc_delay = 0.;
  TransType transition = TransType::kNone;
  ArcType arc_type = ArcType::kNone;
  std::uint8_t flags = 0;
  bool operator==(const TimingPathNode& b) const {
    return names == b.names && predecessor == b.predecessor && transition == b.transition && arc_type == b.arc_type && flags == b.flags
        && std::bit_cast<std::uint64_t>(arrival) == std::bit_cast<std::uint64_t>(b.arrival)
        && std::bit_cast<std::uint64_t>(required) == std::bit_cast<std::uint64_t>(b.required)
        && std::bit_cast<std::uint64_t>(slack) == std::bit_cast<std::uint64_t>(b.slack)
        && std::bit_cast<std::uint64_t>(arc_delay) == std::bit_cast<std::uint64_t>(b.arc_delay);
  }
  std::uint64_t hash() const {
    std::uint64_t h = 1469598103934665603ULL;
    auto add = [&](std::uint64_t value) { h = (h ^ value) * 1099511628211ULL; h ^= h >> 32; };
    for (auto name : names) add(name.value);
    add(predecessor); add(static_cast<unsigned>(transition)); add(static_cast<unsigned>(arc_type)); add(flags);
    for (double value : {arrival, required, slack, arc_delay}) add(std::bit_cast<std::uint64_t>(value));
    return h;
  }
};

// One search owns the append-only builder. Published paths share its lifetime;
// after search, only the packed node array and canonical name owner remain.
// The flat build index stores IDs and allocates no individual hash nodes.
class TimingPathStorage {
 public:
  explicit TimingPathStorage(std::shared_ptr<StringTable> strings) : _strings(std::move(strings)), _nodes(1), _slots(16) {}
  std::uint32_t append(const TimingPathNode& node) {
    if (node.predecessor >= _nodes.size()) throw std::out_of_range("invalid timing path predecessor");
    if (_slots.empty()) rehash(std::max<std::size_t>(16, std::bit_ceil(_nodes.size() * 2)));
    auto slot = findSlot(node);
    if (_slots[slot]) return _slots[slot];
    if (_nodes.size() >= std::numeric_limits<std::uint32_t>::max()) throw std::length_error("timing path node IDs exhausted");
    if (_nodes.size() + 1 > _slots.size() / 2) { rehash(_slots.size() * 2); slot = findSlot(node); }
    const auto id = static_cast<std::uint32_t>(_nodes.size());
    _nodes.push_back(node); _slots[slot] = id;
    return id;
  }
  const TimingPathNode& node(std::uint32_t id) const { return _nodes.at(id); }
  const std::string& name(StringId id) const { return _strings->get(id); }
  std::size_t size() const { return _nodes.size() - 1; }
  std::vector<std::uint32_t> order(std::uint32_t tail) const {
    std::vector<std::uint32_t> result;
    for (auto id = tail; id; id = node(id).predecessor) result.push_back(id);
    std::reverse(result.begin(), result.end());
    return result;
  }
  std::vector<TimingPathPoint> expand(std::uint32_t tail) const {
    const auto ids = order(tail);
    std::vector<TimingPathPoint> result; result.reserve(ids.size());
    for (auto id : ids) {
      const auto& n = node(id);
      auto& p = result.emplace_back();
      p.set_pin_name(name(n.names[TimingPathNode::kPin]));
      p.set_instance_name(name(n.names[TimingPathNode::kInstance]));
      p.set_cell_name(name(n.names[TimingPathNode::kCell]));
      p.set_net_name(name(n.names[TimingPathNode::kNet]));
      p.set_source_pin(name(n.names[TimingPathNode::kSource]));
      p.set_sink_pin(name(n.names[TimingPathNode::kSink]));
      p.set_arc_name(n.flags & TimingPathNode::kDerivedArc
          ? name(n.names[TimingPathNode::kArc]) + ":" + name(n.names[TimingPathNode::kSource]) + "->" + name(n.names[TimingPathNode::kSink])
          : name(n.names[TimingPathNode::kArc]));
      p.set_arc_type(n.arc_type); p.set_arc_delay(n.arc_delay); p.set_arrival(n.arrival);
      p.set_required(n.required); p.set_slack(n.slack); p.set_trans_type(n.transition);
      p.setRcFailed(n.flags & TimingPathNode::kRcFailed); p.setRcNonbounding(n.flags & TimingPathNode::kRcNonbounding);
    }
    return result;
  }
  void seal() { std::vector<std::uint32_t>{}.swap(_slots); }
 private:
  std::size_t findSlot(const TimingPathNode& value) const {
    const auto mask = _slots.size() - 1;
    auto slot = value.hash() & mask;
    while (_slots[slot] && !(_nodes[_slots[slot]] == value)) slot = (slot + 1) & mask;
    return slot;
  }
  void rehash(std::size_t capacity) {
    _slots.assign(capacity, 0);
    for (std::uint32_t id = 1; id < _nodes.size(); ++id) _slots[findSlot(_nodes[id])] = id;
  }
  std::shared_ptr<StringTable> _strings;
  std::vector<TimingPathNode> _nodes;
  std::vector<std::uint32_t> _slots;
};
}  // namespace ista

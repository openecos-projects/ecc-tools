#pragma once

#include <algorithm>
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

#include "LayerCoord.hpp"
#include "ReplayShapeKey.h"
#include "json.hpp"

namespace irt::replay {
using ecc::replay::ShapeHash;
using Json = nlohmann::json;

// Never acquired by the capture session or cache deleters. Keep the producer's
// read/diff/commit/apply cycle together, including the post-rename updates.
inline std::mutex producer_mutex;

inline void hashCoord(ShapeHash& hash, const LayerCoord& coord)
{
  hash.addInt(coord.get_x());
  hash.addInt(coord.get_y());
  hash.addInt(coord.get_layer_idx());
}

enum class Kind : uint8_t
{
  kWire,
  kVia,
  kPatch,
  kGuide,
  kViolation
};
struct CompactShapeId
{
  uint64_t hash;
  uint32_t ordinal;
  Kind kind;

  bool operator==(const CompactShapeId&) const = default;
  bool operator<(const CompactShapeId& rhs) const { return std::tie(kind, hash, ordinal) < std::tie(rhs.kind, rhs.hash, rhs.ordinal); }
  std::string key() const
  {
    static constexpr std::string_view prefixes[] = {"rt:wire:", "rt:via:", "rt:route_patch:", "guide:", "violation:"};
    return ecc::replay::ShapeKeys::format(prefixes[static_cast<size_t>(kind)], hash, ordinal);
  }
};
static_assert(sizeof(CompactShapeId) == 16);

struct NetEntry
{
  uint64_t raw_digest;
  std::vector<CompactShapeId> shapes;
};
using NetCache = std::map<int32_t, NetEntry>;

struct Changes
{
  Json objects = Json::object();
  Json remove = Json::array();
  NetCache updates;
  std::vector<int32_t> erases;

  void eraseNet(int32_t net, const NetEntry& entry)
  {
    for (const auto& id : entry.shapes)
      remove.push_back(id.key());
    erases.push_back(net);
  }

  void apply(NetCache& cache)
  {
    for (auto net : erases)
      cache.erase(net);
    // Transfer already allocated nodes for new nets; move only the changed
    // vectors for existing nets. No cache allocations after publication.
    if (cache.empty()) {
      cache.swap(updates);
      return;
    }
    cache.merge(updates);
    for (auto& [net, entry] : updates)
      cache.at(net) = std::move(entry);
  }

  // Sort only one changed net's transient descriptors at a time. Equal
  // payloads are interchangeable, so their ordinal is just the run index.
  template <typename Shape, typename Render>
  std::vector<CompactShapeId> diff(std::span<const CompactShapeId> old, std::vector<Shape>& current, Render render)
  {
    std::sort(current.begin(), current.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    std::vector<CompactShapeId> ids;
    ids.reserve(current.size());
    auto it = old.begin();
    for (const auto& shape : current) {
      auto id = shape.id;
      if (!ids.empty() && ids.back().kind == id.kind && ids.back().hash == id.hash)
        id.ordinal = ids.back().ordinal + 1;
      ids.push_back(id);
      while (it != old.end() && *it < id)
        remove.push_back((it++)->key());
      if (it != old.end() && *it == id)
        ++it;
      else
        objects[id.key()] = render(shape);
    }
    while (it != old.end())
      remove.push_back((it++)->key());
    return ids;
  }
};
}  // namespace irt::replay

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "Wrapper.hh"

namespace icts {

struct CtsTimingInstance
{
  std::string name;
  std::string master;
};

struct CtsTimingPin
{
  // The canonical name is the immutable key in the snapshot's pin table.
  std::string_view name;
  const CtsTimingInstance* instance = nullptr;
  int32_t x = 0;
  int32_t y = 0;
  bool connected = false;
  bool input = false;
  bool output = false;

  [[nodiscard]] auto port() const -> std::string_view { return instance ? name.substr(instance->name.size() + 1U) : name; }
};

struct CtsTimingNet
{
  std::string name;
  const CtsTimingPin* driver = nullptr;
  std::vector<const CtsTimingPin*> pins;
};

// The graph and its live FastSTA context share the same immutable projection.
// The source database can be edited after collection without invalidating
// names, pin identities, or the coordinates used to construct signal RC.
struct CtsTimingSnapshot
{
  CtsTimingSnapshot() = default;
  CtsTimingSnapshot(const CtsTimingSnapshot&) = delete;
  auto operator=(const CtsTimingSnapshot&) -> CtsTimingSnapshot& = delete;

  std::vector<CtsTimingInstance> instances;
  std::unordered_map<std::string, CtsTimingPin> pins;
  std::vector<CtsTimingNet> nets;
  std::unordered_map<std::string_view, const CtsTimingNet*> net_index;

  [[nodiscard]] auto findPin(const std::string& name) const -> const CtsTimingPin*
  {
    const auto found = pins.find(name);
    return found == pins.end() ? nullptr : &found->second;
  }
  [[nodiscard]] auto findNet(std::string_view name) const -> const CtsTimingNet*
  {
    const auto found = net_index.find(name);
    return found == net_index.end() ? nullptr : found->second;
  }
};

class CtsTimingSource
{
 public:
  virtual ~CtsTimingSource() = default;
  [[nodiscard]] virtual auto timingSnapshot(std::string& diagnostic) const -> std::shared_ptr<const CtsTimingSnapshot> = 0;
  [[nodiscard]] virtual auto signalRoutingAnchor() const -> std::string_view = 0;
  [[nodiscard]] virtual auto signalRoutingAuthority(std::string_view anchor_name, std::optional<unsigned> anchor_level = {}) const
      -> WrapperSignalRoutingAuthority = 0;
};

}  // namespace icts

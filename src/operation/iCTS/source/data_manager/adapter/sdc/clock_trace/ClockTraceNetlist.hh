// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <deque>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace icts {

struct TraceInstance;
struct TraceNet;

enum class TraceDirection
{
  kUnknown,
  kInput,
  kOutput,
  kInOut
};

struct TracePin
{
  std::string name;
  TraceDirection direction;
  bool clock;
  TraceInstance* instance;
  TraceNet* net;
  std::optional<bool> supply;
  bool isPort() const { return instance == nullptr; }
};

struct TraceInstance
{
  std::string name;
  std::string master;
  bool macro = false;
  bool pad = false;
  bool sequential = false;
  std::vector<TracePin*> pins;
};

struct TraceNet
{
  std::string name;
  bool clock;
  std::vector<TracePin*> pins;
};

// A trace owns its topology. Addresses remain stable on insertion and the
// resolver reads a frozen view, including during parallel ownership scans.
class ClockTraceNetlist
{
 public:
  ClockTraceNetlist() = default;
  ClockTraceNetlist(const ClockTraceNetlist&) = delete;
  ClockTraceNetlist& operator=(const ClockTraceNetlist&) = delete;

  auto addNet(const std::string& name, bool clock) -> TraceNet*
  {
    auto [it, added] = _nets.try_emplace(name, name, clock);
    if (added)
      _ordered_nets.push_back(&it->second);
    return &it->second;
  }

  auto addInstance(const std::string& name, const std::string& master) -> TraceInstance* { return &_instances.try_emplace(name, name, master).first->second; }

  auto addPin(const std::string& name, TraceDirection direction, bool clock, TraceInstance* instance, TraceNet* net, std::optional<bool> supply = std::nullopt)
      -> TracePin*
  {
    auto* pin = &_pins.emplace_back(name, direction, clock, instance, net, supply);
    if (instance)
      instance->pins.push_back(pin);
    else
      _ports.emplace(name, pin);
    if (net)
      net->pins.push_back(pin);
    return pin;
  }

  auto nets() const -> const std::vector<TraceNet*>& { return _ordered_nets; }
  auto net(const std::string& name) const -> const TraceNet*
  {
    const auto it = _nets.find(name);
    return it == _nets.end() ? nullptr : &it->second;
  }

  auto port(const std::string& name) const -> const TracePin*
  {
    const auto it = _ports.find(name);
    return it == _ports.end() ? nullptr : it->second;
  }

  auto pin(const std::string& name) const -> const TracePin*
  {
    // Prefer a real hierarchical pin. A separator can also be part of
    // a literal top-level port name in a native SDC object reference.
    for (const char separator : {'/', ':'}) {
      const auto split = name.rfind(separator);
      if (split == std::string::npos)
        continue;
      const auto inst = _instances.find(name.substr(0, split));
      if (inst == _instances.end())
        continue;
      const auto term = name.substr(split + 1);
      for (auto* pin : inst->second.pins) {
        if (pin->name == term)
          return pin;
      }
    }
    return port(name);
  }

 private:
  std::unordered_map<std::string, TraceNet> _nets;
  std::unordered_map<std::string, TraceInstance> _instances;
  std::unordered_map<std::string, TracePin*> _ports;
  std::vector<TraceNet*> _ordered_nets;
  std::deque<TracePin> _pins;
};

}  // namespace icts

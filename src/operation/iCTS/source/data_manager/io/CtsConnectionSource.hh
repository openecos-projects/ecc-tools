// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "Wrapper.hh"

namespace icts {

struct ClockPinConnection
{
  std::string name;
  std::string net;
  std::string special_net;
  bool routed = false;
  bool special_routed = false;
  bool non_pg_special = false;
};

struct ClockInstanceConnections
{
  std::string master;
  Point<int> origin;
  bool placed;
  std::vector<ClockPinConnection> pins;
};

struct ClockInputLoad
{
  std::string master;
  std::string port;
  Point<int> location;
};

struct ClockInputConnections
{
  WrapperInputDriverNet driver;
  std::vector<ClockInputLoad> other_loads;
};

class CtsConnectionSource
{
 public:
  virtual ~CtsConnectionSource() = default;
  [[nodiscard]] virtual auto clockInstanceConnections(const std::string& instance) const -> std::optional<ClockInstanceConnections> = 0;
  [[nodiscard]] virtual auto clockInputConnections(const std::string& instance, const std::string& port) const
      -> std::optional<ClockInputConnections> = 0;
  [[nodiscard]] virtual auto clockNetPinNames(const std::string& name) const -> std::optional<std::vector<std::string>> = 0;
  [[nodiscard]] virtual auto countClockNetDrivers(const std::string& name) const -> std::size_t = 0;
  [[nodiscard]] virtual auto hasPreexistingNetRouting(const std::string& name) const -> bool = 0;
  [[nodiscard]] virtual auto hasPreexistingClockEditName(const std::string& instance, const std::string& net) const -> bool = 0;
};

}  // namespace icts

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <functional>
#include <string>
#include <string_view>

namespace spef { class SpefReader; }

namespace ista {
class Parasitics;
class Network;
// SPEF adapter. Borrows the platform reader during conversion. Analysis owns its RC data.
class ReadParasitics {
 public:
  ReadParasitics(Parasitics& parasitics, const Network& network) : _parasitics(parasitics), _network(network) {}
  using IgnoreConductor = std::function<bool(std::string_view)>;
  void read(const spef::SpefReader* reader, const std::string& path, const IgnoreConductor& ignore_conductor);
 private:
  Parasitics& _parasitics;
  const Network& _network;
};
}

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once
namespace ista {
class Parasitics;
class Network;
// SPEF adapter. Borrows the platform reader during conversion. Analysis owns its RC data.
class ReadParasitics {
 public:
  ReadParasitics(Parasitics& parasitics, const Network& network) : _parasitics(parasitics), _network(network) {}
  void read();
 private:
  Parasitics& _parasitics;
  const Network& _network;
};
}

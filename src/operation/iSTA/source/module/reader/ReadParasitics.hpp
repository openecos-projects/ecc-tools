// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <span>
#include <string>

namespace spef {
struct ConnEntry;
struct Net;
struct ResCap;
class SpefReader;
}  // namespace spef

namespace ista {
class ParasiticNet;
class ParasiticNode;

class Parasitics;
class Network;
struct SpefBinding;
struct SpefElement;
struct SpefNameSyntax;
struct SpefNetMatch;
class ReadParasitics
{
 public:
  ReadParasitics(Parasitics& parasitics, const Network& network) : _parasitics(parasitics), _network(network) {}
  void read();
  // Native database users supply the parsed SPEF and source path explicitly.
  // This overload deliberately has no DataManager dependency.
  void read(spef::SpefReader* reader, const std::string& spef_path);

 private:
  Parasitics& _parasitics;
  const Network& _network;
  void readSections(const SpefNameSyntax& syntax, std::span<const SpefNetMatch> sections);
  void readNet(ParasiticNet& parasitic_net, const SpefBinding& binding);
  void readCapacitance(ParasiticNet& parasitic_net, const SpefElement& spef_cap, const std::string& driver_instance,
                       const std::string& driver_pin);
  void readResistance(ParasiticNet& parasitic_net, const SpefElement& spef_res);
  double readCapacitance(double spef_capacitance);
  double readResistance(double spef_resistance);
  double unitScale(std::string& spef_unit, std::string& target_unit);
  ParasiticNode& ensureNode(ParasiticNet& parasitic_net, const std::string& node_name);
};
}  // namespace ista

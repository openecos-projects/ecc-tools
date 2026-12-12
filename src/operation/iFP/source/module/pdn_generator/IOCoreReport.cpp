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
// MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#include <fstream>

#include "IOCoreTasks.hpp"
#include "Logger.hpp"

namespace ifp {

void reportIOCoreConnect(const Config& config, std::vector<IOPortTask>& tasks, std::vector<IOCoreFailure>& failures, const IOCoreRouteStats& stats,
                         const std::vector<std::string>& contact_details)
{
  std::vector<std::string> layer_details;
  int32_t connected_ports = 0;
  int32_t ports_with_any_contact = 0;
  for (auto& task : tasks) {
    const std::string terminal = task.instance->get_name() + "/" + task.instance->get_io_cell_pin_name() + " PORT " + std::to_string(task.port);
    bool complete = true;
    for (const auto& [layer, rails] : task.rails) {
      const auto& stats = task.layers[layer];
      if (config.pg_io_core_connect.require_each_pin_layer && stats.count() == 0) {
        failures.push_back({terminal, "NO_LEGAL_PATH_" + layer});
        complete = false;
      }
      std::string detail = FPUTIL.getString(terminal, " policy=straight outside_core_range=", task.outside_core, " layer=", layer, " rails=", rails.size(),
                                            " routes=", stats.count(), " stripes=", stats.stripes.size(), " direct=", stats.direct, " bridge=", stats.bridge,
                                            " candidates=", stats.candidates);
      for (const auto& [reason, count] : stats.rejected)
        detail += FPUTIL.getString(" ", reason, "=", count);
      layer_details.push_back(std::move(detail));
    }
    if (task.contacts < config.pg_io_core_connect.min_contacts_per_port) {
      failures.push_back({terminal, "INSUFFICIENT_CONTACTS"});
      complete = false;
    }
    if (task.contacts > 0)
      ++ports_with_any_contact;
    if (complete)
      ++connected_ports;
  }
  std::set<std::string> unresolved, outside_core_instances;
  for (const auto& failure : failures)
    unresolved.insert(failure.terminal);
  for (const auto& task : tasks)
    if (task.outside_core)
      outside_core_instances.insert(task.instance->get_name());

  FPLOG.info(Loc::current(), "IO core PG: ", connected_ports, " connected ports, ", unresolved.size(), " unresolved ports, ", ports_with_any_contact,
             " ports with any contact (direct=", stats.direct_connections, ", bridge=", stats.bridge_connections,
             ", cross_layer=", stats.cross_layer_connections, ", out_of_core_cells=", outside_core_instances.size(), ").");
  if (!config.pg_temp_directory_path.empty()) {
    std::ofstream report(config.pg_temp_directory_path + "/io_core_connect.rpt");
    report << "Connected ports: " << connected_ports << "\nUnresolved ports: " << unresolved.size() << "\nPorts with any contact: " << ports_with_any_contact
           << "\nDirect connections: " << stats.direct_connections << "\nBridge connections: " << stats.bridge_connections
           << "\nCross-layer bridge connections: " << stats.cross_layer_connections << "\nOut-of-core IO cells: " << outside_core_instances.size()
           << "\nPin cross-section failures: " << stats.pin_cross_section_failures << "\nStripe cross-section failures: " << stats.stripe_cross_section_failures
           << "\nIO inner-boundary failures: " << stats.io_inner_boundary_failures
           << "\nStripe inner-boundary failures: " << stats.stripe_inner_boundary_failures << "\n";
    for (const auto& failure : failures)
      report << failure.terminal << " " << failure.reason << "\n";
    report << "[layers]\n";
    for (const auto& detail : layer_details)
      report << detail << "\n";
    report << "[contacts: DBU]\n";
    for (const auto& contact : contact_details)
      report << contact << "\n";
  }
  if (!failures.empty()) {
    if (config.pg_io_core_connect.fail_on_unresolved)
      FPLOG.error(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports. See io_core_connect.rpt.");
    else
      FPLOG.warn(Loc::current(), "IO core PG incomplete: ", unresolved.size(), " ports; continuing. See io_core_connect.rpt.");
  }
}

}  // namespace ifp

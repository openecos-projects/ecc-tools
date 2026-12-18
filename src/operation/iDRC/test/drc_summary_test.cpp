// SPDX-License-Identifier: MulanPSL-2.0
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "DRCInterface.hpp"
#include "DataManager.hpp"
#include "Utility.hpp"
#include "idm.h"
#include "json.hpp"

int main()
{
  const auto directory = std::filesystem::temp_directory_path() / ("idrc-summary-" + std::to_string(getpid()));
  std::filesystem::create_directories(directory);
  idb::IdbLefService lef;
  idb::IdbDefService def(lef.get_layout());
  dmInst->set_idb_def_service(&def);
  idrc::DataManager::initInst();
  DRCDM.getConfig().temp_directory_path = directory.string() + "/";
  DRCDM.getDatabase().get_routing_layer_list().emplace_back().set_layer_name("M1");

  std::map<std::string, std::vector<ids::Violation>> violations;
  auto report = [&] {
    DRCI.outputViolationJson(violations);
    std::ifstream input(directory / "drc_summary.json");
    return nlohmann::json::parse(input).at("drc");
  };
  const auto empty = report();
  if (empty.at("number") != 0 || empty.contains("sample_violation"))
    throw std::runtime_error("Empty report has a sample");

  violations["MetalShort"] = {{"MetalShort", -10, 20, 30, 40, 0}, {"MetalShort", 100, 100, 110, 110, 0}};
  const auto drc = report();
  const nlohmann::json expected = {{"rule", "MetalShort"}, {"layer", "M1"}, {"x", 10}, {"y", 30}};
  if (drc.at("number") != 2 || drc.at("sample_violation") != expected || drc.at("distribution").at("MetalShort").at("layers").at("M1").at("number") != 2)
    throw std::runtime_error("First violation or distribution was lost");

  dmInst->set_idb_def_service(nullptr);
  idrc::DRCInterface::destroyInst();
  idrc::DataManager::destroyInst();
  idrc::Utility::destroyInst();
  std::filesystem::remove_all(directory);
}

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
/**
 * @project		ECC
 * @file		feature_parser.cpp
 * @author		Yell
 * @date		10/08/2023
 * @version		0.1
 * @description


        feature parser
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "feature_parser.h"

#include <fstream>
#include <iomanip>

#include "feature_summary.h"
#include "idm.h"
#include "utility/logger/Logger.hpp"

namespace ecc_feature {
namespace {

bool writeFeatureJson(const std::string& json_path, const json& root, const char* kind_label)
{
  if (json_path.empty()) {
    ECCLOG.warn(ecc::Loc::current(), "[json error] : Empty file path");
    return false;
  }

  std::ofstream file_stream(json_path);
  if (!file_stream.is_open()) {
    ECCLOG.warn(ecc::Loc::current(), "[json error] : Failed to open file = ", json_path);
    return false;
  }

  file_stream << std::setw(4) << root;
  file_stream.flush();
  const bool write_ok = static_cast<bool>(file_stream);
  file_stream.close();
  if (!write_ok || file_stream.fail()) {
    ECCLOG.warn(ecc::Loc::current(), "[json error] : Failed to write file = ", json_path);
    return false;
  }

  ECCLOG.info(ecc::Loc::current(), "Save ", kind_label, " json success, path = ", json_path);
  return true;
}

}  // namespace

FeatureParser::FeatureParser()
{
  _layout = dmInst->getInstance()->get_idb_layout();
  _design = dmInst->getInstance()->get_idb_design();
}

FeatureParser::FeatureParser(FeatureSummary* summary)
{
  _layout = dmInst->getInstance()->get_idb_layout();
  _design = dmInst->getInstance()->get_idb_design();
  _summary = summary;
}

FeatureParser::~FeatureParser()
{
  _layout = nullptr;
  _design = nullptr;
}

bool FeatureParser::buildSummary(std::string json_path)
{
  json root;

  root["Design Information"] = buildSummaryInfo();

  root["Design Layout"] = buildSummaryLayout();

  root["Design Statis"] = buildSummaryStatis();

  root["Instances"] = buildSummaryInstances();

  root["Macros Statis"] = buildSummaryMacrosStatis();

  root["Macros"] = buildSummaryMacros();

  root["Nets"] = buildSummaryNets();

  //   root["PDN"] = buildSummaryPdn();

  root["Layers"] = buildSummaryLayers();

  root["Pins"] = buildSummaryPins();

  return writeFeatureJson(json_path, root, "feature");
}

/**
 * if step = "", only save idb summary
 */
bool FeatureParser::buildTools(std::string json_path, std::string step, const std::optional<CTSSummary>& cts_summary)
{
  if (json_path.empty() || step.empty() || (step == "cts" && !cts_summary)) {
    return false;
  }

  using SummaryBuilder = std::function<json()>;
  auto stepToBuilder
      = std::unordered_map<std::string, SummaryBuilder>{{"placement", [this, step]() { return buildSummaryPL(step); }},
                                                        {"legalization", [this, step]() { return buildSummaryPL(step); }},
                                                        {"filler", [this, step]() { return buildSummaryPL(step); }},
                                                        {"cts", [this, &cts_summary]() { return buildSummaryCTS(*cts_summary); }},
                                                        {"optDrv", [this, step]() { return buildSummaryTO(step); }},
                                                        {"optHold", [this, step]() { return buildSummaryTO(step); }},
                                                        {"optSetup", [this, step]() { return buildSummaryTO(step); }},
                                                        {"sta", [this]() { return buildSummarySTA(); }},
                                                        {"drc", [this]() { return buildSummaryDRC(); }},
                                                        {"routing", [this]() { return buildSummaryRT(); }}};

  const auto builder_it = stepToBuilder.find(step);
  if (builder_it == stepToBuilder.end()) {
    return false;
  }

  json root;
  // These legacy builders have no algorithm measurements. Preserve the
  // step key but never expose unmeasured scalar defaults as real data.
  if (step == "placement" || step == "legalization" || step == "optDrv" || step == "optHold" || step == "optSetup") {
    root[step] = nullptr;
  } else {
    root[step] = builder_it->second();
  }

  return writeFeatureJson(json_path, root, "feature");
}

bool FeatureParser::buildRouteData(std::string json_path, RouteAnalyseData* data)
{
  if (json_path.empty() || data == nullptr) {
    return false;
  }

  json root;

  for (auto [cellmaster_name, cell_master] : data->cell_master_list) {
    json json_cellmaster;
    for (auto [term_name, term_pa] : cell_master.term_list) {
      json json_term;

      for (size_t i = 0; i < term_pa.pa_list.size(); i++) {
        json json_pa;
        json_pa["layer"] = term_pa.pa_list[i].layer;
        json_pa["x"] = term_pa.pa_list[i].x;
        json_pa["y"] = term_pa.pa_list[i].y;
        json_pa["number"] = term_pa.pa_list[i].number;

        json_term[i] = json_pa;
      }

      json_cellmaster[term_name] = json_term;
    }

    root[cellmaster_name] = json_cellmaster;
  }

  return writeFeatureJson(json_path, root, "feature");
}

bool FeatureParser::readRouteData(std::string json_path, RouteAnalyseData* data)
{
  auto json_file = std::ifstream(json_path);
  if (false == json_file.is_open()) {
    return false;
  }

  json root;
  json_file >> root;
  for (json::iterator item_cell = root.begin(); item_cell != root.end(); ++item_cell) {
    CellMasterPA master_pa;

    std::string cell_name = item_cell.key();
    auto json_cell = item_cell.value();

    for (json::iterator item_term = json_cell.begin(); item_term != json_cell.end(); ++item_term) {
      TermPA term_pa;

      std::string term_name = item_term.key();
      auto json_term = item_term.value();

      for (json::iterator item_pa = json_term.begin(); item_pa != json_term.end(); ++item_pa) {
        auto json_pa = item_pa.value();

        DbPinAccess pa;
        pa.layer = json_pa["layer"];
        pa.number = json_pa["number"];
        pa.x = json_pa["x"];
        pa.y = json_pa["y"];

        term_pa.pa_list.push_back(pa);
      }

      master_pa.term_list.insert(std::make_pair(term_name, term_pa));
    }

    master_pa.name = cell_name;

    data->cell_master_list.insert(std::make_pair(cell_name, master_pa));
  }

  return true;
}

bool FeatureParser::buildSummaryEval(std::string json_path)
{
  if (json_path.empty()) {
    return false;
  }

  json root;

  root["Wirelength"] = buildSummaryWirelength();

  root["Density"] = buildSummaryDensity();

  root["Congestion"] = buildSummaryCongestion();

  // root["Timing"] = buildSummaryTiming();

  // root["Power"] = buildSummaryPower();

  return writeFeatureJson(json_path, root, "eval");
}

bool FeatureParser::buildSummaryTimingEval(std::string json_path)
{
  if (json_path.empty()) {
    return false;
  }

  json root;

  root["clocks_timing"] = buildSummaryTiming();

  root["power_info"] = buildSummaryPower();

  return writeFeatureJson(json_path, root, "eval");
}

}  // namespace ecc_feature

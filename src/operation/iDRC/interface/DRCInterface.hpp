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

#include <any>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../../../database/interaction/RT_DRC/ids.hpp"
#include "DRCDesignSource.hpp"

#if 1  // 前向声明

namespace idb {
class IdbNet;
class IdbLayerRouting;
class IdbLayerCut;
enum class IdbLayerDirection : uint8_t;
}  // namespace idb


namespace idrc {
class RoutingLayer;
class CutLayer;
class DRCShape;
class Violation;
class PlanarRect;
enum class Direction;
enum class ViolationType;
}  // namespace idrc

#endif

namespace idrc {

#define DRCI (idrc::DRCInterface::getInst())

class DRCInterface
{
 public:
  static DRCInterface& getInst();
  static void destroyInst();

#if 1  // 外部调用DRC的API

#if 1  // iDRC
  void initDRC(std::map<std::string, std::any> config_map, bool enable_quiet = true);
  void runDRC();
  void destroyDRC();
  // Releases a partially initialized run without publishing DRC output.
  void abortDRC();
  std::vector<ids::Violation> getViolationList(const std::vector<ids::Shape>& ids_env_shape_list, const std::vector<ids::Shape>& ids_result_shape_list,
                                               const std::set<std::string>& ids_check_type_set, const std::vector<ids::Shape>& ids_check_region_list,
                                               const ids::VerificationOptions* options = nullptr, bool check_default_macro = false);
#endif

#endif

#if 1  // DRC调用外部的API

#if 1  // TopData

#if 1  // input
  // The caller supplies a database-neutral source; nullptr restores iDB.
  void setDesignSource(std::shared_ptr<DRCDesignSource> source);
  void input(std::map<std::string, std::any>& config_map);
  void wrapConfig(std::map<std::string, std::any>& config_map);
  void wrapDatabase();
  void wrapDBInfo();
  void wrapMicronDBU();
  void wrapManufactureGrid();
  void wrapDie();
  void wrapDesignRule();
  void wrapLayerList();
  void wrapTrackAxis(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer);
  void wrapRoutingDesignRule(RoutingLayer& routing_layer, idb::IdbLayerRouting* idb_layer);
  void wrapCutDesignRule(CutLayer& cut_layer, idb::IdbLayerCut* idb_layer);
  void wrapLayerInfo();
  Direction getDRCDirectionByDB(idb::IdbLayerDirection idb_direction);
#endif

#if 1  // output
  void output();
#endif

#endif

#if 1  // check
  std::vector<DRCShape> buildEnvShapeList();
  bool isSkipping(idb::IdbNet* idb_net);
  std::vector<DRCShape> buildResultShapeList();
  std::string getNetName(int32_t net_idx);
  void printSummary(std::map<std::string, std::vector<ids::Violation>>& type_violation_map);
  void outputViolationJson(std::map<std::string, std::vector<ids::Violation>>& type_violation_map);
  void outputViolationFile(std::map<std::string, std::vector<ids::Violation>>& type_violation_map);
  void outputTofeature(std::map<std::string, std::vector<ids::Violation>>& type_violation_map);
  DRCShape convertToDRCShape(const ids::Shape& ids_shape);
  std::vector<ids::Violation> convertToIDSViolationList(const std::vector<Violation>& violation_list);
#endif

#endif

 private:
  static DRCInterface* _drc_interface_instance;
  std::shared_ptr<DRCDesignSource> _design_source;
  bool _drc_initialized = false;
  DRCInterface() = default;
  DRCInterface(const DRCInterface& other) = delete;
  DRCInterface(DRCInterface&& other) = delete;
  ~DRCInterface() = default;
  DRCInterface& operator=(const DRCInterface& other) = delete;
  DRCInterface& operator=(DRCInterface&& other) = delete;
  // function
  std::vector<ids::Violation> getViolationList(const std::vector<ids::Shape>& ids_env_shape_list, const std::vector<ids::Shape>& ids_result_shape_list,
                                               const std::set<std::string>& ids_check_type_set, const std::vector<ids::Shape>& ids_check_region_list,
                                               const std::set<size_t>& obs_shape_idx_set);
  std::vector<ids::Violation> getViolationList(std::vector<DRCShape> drc_env_shape_list, std::vector<DRCShape> drc_result_shape_list,
                                               std::set<ViolationType> drc_check_type_set, std::vector<DRCShape> drc_check_region_list,
                                               const ids::VerificationOptions* options = nullptr, bool check_default_macro = false,
                                               std::shared_ptr<std::vector<DRCShape>> shared_env_shapes = {});
  std::vector<Violation> getMacroViolationList(const std::vector<DRCShape>& drc_result_shape_list, const std::vector<DRCShape>& drc_check_region_list,
                                               bool allow_parallel, int max_threads);
  bool isMacroPinOverlapped(const std::vector<PlanarRect>& pin_rect_list, const PlanarRect& rect);
};

}  // namespace idrc

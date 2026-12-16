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

#include <optional>

#include "Config.hpp"
#include "DETask.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Monitor.hpp"

namespace ids {
struct Shape;
}

namespace irt {

#define RTDE (irt::DRCEngine::getInst())

class DRCEngine
{
 public:
  static void initInst();
  static DRCEngine& getInst();
  static void destroyInst();
  // function
  void init();
  std::vector<Violation> getViolationList(DETask& de_task);
  std::vector<Violation> getViolationList(const std::vector<ids::Shape>& ids_env_shape_list, const std::vector<ids::Shape>& ids_result_shape_list,
                                          const std::set<int32_t>& need_checked_net_set, const std::set<ViolationType>& check_type_set,
                                          const std::vector<LayerRect>& check_region_list, DEProcType proc_type, DENetType net_type,
                                          const ids::VerificationOptions* options = nullptr, bool skip_single_net_violation = false,
                                          std::optional<size_t> checked_net_count = std::nullopt);
  void destroy();

 private:
  // self
  static DRCEngine* _de_instance;
  std::set<Violation, CmpViolation> _ignored_violation_set;

  DRCEngine() = default;
  DRCEngine(const DRCEngine& other) = delete;
  DRCEngine(DRCEngine&& other) = delete;
  ~DRCEngine() = default;
  DRCEngine& operator=(const DRCEngine& other) = delete;
  DRCEngine& operator=(DRCEngine&& other) = delete;
  // function
  void buildIgnoredViolationSet();
  void getViolationListByInterface(DETask& de_task);
  std::vector<Violation> filterViolationList(std::vector<Violation> violation_list, const std::set<int32_t>& need_checked_net_set,
                                             DEProcType proc_type, DENetType net_type, bool skip_single_net_violation,
                                             std::optional<size_t> checked_net_count = std::nullopt);

#if 1  // aux
  std::vector<Violation> getExpandedViolationList(DENetType net_type, Violation& violation);
  PlanarRect enlargeRect(PlanarRect& real_rect, int32_t required_size);
  std::vector<std::pair<int32_t, bool>> expandLayer(Violation& violation, std::vector<int32_t> offset_list);
#endif
};

}  // namespace irt

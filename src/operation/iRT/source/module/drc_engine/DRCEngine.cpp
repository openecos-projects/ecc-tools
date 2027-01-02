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
#include "DRCEngine.hpp"

#include "GDSPlotter.hpp"
#include "RTInterface.hpp"
#include "Utility.hpp"

namespace irt {
namespace {

bool isCutViolationType(ViolationType type)
{
  switch (type) {
    case ViolationType::kAdjacentCutSpacing:
    case ViolationType::kCutEOLSpacing:
    case ViolationType::kCutShort:
    case ViolationType::kDifferentLayerCutSpacing:
    case ViolationType::kMaxViaStack:
    case ViolationType::kMinimumCut:
    case ViolationType::kSameLayerCutSpacing:
      return true;
    default:
      return false;
  }
}

const std::set<ViolationType>& getExpandedCheckTypes(DENetType net_type, const std::set<ViolationType>& check_type_set,
                                                     bool skip_single_net_violation)
{
  if (!check_type_set.empty() || (net_type != DENetType::kRouteHybrid && net_type != DENetType::kPatchHybrid)) {
    return check_type_set;
  }

  static const std::set<ViolationType> multi_net_types = {ViolationType::kCornerFillSpacing,
                                                          ViolationType::kCutEOLSpacing,
                                                          ViolationType::kCutShort,
                                                          ViolationType::kDifferentLayerCutSpacing,
                                                          ViolationType::kEnclosureEdge,
                                                          ViolationType::kEndOfLineSpacing,
                                                          ViolationType::kMacroObsSpacing,
                                                          ViolationType::kMetalShort,
                                                          ViolationType::kParallelRunLengthSpacing,
                                                          ViolationType::kSameLayerCutSpacing};
  if (skip_single_net_violation) {
    return multi_net_types;
  }
  static const std::set<ViolationType> route_types = [] {
    auto types = multi_net_types;
    types.insert({ViolationType::kEnclosureParallel, ViolationType::kJogToJogSpacing, ViolationType::kMaxViaStack, ViolationType::kMinHole,
                  ViolationType::kMinimumArea, ViolationType::kMinStep, ViolationType::kNonsufficientMetalOverlap, ViolationType::kNotchSpacing,
                  ViolationType::kOutOfDie});
    return types;
  }();
  static const std::set<ViolationType> patch_types = [] {
    auto types = route_types;
    types.insert({ViolationType::kMaximumWidth, ViolationType::kMinimumWidth, ViolationType::kOffGridOrWrongWay});
    return types;
  }();
  return net_type == DENetType::kRouteHybrid ? route_types : patch_types;
}

}

// public

void DRCEngine::initInst()
{
  if (_de_instance == nullptr) {
    _de_instance = new DRCEngine();
  }
}

DRCEngine& DRCEngine::getInst()
{
  if (_de_instance == nullptr) {
    RTLOG.error(Loc::current(), "The instance not initialized!");
  }
  return *_de_instance;
}

void DRCEngine::destroyInst()
{
  if (_de_instance != nullptr) {
    delete _de_instance;
    _de_instance = nullptr;
  }
}

// function

void DRCEngine::init()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  RTI.initIDRC();
  buildIgnoredViolationSet();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

std::vector<Violation> DRCEngine::getViolationList(DETask& de_task)
{
  const auto& requested_check_types = de_task.get_check_type_set();
  const auto& check_types = getExpandedCheckTypes(de_task.get_net_type(), requested_check_types, de_task.get_skip_single_net_violation());
  auto violations
      = RTI.getViolationList(de_task.get_env_shape_list(), de_task.get_net_pin_shape_map(), de_task.get_net_result_map(), de_task.get_net_patch_map(),
                             check_types, de_task.get_check_region_list(), de_task.get_verification_options(), requested_check_types.empty());
  de_task.set_violation_list(filterViolationList(std::move(violations), de_task.get_need_checked_net_set(), de_task.get_proc_type(),
                                                 de_task.get_net_type(), de_task.get_skip_single_net_violation()));
  return de_task.get_violation_list();
}

std::vector<Violation> DRCEngine::getViolationList(const std::vector<ids::Shape>& ids_env_shape_list,
                                                   const std::vector<ids::Shape>& ids_result_shape_list,
                                                   const std::set<int32_t>& need_checked_net_set, const std::set<ViolationType>& check_type_set,
                                                   const std::vector<LayerRect>& check_region_list, DEProcType proc_type, DENetType net_type,
                                                   const ids::VerificationOptions* options, bool skip_single_net_violation,
                                                   std::optional<size_t> checked_net_count)
{
  const auto& check_types = getExpandedCheckTypes(net_type, check_type_set, skip_single_net_violation);
  return filterViolationList(RTI.getViolationList(ids_env_shape_list, ids_result_shape_list, check_types, check_region_list, options, check_type_set.empty()),
                             need_checked_net_set, proc_type, net_type, skip_single_net_violation, checked_net_count);
}

void DRCEngine::destroy()
{
  Monitor monitor;
  RTLOG.info(Loc::current(), "Starting...");

  RTI.destroyIDRC();

  RTLOG.info(Loc::current(), "Completed", monitor.getStatsInfo());
}

// private

DRCEngine* DRCEngine::_de_instance = nullptr;

void DRCEngine::buildIgnoredViolationSet()
{
  Die& die = RTDM.getDatabase().get_die();

  for (const Violation& violation : RTDM.getViolationList(die)) {
    RTDM.updateViolationToRTree(ChangeType::kDel, violation);
  }
  _ignored_violation_set.clear();
}

void DRCEngine::getViolationListByInterface(DETask& de_task)
{
  de_task.set_violation_list(RTI.getViolationList(de_task.get_env_shape_list(), de_task.get_net_pin_shape_map(), de_task.get_net_result_map(),
                                                  de_task.get_net_patch_map(), de_task.get_check_type_set(), de_task.get_check_region_list()));
}

std::vector<Violation> DRCEngine::filterViolationList(std::vector<Violation> violation_list, const std::set<int32_t>& need_checked_net_set,
                                                      DEProcType proc_type, DENetType net_type, bool skip_single_net_violation,
                                                      std::optional<size_t> checked_net_count)
{
  ScaleAxis& gcell_axis = RTDM.getDatabase().get_gcell_axis();

  std::vector<Violation> new_violation_list;
  for (Violation& violation : violation_list) {
    if (violation.get_violation_type() == ViolationType::kNone) {
      // 未知规则舍弃
      continue;
    }
    if (skip_single_net_violation && violation.get_violation_net_set().size() <= 1) {
      continue;
    }
    std::vector<Violation> expanded_violation_list = getExpandedViolationList(net_type, violation);
    if (expanded_violation_list.empty()) {
      // 跳过的类型舍弃
      continue;
    }
    bool exist_checked_net = false;
    {
      for (int32_t violation_net_idx : violation.get_violation_net_set()) {
        if (checked_net_count ? violation_net_idx >= 0 && static_cast<size_t>(violation_net_idx) < *checked_net_count
                              : need_checked_net_set.contains(violation_net_idx)) {
          exist_checked_net = true;
          break;
        }
      }
    }
    if (!exist_checked_net) {
      // net不包含布线net的舍弃
      continue;
    }
    if (RTUTIL.exist(_ignored_violation_set, violation)) {
      // 自带的违例舍弃
      continue;
    }
    if (!violation.get_is_routing()) {
      RTLOG.error(Loc::current(), "The violations in the cut layer!");
    }
    if (proc_type == DEProcType::kGet) {
      for (Violation& new_violation : expanded_violation_list) {
        EXTLayerRect& violation_shape = new_violation.get_violation_shape();
        violation_shape.set_grid_rect(RTUTIL.getClosedGCellGridRect(violation_shape.get_real_rect(), gcell_axis));
        new_violation_list.push_back(new_violation);
      }
    } else {
      new_violation_list.push_back(violation);
    }
  }
  return new_violation_list;
}

#if 1  // aux

std::vector<Violation> DRCEngine::getExpandedViolationList(DENetType net_type, Violation& violation)
{
  if (net_type == DENetType::kNone) {
    RTLOG.error(Loc::current(), "The net_type is none!");
  }
  PlanarRect new_real_rect = violation.get_violation_shape().get_real_rect();
  std::vector<std::pair<int32_t, bool>> layer_routing_list;
  if (net_type == DENetType::kRouteHybrid) {
    switch (violation.get_violation_type()) {
      case ViolationType::kAdjacentCutSpacing:
        break;
      case ViolationType::kCornerFillSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kCornerSpacing:
        break;
      case ViolationType::kCutEOLSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {0, +1});
        break;
      case ViolationType::kCutShort:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0, +1});
        break;
      case ViolationType::kDifferentLayerCutSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {0, +1, +2});
        break;
      case ViolationType::kEnclosure:
        break;
      case ViolationType::kEnclosureEdge:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kEnclosureParallel:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kEndOfLineSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kFloatingPatch:
        break;
      case ViolationType::kJogToJogSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kMacroObsSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list
            = expandLayer(violation, violation.get_origin_is_routing() ? std::vector<int32_t>{-1, 0, +1} : std::vector<int32_t>{0, +1});
        break;
      case ViolationType::kMaximumWidth:
        break;
      case ViolationType::kMaxViaStack:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0, +1});
        break;
      case ViolationType::kMetalShort:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kMinHole:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kMinimumArea:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kMinimumCut:
        break;
      case ViolationType::kMinimumWidth:
        break;
      case ViolationType::kMinStep:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kNonsufficientMetalOverlap:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kNotchSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kOffGridOrWrongWay:
        break;
      case ViolationType::kOutOfDie:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kParallelRunLengthSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {-1, 0, +1});
        break;
      case ViolationType::kSameLayerCutSpacing:
        new_real_rect = enlargeRect(new_real_rect, violation.get_required_size());
        layer_routing_list = expandLayer(violation, {0, +1});
        break;
      default:
        RTLOG.error(Loc::current(), "No violation type!");
        break;
    }
  } else if (net_type == DENetType::kPatchHybrid) {
    switch (violation.get_violation_type()) {
      case ViolationType::kAdjacentCutSpacing:
        break;
      case ViolationType::kCornerFillSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kCornerSpacing:
        break;
      case ViolationType::kCutEOLSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kCutShort:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kDifferentLayerCutSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kEnclosure:
        break;
      case ViolationType::kEnclosureEdge:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kEnclosureParallel:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kEndOfLineSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kFloatingPatch:
        break;
      case ViolationType::kJogToJogSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMacroObsSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMaximumWidth:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMaxViaStack:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMetalShort:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMinHole:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMinimumArea:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMinimumCut:
        break;
      case ViolationType::kMinimumWidth:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kMinStep:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kNonsufficientMetalOverlap:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kNotchSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kOffGridOrWrongWay:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kOutOfDie:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kParallelRunLengthSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      case ViolationType::kSameLayerCutSpacing:
        new_real_rect = enlargeRect(new_real_rect, 0);
        layer_routing_list = expandLayer(violation, {0});
        break;
      default:
        RTLOG.error(Loc::current(), "No violation type!");
        break;
    }
  }
  const int32_t origin_layer_idx = violation.get_origin_layer_idx();
  const bool origin_is_routing = violation.get_origin_is_routing() && !isCutViolationType(violation.get_violation_type());
  std::vector<Violation> expanded_violation_list;
  for (std::pair<int32_t, bool>& layer_routing : layer_routing_list) {
    Violation expanded_violation = violation;
    expanded_violation.get_violation_shape().set_real_rect(new_real_rect);
    expanded_violation.get_violation_shape().set_layer_idx(layer_routing.first);
    expanded_violation.set_is_routing(layer_routing.second);
    expanded_violation.set_origin_layer(origin_layer_idx, origin_is_routing);
    expanded_violation_list.push_back(expanded_violation);
  }
  return expanded_violation_list;
}

PlanarRect DRCEngine::enlargeRect(PlanarRect& real_rect, int32_t required_size)
{
  int32_t enlarged_x_size = 0;
  if (real_rect.getXSpan() < required_size) {
    enlarged_x_size = required_size - real_rect.getXSpan();
  }
  int32_t enlarged_y_size = 0;
  if (real_rect.getYSpan() < required_size) {
    enlarged_y_size = required_size - real_rect.getYSpan();
  }
  return RTUTIL.getEnlargedRect(real_rect, enlarged_x_size, enlarged_y_size, enlarged_x_size, enlarged_y_size);
}

std::vector<std::pair<int32_t, bool>> DRCEngine::expandLayer(Violation& violation, std::vector<int32_t> offset_list)
{
  std::vector<RoutingLayer>& routing_layer_list = RTDM.getDatabase().get_routing_layer_list();

  int32_t violation_layer_idx = violation.get_violation_shape().get_layer_idx();

  std::vector<std::pair<int32_t, bool>> layer_routing_list;
  for (int32_t offset : offset_list) {
    int32_t offset_layer_idx = violation_layer_idx + offset;
    if (0 <= offset_layer_idx && offset_layer_idx <= (static_cast<int32_t>(routing_layer_list.size()) - 1)) {
      layer_routing_list.emplace_back(offset_layer_idx, true);
    }
  }
  return layer_routing_list;
}

#endif

}  // namespace irt

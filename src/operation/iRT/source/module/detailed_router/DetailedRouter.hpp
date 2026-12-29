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
#include "json.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <unordered_set>

#include "ChangeType.hpp"
#include "Config.hpp"
#include "DRBoxId.hpp"
#include "DRIterParam.hpp"
#include "DRModel.hpp"
#include "DRNet.hpp"
#include "DRPatch.hpp"
#include "DRShapeIndex.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Net.hpp"
#include "RTHeader.hpp"

namespace ids {
struct VerificationOptions;
}

namespace irt {

#define RTDR (irt::DetailedRouter::getInst())

class DETask;

bool hasIdenticalPinLayerFootprint(const ViaMaster& required, const ViaMaster& candidate, int32_t pin_layer_idx);
PlanarRect getPinExemptionRect(const DRPin& pin, const AccessPoint& ap, int32_t min_width, int32_t detection_distance);
struct DRProgressGuard;

// Checkpoint format stage IDs.
enum class DRCheckpointStage : uint32_t
{
  kNone = 0,
  kIter1 = 6,
  kIter = 7,
  kPreRepair = 8,
  kFinalClean = 9,
  kResidual = 10,
  kMiddleCleanBefore = 11,
  kMiddleCleanAfter = 12
};

constexpr int drCheckpointOrder(DRCheckpointStage stage)
{
  switch (stage) {
    case DRCheckpointStage::kNone:
      return 0;
    case DRCheckpointStage::kIter1:
      return 1;
    case DRCheckpointStage::kMiddleCleanBefore:
      return 2;
    case DRCheckpointStage::kMiddleCleanAfter:
      return 3;
    case DRCheckpointStage::kIter:
      return 4;
    case DRCheckpointStage::kPreRepair:
      return 5;
    case DRCheckpointStage::kFinalClean:
      return 6;
    case DRCheckpointStage::kResidual:
      return 7;
  }
  throw std::invalid_argument("Invalid mid-DR checkpoint stage");
}

struct DRCheckpointOptions
{
  std::filesystem::path directory;
  DRCheckpointStage resume_after = DRCheckpointStage::kNone;
  DRCheckpointStage stop_after = DRCheckpointStage::kNone;
  bool save_all = false;
};

struct DRCheckpointMetadata
{
  int32_t iter = -1;
  bool initial_routing = true;
  bool clean_multi_ap_active = false;
  std::set<std::pair<int32_t, int32_t>> unlocked_conflict_pins;
  bool pre_cleaned = false;
  bool clean_verified_connectivity = false;
  bool residual_verified_connectivity = false;
  bool full_route_violations_valid = false;
};

class DetailedRouter
{
 public:
  static void initInst();
  static DetailedRouter& getInst();
  static void destroyInst();
  // function
  bool route();
  bool route(const DRCheckpointOptions& checkpoints);

 private:
  friend struct DRRefinementImpl;
  friend class DRPendingAccessGuard;
  friend struct DRBoxGraphTestAccess;

  // self
  static DetailedRouter* _dr_instance;

  DetailedRouter() = default;
  DetailedRouter(const DetailedRouter& other) = delete;
  DetailedRouter(DetailedRouter&& other) = delete;
  ~DetailedRouter() = default;
  DetailedRouter& operator=(const DetailedRouter& other) = delete;
  DetailedRouter& operator=(DetailedRouter&& other) = delete;

  // function
  DRModel initDRModel(bool resume);
  bool routeDRModel(DRModel& dr_model, const DRCheckpointOptions& checkpoints);
  nlohmann::json _replay_regions;
  void rememberReplayRegions(DRModel& model);
  void captureReplay(DRModel& model, std::string_view phase);
  bool touchesMiddleRepairScope(DRModel& model, const PlanarRect& rect, const std::set<DRBoxId, CmpDRBoxId>* scope);
  void setDRIterParam(DRModel& dr_model, int32_t iter, DRIterParam& dr_iter_param);
  void initDRBoxMap(DRModel& dr_model);
  void buildBoxSchedule(DRModel& dr_model);
  void pruneAbnormalPatch(DRModel& dr_model, const std::set<DRBoxId, CmpDRBoxId>* scope = nullptr);
  bool isAbnormalPatch(const EXTLayerRect& patch);
  static int32_t getMaxViaShapeReach();
  static void collectGCellCuts(const std::vector<ScaleGrid>& grids, int32_t first, int32_t last, std::vector<int32_t>& cuts);
  static void resolveResultViaMasters(int32_t net_idx, std::vector<DRPin>& pins, const std::vector<Segment<LayerCoord>>& input,
                                      std::vector<Segment<LayerCoord>>& output, const DRModel& model = DRModel{});
  void splitNetResultByGCell(DRModel& dr_model, const std::vector<int32_t>* edited_nets = nullptr);
  void splitNetResult(DRModel& dr_model);
  static std::optional<PlanarRect> getDRBoxIndexRect(DRModel& model, const PlanarRect& rect);
  std::set<DRBoxId, CmpDRBoxId> getDRBoxIdSet(DRModel& dr_model, PlanarRect real_rect);
  void routeDRBoxMap(DRModel& dr_model);
  bool routeNormalBoxes(DRModel& dr_model);
  void routeDRBoxList(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list);
  void routeDRBox(DRModel& dr_model, DRBox& dr_box, DRProgressGuard* repair_progress = nullptr, bool need_route_violations = true);
  void rerouteCleanDRBox(DRModel& dr_model, DRBox& dr_box, bool need_route_violations = true);
  bool retainCleanSubset(DRBox& dr_box);
  void freeDRBoxMap(DRModel& dr_model);
  void updateRouteViolation(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list);
  void buildFixedRect(DRBox& dr_box);
  void buildAccessPoint(DRBox& dr_box);
  void buildNetEnvironment(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list);
  void buildDirtyNetEnvironment(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list);
  void addNetResultToEnvironment(DRModel& dr_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                 Segment<LayerCoord>& segment);
  void addNetPatchToEnvironment(DRModel& dr_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx,
                                EXTLayerRect& patch);
  void initDRTaskList(DRModel& dr_model, DRBox& dr_box);
  void buildNetTaskList(DRModel& dr_model, DRBox& dr_box, int32_t net_idx);
  void buildRouteViolation(DRModel& dr_model, const std::vector<DRBoxId>& dr_box_id_list);
  bool needRouting(DRBox& dr_box);
  void buildDRBoxGraph(DRModel& model, DRBox& dr_box);
  struct LayerTracks
  {
    std::vector<int32_t> x_coords, y_coords, physical_cross;
  };
  std::vector<LayerTracks> buildBoxTrackAxis(DRBox& box, std::vector<DRLayerGrid>& layers, int32_t highest);
  int32_t collectLayerCoords(DRModel& model, DRBox& box, std::vector<DRLayerGrid>& layers, int32_t bottom, int32_t top);
  int32_t getActiveLayerCount(DRBox& box, int32_t highest, int32_t total, const std::vector<std::vector<DRCutSpacingTarget>>& cuts);
  void buildLayerNodeMap(DRModel& model, DRBox& dr_box);
  void buildOrientNetMap(DRBox& dr_box);
  void updateMacroRectToGraph(DRBox& dr_box);
  void ensureEnvShapeIndex(DRBox& dr_box);
  void ensureRoutedShapeIndex(DRBox& dr_box);
  void updateNetShapeIndex(DRBox& dr_box, int32_t net_idx);
  void exemptPinShape(DRModel& dr_model, DRBox& dr_box);
  std::vector<Orientation> getExemptOrientationList(DRPin& dr_pin, bool prefer_horizontal);
  bool routeDRBox(DRBox& dr_box, DRProgressGuard* repair_progress = nullptr, const std::vector<int32_t>* clean_candidates = nullptr);
  std::vector<int32_t> initTaskSchedule(DRBox& dr_box, std::vector<int32_t>& net_route_order_list);
  void updateGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, std::vector<Segment<LayerCoord>>& segment_list,
                   std::vector<EXTLayerRect>& patch_list);
  void resetDRNetResult(DRBox& dr_box, int32_t net_idx, const std::vector<DRTask*>& net_task_list);
  void routeDRNet(DRBox& dr_box, int32_t net_idx);
  void routeDRTask(DRBox& dr_box, DRTask* dr_task);
  void initSingleRouteTask(DRBox& dr_box, DRTask* dr_task);
  bool isConnectedAllEnd(DRBox& dr_box);
  bool routeSinglePath(DRBox& dr_box, std::optional<uint32_t> reverse_budget = {});
  void updatePathResult(DRBox& dr_box);
  std::vector<Segment<LayerCoord>> getRoutingSegmentListByNode(DRBox& dr_box, uint32_t node_id);
  void updateDirectionSet(DRBox& dr_box);
  void resetStartAndEnd(DRBox& dr_box);
  void updateTaskResult(DRBox& dr_box);
  std::vector<Segment<LayerCoord>> getRoutingSegmentList(DRBox& dr_box);
  void patchDRTask(DRBox& dr_box, DRTask* dr_task);
  void patchDRTask(DRBox& dr_box, bool update_graph = true);
  void initSinglePatchTask(DRBox& dr_box, DRTask* dr_task);
  void initSinglePatchTask(DRBox& dr_box, DRTask* dr_task, const std::vector<LayerRect>& check_region_list, bool scoped_repair = false,
                           const std::set<int32_t>* layers_needing_check = nullptr);
  std::vector<Violation> getMiddleRepairAreaViolations(DRBox& dr_box, int32_t net_idx, const std::vector<LayerRect>& check_region_list,
                                                       const std::set<int32_t>* layers_needing_check);
  struct PatchInput
  {
    // The box owns the full immutable list for the duration of a check.
    const std::vector<ids::Shape>* full_environment = nullptr;
    std::vector<ids::Shape> subset;
    const std::vector<ids::Shape>& environment() const { return full_environment ? *full_environment : subset; }
    std::vector<ids::Shape> results;
    size_t candidate_slot = 0;
    uint64_t env_key = 0;
  };
  PatchInput buildPatchInput(DRBox& box, const std::vector<LayerRect>& regions, bool current_net_only = false);
  std::vector<Violation> checkPatchArea(DRBox& box, const std::vector<LayerRect>& regions, const std::set<int32_t>* layers, bool current_net_only);
  bool searchViolation(DRBox& dr_box, GTLPolyInt& patch_poly);
  bool isBoxMinAreaViolation(DRBox& dr_box, const Violation& violation);
  GTLPolyInt getViolationOverlapPoly(DRBox& dr_box, Violation& violation);
  void patchSingleViolation(DRBox& dr_box, const GTLPolyInt& patch_poly);
  using PatchVerifier = std::function<std::vector<Violation>(const PatchInput&, const std::vector<LayerRect>&, const ids::VerificationOptions&)>;
  std::optional<int32_t> selectPatch(DRBox& dr_box, const GTLPolyInt& patch_poly, std::vector<DRPatch>& candidate_patch_list, const PatchVerifier& verify);
  std::vector<DRPatch> getCandidatePatchList(DRBox& dr_box, const GTLPolyInt& patch_poly);
  std::vector<DRPatch> getCompactPatchList(DRBox& dr_box, const GTLPolyInt& patch_poly, const std::vector<DRPatch>& candidate_patch_list);
  void updatePatchCost(DRBox& dr_box, DRPatch& dr_patch, const std::vector<GTLRectInt>& poly_rect_list);
  std::vector<DRPatch> selectCandidatePatchList(DRBox& dr_box, std::vector<DRPatch>& dr_patch_list);
  bool isPatchImprovement(DRBox& dr_box, const std::vector<Violation>& origin_patch_violation_list, const std::vector<Violation>& curr_patch_violation_list);
  void resetSingleViolation(DRBox& dr_box);
  void updateTaskPatch(DRBox& dr_box, bool update_graph);
  using ViolationHistoryKey = std::tuple<bool, int32_t, std::vector<int32_t>>;
  void updateRouteViolationList(DRBox& dr_box, std::vector<Violation> violation_list, std::set<ViolationHistoryKey>& prev_batch_violation_keys);
  void buildFixedDETask(DETask& de_task, const std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>>& type_layer_net_fixed_rect_map);
  void buildFixedDETask(DETask& de_task, const DRFixedGeometry& fixed_geometry);
  void buildFixedDETask(DETask& de_task, const DRFixedGeometry& fixed_geometry, const std::vector<size_t>& shape_idx_list);
  void initDRCCache(DRBox& dr_box);
  void refreshDRCCacheOwn(DRBox& dr_box);
  std::vector<Violation> getRouteViolationList(DRBox& dr_box);
  std::vector<Violation> getCachedSubsetRouteViolationList(DRBox& dr_box, const std::set<int32_t>& subset_nets, const std::vector<LayerRect>& check_region_list,
                                                           const ids::VerificationOptions* options = nullptr);
  std::vector<Violation> getBoxRouteViolationList(DRBox& dr_box);
  std::vector<Violation> getIncrementalBoxRouteViolationList(DRBox& dr_box);
  bool isBetterBoxResult(DRBox& dr_box, const DRBoxResult& candidate, const DRBoxResult& best, bool rank_by_physical_drc);
  bool updateBestResult(DRBox& dr_box, bool rank_by_physical_drc = false);
  void updateTaskSchedule(DRBox& dr_box, const std::vector<int32_t>& net_route_order_list, std::vector<int32_t>& routing_net_list);
  void selectBestResult(DRBox& dr_box);
  void freeDRBox(DRBox& dr_box);
  void updateDRModel(DRModel& dr_model);
  int32_t getRouteViolationNum(DRModel& dr_model);
  void updateNetResult(DRModel& dr_model, const std::vector<int32_t>* edited_nets = nullptr);
  void updateNetPatch(DRModel& dr_model, const std::vector<int32_t>* edited_nets = nullptr);
  void updateViolation(DRModel& dr_model);
  using RouteViolationCheck = std::function<std::vector<Violation>(DRModel&, const std::vector<PlanarRect>&)>;
  void updateViolationForRegions(DRModel& dr_model, const std::vector<PlanarRect>& modified_rects, const RouteViolationCheck& check = {});
  std::vector<Violation> getRegionRouteViolationList(DRModel& dr_model, const std::vector<PlanarRect>& regions);
  void updateViolationForDirtyBoxes(DRModel& dr_model, GridMap<bool>& dirty_box_map, size_t routed_box_num);
  DRBoxId getViolationOwnerBoxId(DRModel& dr_model, const Violation& violation);
  std::vector<Violation> getFullRouteViolationList(DRModel& dr_model);
  std::vector<Violation> getDirtyRouteViolationList(DRModel& dr_model, DRBox& dr_box);
  void updateBestResult(DRModel& dr_model);
  bool stopIteration(DRModel& dr_model);
  void selectBestResult(DRModel& dr_model, bool retain_best = false);
  static constexpr int32_t kFinalRepairViolationLimit = 100;
  void scheduleJointRepair(DRBox& box, const std::vector<int32_t>& order, std::vector<int32_t>& routing);
  std::vector<PlanarRect> getRepairBoxRectList(const std::vector<Violation>& violation_list, int32_t expand_size);
  void initRepairDRBox(DRModel& dr_model, DRBox& dr_box, const PlanarRect& grid_rect, int32_t repair_iter, int32_t box_idx);
  void splitRepairBoxResult(DRModel& dr_model, DRBox& dr_box);
  std::vector<int32_t> collectRepairWaveNets(DRModel& dr_model, std::span<DRBox> boxes);
  void splitRepairBoxResultBatch(DRModel& dr_model, std::span<DRBox> dr_box_list, const std::vector<int32_t>* candidates = nullptr);
  void buildRepairNetEnvironment(DRModel& dr_model, DRBox& dr_box);
  void buildRepairNetEnvironmentBatch(DRModel& dr_model, std::span<DRBox> dr_box_list, int32_t minimum_halo = 0, bool exact_query = false);
  void buildRepairRouteViolation(DRModel& dr_model, DRBox& dr_box);
  void updateRepairDRModel(DRModel& dr_model, DRBoxResult& box_result);
  void patchFinalMinArea(DRModel& dr_model, const std::set<DRBoxId, CmpDRBoxId>* scope = nullptr, const std::function<void(int32_t)>& before_patch = {});
  std::vector<std::vector<size_t>> buildPatchBoxWaveList(const std::vector<PlanarRect>& patch_box_rect_list);
  class RepairSnapshot
  {
   public:
    explicit RepairSnapshot(DRModel& model, RepairSnapshot* parent = nullptr, bool force_sparse = false);

    void save(int32_t net);

    void save(const std::vector<int32_t>& nets);

    void save(const DRBoxResult& box);

    const DRModelResult& before() const { return _before; }

    std::vector<int32_t> nets() const;

    std::vector<PlanarRect> dirtyRegions(std::span<DRBox> boxes) const;

    void restore();

   private:
    DRModelResult& _result;
    RepairSnapshot* _parent;
    bool _sparse;
    std::unordered_set<int32_t> _saved;
    DRModelResult _before;
  };
  static void savePatchNet(RepairSnapshot& snapshot, int32_t net);
  void patchFinalSameNetSpacing(DRModel& dr_model, const std::set<DRBoxId, CmpDRBoxId>* scope = nullptr, RepairSnapshot* snapshot = nullptr);
  void patchFinalSameNetSpacing(DRBox& dr_box, const std::vector<Violation>& violations);
  void patchFinalMinArea(DRBox& dr_box, const std::vector<Violation>& min_area_violation_list);
  void buildFinalPatchBox(DRModel& dr_model, DRBox& dr_box, const std::vector<Violation>& violation_list);
  void uploadDRModel(DRModel& dr_model);

#if 1  // update env
  void updateFixedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing);
  void updateFixedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>* segment);
  void updateRoutedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment);
  void updateRoutedRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& routed_rect, bool is_routing);
  void addRouteViolationToGraph(DRBox& dr_box, Violation& violation, bool allow_multi_net = false);
  void addRouteViolationToGraph(DRBox& dr_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list);
  void updateNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateRoutingNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateRoutingNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                                    std::span<const std::pair<int32_t, int32_t>> spacing_pair_list);
  void updatePlanarRectToGraph(DRBox& dr_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed);
  void updateCutNetShapeToGraph(DRBox& dr_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  std::array<std::pair<int32_t, int32_t>, 2> getRoutingSpacingPairList(const NetShape& net_shape);
#endif

#if 1  // get env
  double getFixedRectCost(DRBox& dr_box, int32_t net_idx, EXTLayerRect& patch);
  double getRoutedRectCost(DRBox& dr_box, int32_t net_idx, EXTLayerRect& patch);
#endif

#if 1  // exhibit
  void updateSummary(DRModel& dr_model);
  void printSummary(DRModel& dr_model, std::string_view phase);
  void printViolationBreakdown(DRModel& dr_model, std::string_view phase);
  void reportDetourStat(DRModel& dr_model, const std::string& stage);
  void outputNetCSV(DRModel& dr_model);
  void outputViolationCSV(DRModel& dr_model);
#endif

#if 1  // debug
  void debugPlotDRModel(DRModel& dr_model, std::string flag);
  void debugPlotDRBox(DRBox& dr_box, std::string flag);
#endif
};

// Keep mandatory access visible while the participating nets are ripped up.
class DRPendingAccessGuard
{
 public:
  DRPendingAccessGuard(DetailedRouter& router, DRBox& box, std::span<const int32_t> nets);
  ~DRPendingAccessGuard();
  DRPendingAccessGuard(const DRPendingAccessGuard&) = delete;
  DRPendingAccessGuard& operator=(const DRPendingAccessGuard&) = delete;

  const DRShapeIndex& shapeIndex();
  void retire(int32_t net_idx);

 private:
  DetailedRouter& _router;
  DRBox& _box;
  using ViaKey = std::pair<uint32_t, int32_t>;
  std::map<int32_t, std::map<ViaKey, Segment<LayerCoord>>> _pending;
  // The index borrows segments from _pending.
  std::optional<DRShapeIndex> _shape_index;
};

}  // namespace irt

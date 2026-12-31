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

#include <compare>
#include <optional>

#include "ChangeType.hpp"
#include "Config.hpp"
#include "CutSpacingGeometry.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Net.hpp"
#include "PABoxId.hpp"
#include "PAComParam.hpp"
#include "PAIterParam.hpp"
#include "PAModel.hpp"
#include "PANet.hpp"
#include "PANode.hpp"
#include "PAPatch.hpp"
#include "RTHeader.hpp"

namespace ids {
struct Shape;
}

namespace irt {

#define RTPA (irt::PinAccessor::getInst())

class DETask;

enum class PALandingMode
{
  kPlanarWire,
  kViaMaster
};

struct PALegalShape
{
  LayerRect shape;
  ViaMasterIdx via_master_idx;
  PALandingTier tier = PALandingTier::kEnclosureInPin;
};

class PinAccessor
{
 public:
  static void initInst();
  static PinAccessor& getInst();
  static void destroyInst();
  // function
  void access();

 private:
  // self
  static PinAccessor* _pa_instance;

  PinAccessor() = default;
  PinAccessor(const PinAccessor& other) = delete;
  PinAccessor(PinAccessor&& other) = delete;
  ~PinAccessor() = default;
  PinAccessor& operator=(const PinAccessor& other) = delete;
  PinAccessor& operator=(PinAccessor&& other) = delete;
  // Model, stage, box and task flow.
  void routePAModel(PAModel& pa_model);
  void routePABoxMap(PAModel& pa_model);
  struct PAWorkerScratch;
  void routePABoxList(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list, std::vector<PAWorkerScratch>& worker_scratch);
  void routePABox(PAModel& pa_model, PABox& pa_box, PAWorkerScratch& scratch);
  void routePABox(PABox& pa_box, PAWorkerScratch& scratch);
  bool tryDirectVerticalRoute(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch);
  bool routePATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch);
  std::vector<std::vector<AccessPoint>> getJointAccessCombinations(PABox& pa_box, const std::vector<int32_t>& cluster);
  void repairAccessConflicts(PABox& pa_box);
  bool tryFastPatchPATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch);
  void patchPATask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch);

  // Model and candidate preparation.
  PAModel initPAModel();
  std::vector<PANet> convertToPANetList(std::vector<Net>& net_list);
  void convertToPANet(Net& net, PANet& pa_net);
  void setPAComParam(PAModel& pa_model);
  void initSelectedViaMasters(PAModel& pa_model);
  void initAccessPointList(PAModel& pa_model);
  void expandDirtyBoxAccessPoints(PAModel& pa_model, const std::vector<PABoxId>& dirty_boxes);
  std::vector<AccessPoint> buildPinAccessPoints(PAModel& pa_model, int32_t net_idx, PAPin& pin, bool expand_vias);
  void updateNetAccessPointGrid(PANet& net, std::vector<PlanarCoord>& coords);
  void updatePinKeyGrid(PAPin& pin, std::vector<PlanarCoord>& owner_grids);
  struct APGeometryCache;
  std::vector<PALegalShape> getPlanarLegalShapeList(int32_t curr_net_idx, const std::vector<EXTLayerRect>& pin_shape_list, ViaMaster* via_master,
                                                    PALandingMode mode, APGeometryCache* cache = nullptr, PALandingTier tier = PALandingTier::kEnclosureInPin,
                                                    const PlanarRect* core_cell_bbox = nullptr, bool allow_cut_micro_shift = false);
  PlanarRect getAccessEnclosure(int32_t curr_layer_idx, int32_t target_layer_idx, ViaMaster* via_master, PALandingMode mode);
  std::vector<int32_t> getAccessObstacleLayerList(int32_t curr_layer_idx, ViaMaster* via_master, PALandingMode mode);
  std::vector<PlanarRect> getAccessObstacleList(int32_t curr_net_idx, int32_t curr_layer_idx, int32_t obs_layer_idx,
                                                const std::vector<EXTLayerRect>& pin_shape_list, bool enclosure_contained_in_pin,
                                                const std::vector<PlanarRect>& shrinked_rect_list, ViaMaster* via_master, PALandingMode mode,
                                                APGeometryCache* cache = nullptr);
  std::vector<AccessPoint> getAccessPointList(PAModel& pa_model, int32_t net_idx, int32_t pin_idx, const std::vector<PALegalShape>& legal_shape_list,
                                              PALandingMode mode, bool all_tracks = false);
  std::vector<int32_t> getCandidateAxisCoordList(int32_t ll, int32_t ur, int32_t manufacture_grid, const std::vector<int32_t>& track_list);
  std::vector<AccessPoint> selectViaAccessPointList(
      int32_t pin_idx, int32_t ap_per_via_master, double violation_unit,
      const std::map<std::pair<int32_t, int32_t>, std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>>& via_coord_track_num_map);
  std::vector<AccessPoint> selectPlanarAccessPointList(int32_t pin_idx, int32_t max_candidate_point_num, double violation_unit,
                                                       const std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>& coord_track_num_map);
  double getAccessPointInitCost(int32_t track_num, double violation_unit);
  int32_t getTargetLayerIdx(bool is_core, int32_t curr_layer_idx);
  void buildPinTargetCoordList(const PAPin& pa_pin, const PlanarRect& box_rect, std::vector<LayerCoord>& target_coord_list);
  void buildLayerTargetCoordList(RoutingLayer& source_layer, int32_t target_layer_idx, const std::vector<PlanarRect>& region_list,
                                 std::vector<LayerCoord>& target_coord_list);
  std::vector<ViaMaster*> getSelectedViaMasterList(PAModel& pa_model, int32_t routing_layer_idx);
  PlanarRect getViaEnclosure(ViaMaster& via_master, int32_t routing_layer_idx);
  void buildAccessPointGrid(PAModel& pa_model);

  // Iteration setup and stage environment.
  void setPAIterParam(PAModel& pa_model, int32_t iter, PAIterParam& pa_iter_param);
  void initPABoxMap(PAModel& pa_model);
  void buildPinOwner(PAModel& pa_model);
  PABoxId getPABoxId(PAModel& pa_model, const PlanarCoord& coord);
  std::optional<PlanarRect> getPABoxIndexRect(PAModel& pa_model, const PlanarRect& real_rect);
  void buildBoxSchedule(PAModel& pa_model);
  void splitPAResult(PAModel& pa_model);
  void freePABoxMap(PAModel& pa_model);
  void buildPAEnvironment(PAModel& pa_model, const std::vector<PABoxId>& destination_box_ids, const std::vector<PABoxId>& excluded_owner_box_ids);
  std::optional<PlanarRect> projectPAEnvironment(PAModel& pa_model, PABox& owner_box, std::vector<NetShape>& shapes);
  void updatePAEnvironmentIndex(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);
  void initCutLayerInteractions();
  void initActiveLayers(PABox& pa_box);
  void markSegmentLayers(const Segment<LayerCoord>& segment, std::vector<bool>& cut_mask, std::vector<bool>& routing_mask, std::vector<NetShape>& shapes);
  void buildFixedRect(PABox& pa_box, PAWorkerScratch& scratch);
  void buildAccessPoint(PAModel& pa_model, PABox& pa_box);
  void initPATaskList(PAModel& pa_model, PABox& pa_box);
  void initPATaskResult(PABox& pa_box);
  void buildRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);
  void updateRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);

  // Box graph and task routing.
  bool needRouting(PABox& pa_box);
  void buildBoxTrackAxis(PABox& pa_box);
  void buildLayerNodeMap(PABox& pa_box, PAWorkerScratch& scratch);
  void buildPANodeNeighbor(PABox& pa_box);
  void buildBoxEnvironment(PABox& pa_box);
  void exemptPinShape(PAModel& pa_model, PABox& pa_box);
  std::vector<Orientation> getExemptOrientationList(PAPin& pa_pin, bool prefer_horizontal);
  std::vector<int32_t> initTaskSchedule(PABox& pa_box);
  void removeTaskResult(PABox& pa_box, PATask* pa_task);
  void initSingleRouteTask(PABox& pa_box, PATask* pa_task);
  [[nodiscard]] bool routeSinglePath(PABox& pa_box, PAWorkerScratch& scratch);
  void expandSearching(PABox& pa_box, PAWorkerScratch& scratch);
  std::vector<Segment<LayerCoord>> getRoutingSegmentListByNode(PANode* node);
  void updateSegmentViaMaster(Segment<LayerCoord>& segment);
  void selectAccessPoint(PABox& pa_box);
  void updateTaskResult(PABox& pa_box, PAWorkerScratch& scratch, std::vector<Segment<LayerCoord>> next_segments);
  std::vector<Segment<LayerCoord>> getRoutingSegmentList(PABox& pa_box);
  void pushToOpenList(PABox& pa_box, PANode* curr_node);
  double getKnownCost(PABox& pa_box, PANode* start_node, PANode* end_node, Orientation orientation);
  double getNodeCost(PABox& pa_box, PANode* curr_node, Orientation orientation);
  double getKnownWireCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getKnownViaCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getKnownSelfCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  struct ViaConflictCost
  {
    int32_t conflicts = 0;
    int64_t overlap_area = 0;

    bool isZero() const { return conflicts == 0 && overlap_area == 0; }
    ViaConflictCost& operator+=(const ViaConflictCost& rhs)
    {
      conflicts += rhs.conflicts;
      overlap_area += rhs.overlap_area;
      return *this;
    }
    auto operator<=>(const ViaConflictCost&) const = default;
  };
  struct ViaCostScratch
  {
    std::vector<NetShape> candidate;
    std::vector<NetShape> result;
    std::vector<size_t> fixed_hits;
  };
  ViaMasterIdx getSelectedViaMasterIdx(PABox& pa_box, AccessPoint& access_point, const LayerCoord& via_coord, ViaCostScratch& scratch);
  ViaConflictCost getViaMasterCost(PABox& pa_box, int32_t net_idx, const Segment<LayerCoord>& via_segment, ViaCostScratch& scratch);
  ViaConflictCost getViaShapeCost(const std::vector<NetShape>& query_shape_list, bool is_routing, int32_t layer_idx, const PlanarRect& rect);
  double getEstimateCostToEnd(PABox& pa_box, PANode* curr_node);
  double getEstimateCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getEstimateWireCost(PABox& pa_box, PANode* start_node, PANode* end_node);

  // Patch generation, selection and publication.
  void initSinglePatchTask(PABox& pa_box, PATask* pa_task, PAWorkerScratch& scratch);
  bool searchViolation(PABox& pa_box, GTLPolyInt& patch_poly);
  bool isBoxMinAreaViolation(PABox& pa_box, const Violation& violation);
  GTLPolyInt getViolationOverlapPoly(PABox& pa_box, Violation& violation);
  void patchSingleViolation(PABox& pa_box, const GTLPolyInt& patch_poly, PAWorkerScratch& scratch);
  std::optional<size_t> selectPatch(PABox& pa_box, const GTLPolyInt& patch_poly, std::vector<PAPatch>& candidate_patch_list, PAWorkerScratch& scratch);
  std::vector<PAPatch> getCandidatePatchList(PABox& pa_box, const GTLPolyInt& patch_poly);
  std::vector<PAPatch> getCandidatePatchList(PABox& pa_box, int32_t violation_layer_idx, int64_t poly_area, const std::vector<GTLRectInt>& h_gtl_rect_list,
                                             const std::vector<GTLRectInt>& v_gtl_rect_list);
  std::vector<PAPatch> getCompactPatchList(PABox& pa_box, const GTLPolyInt& patch_poly, const std::vector<PAPatch>& candidate_patch_list);
  void updatePatchCost(PABox& pa_box, PAPatch& pa_patch, const std::vector<GTLRectInt>& poly_rect_list);
  std::vector<PAPatch> selectCandidatePatchList(PABox& pa_box, int32_t layer_idx, std::vector<PAPatch>& pa_patch_list);
  struct PatchViolationCounts
  {
    static constexpr size_t kRuleCount = static_cast<size_t>(ViolationType::kCount);
    int32_t min_area = 0;
    std::array<int32_t, kRuleCount> environment{};
    std::array<int32_t, kRuleCount> inter_net{};
  };
  PatchViolationCounts countPatchViolations(PABox& pa_box, const std::vector<Violation>& violations);
  bool isPatchImprovement(const PatchViolationCounts& baseline, const PatchViolationCounts& candidate);
  void updateTaskPatch(PABox& pa_box, PAWorkerScratch& scratch);

  // Results, convergence and publication.
  void updateRouteViolationList(PABox& pa_box, PAWorkerScratch& scratch, bool add_history = true);
  std::vector<Violation> getRouteViolationList(PABox& pa_box, PAWorkerScratch& scratch);
  int32_t getViolationScore(const std::vector<Violation>& violation_list);
  bool isAPViaSegment(const Segment<LayerCoord>& segment, const LayerCoord& access_coord);
  void updateAccessPoint(PABox& pa_box, const std::vector<int32_t>& task_ids);
  void updateBestResult(PABox& pa_box, bool require_improvement = false);
  void updateTaskSchedule(PABox& pa_box, std::vector<int32_t>& routing_task_list, int32_t routing_rounds);
  void selectBestResult(PABox& pa_box);
  void uploadPABoxResult(PAModel& pa_model, PABox& pa_box);
  void freePABox(PABox& pa_box);
  void updatePAModel(PAModel& pa_model);
  void updateViolation(PAModel& pa_model);
  std::vector<Violation> getFullRouteViolationList(PAModel& pa_model);
  std::vector<Violation> getDirtyRouteViolationList(PAModel& pa_model, PABox& pa_box);
  void updateBestResult(PAModel& pa_model);
  bool stopIteration(PAModel& pa_model, std::vector<PAIterParam>& pa_iter_param_list);
  void selectBestResult(PAModel& pa_model);
  using MacroObsRTree = bgi::rtree<std::pair<BGRectInt, std::pair<const MacroObsLayer*, int32_t>>, bgi::quadratic<16>>;
  std::vector<MacroObsRTree> buildMacroObsRTreeList();
  std::vector<MacroObsRTree> _macro_obs_trees;
  std::vector<AccessPoint> getViaLegalOnTrackAccessPoints(PAModel& pa_model, int32_t net_idx, const PAPin& pa_pin, const AccessPoint& primary_ap,
                                                          const BoundingBox& bounding_box);
  void tagConflictRisk(PAModel& pa_model);
  void uploadAccessPoint(PAModel& pa_model);
  std::vector<AccessPoint> getWireLegalOnTrackAccessPoints(int32_t net_idx, const PAPin& pa_pin, const AccessPoint& primary_ap, const BoundingBox& bounding_box,
                                                           int32_t primary_lb_x, int32_t primary_lb_y, const PlanarRect& die_valid_rect);
  void uploadAccessResult(PAModel& pa_model);
  void uploadAccessPatch(PAModel& pa_model);
  void uploadViolation(PAModel& pa_model);

  // DRC input and checks.
  void initRoutingLayerCosts();
  void initCutLayerSpacingTable();
  void initPABoxDRCCache(PABox& pa_box, PAWorkerScratch& scratch);
  bool overlapCheckRegion(int32_t layer_idx, const PlanarRect& real_rect, const std::vector<LayerRect>& check_region_list);
  bool shapeOverlapsCheckRegion(bool is_routing, int32_t layer_idx, const PlanarRect& rect, const std::vector<LayerRect>& regions);
  std::vector<Violation> getRouteViolationList(DETask& route_task, DETask& ap_via_task);
  void prepareTaskDRCShapes(PABox& pa_box, PATask& task, PAWorkerScratch& scratch);
  void flattenPAResults(PABox& pa_box, PAWorkerScratch& scratch, std::vector<ids::Shape>& output, const std::vector<LayerRect>& regions, PATask* patch_task,
                        const std::vector<EXTLayerRect>& live_patches, size_t* candidate_slot);
  void flattenFixedToIDS(const PAFixedGeometry& fixed_geometry, const std::vector<LayerRect>& regions, bool include_cut, std::vector<ids::Shape>& output,
                         std::vector<std::pair<int32_t, size_t>>& pin_order);
  void preparePatchDRCInputs(PABox& pa_box, PAWorkerScratch& scratch, bool include_cut, const std::vector<LayerRect>& regions,
                             size_t* candidate_slot = nullptr);

  struct RoutingLayerCosts
  {
    int32_t half_wire_width = 0;
    int32_t target_wire_length = 0;
    std::pair<int32_t, int32_t> eol_spacing;
  };
  std::vector<RoutingLayerCosts> _routing_layer_costs;

  struct PACutLayerInteraction
  {
    std::vector<std::pair<int32_t, int32_t>> via_routing_pairs;
    std::vector<int32_t> adjacent_routing_layers;
    bool has_diff_spacing_below = false;
    bool has_enclosure_edge = false;
    bool has_enclosure_parallel = false;
    bool has_cut_eol_context = false;
    bool has_fixed_pin = false;
  };

  struct CutLayerTargetSpacing
  {
    struct ViaTarget
    {
      int32_t below;
      int32_t above;
      std::vector<PlanarRect> cuts;
    };
    int32_t cut_layer_idx;
    CutSpacingRules rules;
    std::vector<ViaTarget> vias;
  };
  std::vector<std::vector<CutLayerTargetSpacing>> _cut_layer_spacing_table;
  std::vector<PACutLayerInteraction> _cut_layer_interactions;
  std::vector<std::vector<int32_t>> _routing_adjacent_cuts;
  PALayerWindow _max_via_stack_cut_range;
  std::map<int32_t, std::vector<ViaMaster*>> _selected_via_master_list_map;

  // Environment projection.
  void updateRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& rect, bool is_routing, bool is_fixed);
  void updateRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment, bool is_fixed);
  void addRouteViolationToGraph(PABox& pa_box, Violation& violation);
  void addRouteViolationToGraph(PABox& pa_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list);
  void updateNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateRoutingNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                                    std::optional<int32_t> keepout_spacing = std::nullopt);
  template <bool IsVia>
  void updateRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed);
  void updateCutNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateNodeNetToGraph(PABox& pa_box, PANode& pa_node, ChangeType change_type, int32_t net_idx, Orientation orientation, bool is_fixed);
  void updateNetShapeToShadow(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed,
                              std::optional<int32_t> keepout_spacing = std::nullopt);
  std::array<std::pair<int32_t, int32_t>, 2> getRoutingSpacingPairList(const NetShape& net_shape);

  // Summary and output.
  void updateSummary(PAModel& pa_model);
  void printSummary(PAModel& pa_model);
  void outputNetCSV(PAModel& pa_model);
  void outputViolationCSV(PAModel& pa_model);

  // Debugging.
  void debugPlotPAModel(PAModel& pa_model, std::string flag);
  void debugPlotPABox(PABox& pa_box, std::string flag);
};

}  // namespace irt

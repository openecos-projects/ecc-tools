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

#include "ChangeType.hpp"
#include "Config.hpp"
#include "DataManager.hpp"
#include "Database.hpp"
#include "Net.hpp"
#include "PABoxId.hpp"
#include "PAIterParam.hpp"
#include "PAModel.hpp"
#include "PANet.hpp"
#include "PANode.hpp"
#include "PAPatch.hpp"
#include "RTHeader.hpp"

namespace irt {

#define RTPA (irt::PinAccessor::getInst())

class DETask;

struct PALegalShape
{
  LayerRect shape;
  ViaMasterIdx via_master_idx;
};

struct PACandidateAccessPoint
{
  LayerCoord coord;
  int32_t track_num = 0;
};

struct CmpPACandidateAccessPoint
{
  bool operator()(const PACandidateAccessPoint& a, const PACandidateAccessPoint& b) const
  {
    return a.track_num != b.track_num ? a.track_num > b.track_num : CmpLayerCoordByXASC()(a.coord, b.coord);
  }
};

enum class PAPatchSelectionType
{
  kNone,
  kImproved
};

struct PAPatchSelection
{
  PAPatchSelectionType type = PAPatchSelectionType::kNone;
  int32_t candidate_idx = -1;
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
  void routePABoxList(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);
  void routePABox(PAModel& pa_model, PABox& pa_box);
  void routePABox(PABox& pa_box);
  void routePATask(PABox& pa_box, PATask* pa_task);
  void patchPATask(PABox& pa_box, PATask* pa_task);

  // Model and candidate preparation.
  using ViaMastersByLayer = std::map<int32_t, std::vector<ViaMaster*>>;

  enum class CandidateMode
  {
    kFrontViaMaster,
    kWithOtherViaMasters
  };

  PAModel initPAModel();
  void convertToPANet(Net& net, PANet& pa_net);
  void prepareAccessPoints(PAModel& pa_model, CandidateMode mode);
  void initAccessPointList(PAModel& pa_model, CandidateMode mode);
  std::vector<PALegalShape> getLegalShapeList(int32_t net_idx, const PAPin& pa_pin, const ViaMastersByLayer& via_masters);
  std::vector<PALegalShape> getPlanarLegalShapeList(int32_t curr_net_idx, const std::vector<EXTLayerRect>& pin_shape_list, ViaMaster* candidate_via);
  std::array<int32_t, 2> getAccessLayerPair(int32_t pin_layer_idx, const ViaMaster* candidate_via);
  const ViaMaster* getFrontViaMaster(const std::array<int32_t, 2>& access_layers);
  LayerRect getAccessEnclosure(const ViaMaster* access_via, int32_t layer_idx);
  std::vector<PlanarRect> getAccessObstacleList(int32_t curr_net_idx, int32_t pin_layer_idx, const LayerRect& obstacle_enclosure,
                                                const std::vector<PlanarRect>& shrinked_rect_list);
  std::vector<AccessPoint> getAccessPointList(const PAComParam& pa_com_param, int32_t pin_idx, const std::vector<PALegalShape>& legal_shape_list);
  std::vector<int32_t> getCandidateAxisCoordList(int32_t ll, int32_t ur, int32_t manufacture_grid, const std::vector<int32_t>& track_list);
  std::vector<PACandidateAccessPoint> getRankedAccessPointList(const std::map<LayerCoord, int32_t, CmpLayerCoordByXASC>& coord_track_num_map);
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
  void uniformSampleCoordList(std::vector<LayerCoord>& layer_coord_list, int32_t max_candidate_point_num);
  void buildAccessPointRTree(PAModel& pa_model);

  // Iteration setup and stage environment.
  void setPAIterParam(PAModel& pa_model, int32_t iter, PAIterParam& pa_iter_param);
  void initPABoxMap(PAModel& pa_model);
  void buildPinOwner(PAModel& pa_model);
  PABoxId getPABoxId(PAModel& pa_model, const PlanarCoord& coord);
  std::set<PABoxId, CmpPABoxId> getPABoxIdSet(PAModel& pa_model, PlanarRect real_rect);
  std::optional<PlanarRect> getPABoxIndexRect(PAModel& pa_model, const PlanarRect& real_rect);
  void buildBoxSchedule(PAModel& pa_model);
  void splitPAResult(PAModel& pa_model);
  void freePABoxMap(PAModel& pa_model);
  void buildPAEnvironment(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list, bool include_active_box);
  void addPAResultToEnvironment(PAModel& pa_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx, int32_t pin_idx,
                                Segment<LayerCoord>& segment);
  void addPAPatchToEnvironment(PAModel& pa_model, GridMap<bool>& active_box_map, GridMap<omp_lock_t>& environment_lock_map, int32_t net_idx, int32_t pin_idx,
                               EXTLayerRect& patch);
  std::optional<PlanarRect> getPAEnvironmentIndexRect(PAModel& pa_model, PABox& owner_box);
  void buildPAEnvironmentIndex(PAModel& pa_model);
  void updatePAEnvironmentIndex(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);
  void buildFixedRect(PABox& pa_box);
  void buildAccessPoint(PAModel& pa_model, PABox& pa_box);
  void initPATaskList(PAModel& pa_model, PABox& pa_box);
  void initPATaskResult(PABox& pa_box);
  void buildRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);
  void updateRouteViolation(PAModel& pa_model, const std::vector<PABoxId>& pa_box_id_list);

  // Box graph and task routing.
  bool needRouting(PABox& pa_box);
  void buildBoxTrackAxis(PABox& pa_box);
  void buildLayerNodeMap(PABox& pa_box);
  void buildLayerShadowMap(PABox& pa_box);
  void buildPANodeNeighbor(PABox& pa_box);
  void buildBoxEnvironment(PABox& pa_box);
  void exemptPinShape(PAModel& pa_model, PABox& pa_box);
  std::vector<Orientation> getExemptOrientationList(PAPin& pa_pin, bool prefer_horizontal);
  std::vector<int32_t> initTaskSchedule(PABox& pa_box);
  void removeTaskResult(PABox& pa_box, PATask* pa_task);
  void initSingleRouteTask(PABox& pa_box, PATask* pa_task);
  [[nodiscard]] bool routeSinglePath(PABox& pa_box);
  void initPathHead(PABox& pa_box);
  bool reachEnd(PABox& pa_box);
  void expandSearching(PABox& pa_box);
  void resetPathHead(PABox& pa_box);
  std::vector<Segment<LayerCoord>> getRoutingSegmentListByNode(PANode* node);
  void updateSegmentViaMaster(Segment<LayerCoord>& segment);
  void selectAccessPoint(PABox& pa_box);
  void updateTaskResult(PABox& pa_box);
  std::vector<Segment<LayerCoord>> getRoutingSegmentList(PABox& pa_box);
  void pushToOpenList(PABox& pa_box, PANode* curr_node);
  PANode* popFromOpenList(PABox& pa_box);
  double getKnownCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getNodeCost(PABox& pa_box, PANode* curr_node, Orientation orientation);
  double getKnownWireCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getKnownViaCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getKnownSelfCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  ViaMasterIdx getSelectedViaMasterIdx(PABox& pa_box, AccessPoint& access_point, const LayerCoord& via_coord);
  double getViaMasterCost(PABox& pa_box, int32_t net_idx, const Segment<LayerCoord>& via_segment);
  double getViaShapeCost(std::vector<NetShape>& query_shape_list, bool is_routing, int32_t layer_idx, const PlanarRect& rect);
  double getViaResultCost(std::vector<NetShape>& query_shape_list, int32_t net_idx, Segment<LayerCoord>& segment);
  double getEstimateCostToEnd(PABox& pa_box, PANode* curr_node);
  double getEstimateCost(PABox& pa_box, PANode* start_node, PANode* end_node);
  double getEstimateWireCost(PABox& pa_box, PANode* start_node, PANode* end_node);

  // Patch generation, selection and publication.
  void initSinglePatchTask(PABox& pa_box, PATask* pa_task);
  bool searchViolation(PABox& pa_box, GTLPolyInt& patch_poly);
  bool isBoxMinAreaViolation(PABox& pa_box, const Violation& violation);
  GTLPolyInt getViolationOverlapPoly(PABox& pa_box, Violation& violation);
  void patchSingleViolation(PABox& pa_box, const GTLPolyInt& patch_poly);
  PAPatchSelection selectPatch(PABox& pa_box, const GTLPolyInt& patch_poly, std::vector<PAPatch>& candidate_patch_list);
  std::vector<PAPatch> getCandidatePatchList(PABox& pa_box, const GTLPolyInt& patch_poly);
  std::vector<PAPatch> getCompactPatchList(PABox& pa_box, const GTLPolyInt& patch_poly, const std::vector<PAPatch>& candidate_patch_list);
  void updatePatchCost(PABox& pa_box, PAPatch& pa_patch, const std::vector<GTLRectInt>& poly_rect_list);
  std::vector<PAPatch> selectCandidatePatchList(PABox& pa_box, std::vector<PAPatch>& pa_patch_list);
  bool isPatchImprovement(PABox& pa_box, const std::vector<Violation>& origin_patch_violation_list, const std::vector<Violation>& curr_patch_violation_list);
  void resetSingleViolation(PABox& pa_box);
  void updateTaskPatch(PABox& pa_box);

  // Results, convergence and publication.
  void updateRouteViolationList(PABox& pa_box);
  std::vector<Violation> getRouteViolationList(PABox& pa_box);
  int32_t getViolationWeight(ViolationType violation_type);
  int32_t getViolationScore(const std::vector<Violation>& violation_list);
  LayerCoord getAccessCoord(PATask* pa_task);
  bool isAPViaSegment(const Segment<LayerCoord>& segment, const LayerCoord& access_coord);
  void updateAccessPoint(PABox& pa_box);
  void updateBestResult(PABox& pa_box);
  void updateTaskSchedule(PABox& pa_box, std::vector<int32_t>& routing_task_list, int32_t routing_rounds);
  void selectBestResult(PABox& pa_box);
  void uploadPABoxResult(PABox& pa_box);
  void freePABox(PABox& pa_box);
  void updatePAModel(PAModel& pa_model);
  int32_t getRouteViolationNum(PAModel& pa_model);
  void updateViolation(PAModel& pa_model);
  std::vector<Violation> getFullRouteViolationList(PAModel& pa_model);
  std::vector<Violation> getDirtyRouteViolationList(PAModel& pa_model, PABox& pa_box);
  void updateBestResult(PAModel& pa_model);
  bool stopIteration(PAModel& pa_model, std::vector<PAIterParam>& pa_iter_param_list);
  void selectBestResult(PAModel& pa_model);
  using MacroObsRTree = bgi::rtree<std::pair<BGRectInt, std::pair<const MacroObsLayer*, int32_t>>, bgi::quadratic<16>>;
  std::vector<MacroObsRTree> buildMacroObsRTreeList();
  void uploadAccessPoint(PAModel& pa_model);
  std::vector<AccessPoint> getWireLegalOnTrackAccessPoints(int32_t net_idx, const PAPin& pa_pin, const AccessPoint& primary_ap,
                                                           const BoundingBox& bounding_box, int32_t primary_lb_x, int32_t primary_lb_y,
                                                          const PlanarRect& die_valid_rect,
                                                          const std::vector<MacroObsRTree>& macro_obs_rtree_list);
  void uploadAccessResult(PAModel& pa_model);
  void uploadAccessPatch(PAModel& pa_model);
  void uploadViolation(PAModel& pa_model);

  // DRC input and checks.
  std::vector<Violation> getPatchViolationList(PABox& pa_box, const std::set<ViolationType>& check_type_set, const std::vector<LayerRect>& check_region_list);
  bool overlapCheckRegion(int32_t layer_idx, const PlanarRect& real_rect, const std::vector<LayerRect>& check_region_list);
  void addFixedRectToDETask(DETask& de_task, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing);
  void buildFixedDETask(DETask& de_task, const std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>>& fixed_rect_map);
  void buildFixedDETask(DETask& de_task, const PAFixedGeometry& fixed_geometry);
  void addResultToDETask(DETask& de_task, int32_t net_idx, Segment<LayerCoord>* segment);
  void addPatchToDETask(DETask& de_task, int32_t net_idx, EXTLayerRect* patch);
  void buildCheckedNetSet(DETask& de_task);
  std::vector<Violation> getRouteViolationList(DETask& route_task, DETask& ap_via_task);
  DETask buildPatchDETask(PABox& pa_box, const std::set<ViolationType>& check_type_set, const std::vector<LayerRect>& check_region_list);

  // Environment projection.
  void updateFixedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect* fixed_rect, bool is_routing);
  void updateFixedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>* segment);
  void updateRoutedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, Segment<LayerCoord>& segment);
  void updateRoutedRectToEnvironment(PABox& pa_box, ChangeType change_type, int32_t net_idx, EXTLayerRect& routed_rect, bool is_routing);
  void addRouteViolationToGraph(PABox& pa_box, Violation& violation);
  void addRouteViolationToGraph(PABox& pa_box, LayerRect& searched_rect, std::vector<Segment<LayerCoord>>& overlap_segment_list);
  void updateNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateRoutingNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updatePlanarRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed);
  void updateViaRectToGraph(PABox& pa_box, ChangeType change_type, int32_t net_idx, int32_t layer_idx, const PlanarRect& rect, bool is_fixed);
  void updateCutNetShapeToGraph(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  void updateNodeNetToGraph(PANode& pa_node, ChangeType change_type, int32_t net_idx, Orientation orientation, bool is_fixed);
  void updateNetShapeToShadow(PABox& pa_box, ChangeType change_type, NetShape& net_shape, bool is_fixed);
  std::vector<PlanarRect> getRoutingShadowShapeList(const NetShape& net_shape);
  std::array<std::pair<int32_t, int32_t>, 2> getRoutingSpacingPairList(const NetShape& net_shape);

  // Environment costs.
  double getFixedRectCost(PABox& pa_box, int32_t net_idx, EXTLayerRect& patch);
  double getRoutedRectCost(PABox& pa_box, int32_t net_idx, EXTLayerRect& patch);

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

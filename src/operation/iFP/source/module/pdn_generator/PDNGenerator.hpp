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

#include <unordered_map>

#include "FPHeader.hpp"
#include "IOPin.hpp"
#include "Instance.hpp"
#include "InstancePinShape.hpp"
#include "PGModel.hpp"
#include "PGNet.hpp"
#include "PGSegment.hpp"
#include "PlanarCoord.hpp"
#include "PlanarRect.hpp"
#include "RoutingLayer.hpp"

namespace ifp {

#define FPPG (ifp::PDNGenerator::getInst())

struct PGAlignmentIndex;
struct PGConnectivity;
struct PGRepairGroup;
class PGGeometryIndex;
class PGCutGeometryIndex;

class PDNGenerator
{
 public:
  static void initInst();
  static PDNGenerator& getInst();
  static void destroyInst();
  // function
  void generate();
  void outputPowerLocation(PGModel& pg_model);

 private:
  // self
  static PDNGenerator* _pg_instance;

  PDNGenerator() = default;
  PDNGenerator(const PDNGenerator& other) = delete;
  PDNGenerator(PDNGenerator&& other) = delete;
  ~PDNGenerator() = default;
  PDNGenerator& operator=(const PDNGenerator& other) = delete;
  PDNGenerator& operator=(PDNGenerator&& other) = delete;
  // function

  void generatePDN(PGModel& pg_model);
  void trimStripeEnds(bool preserve_io_core_ends = true, const std::string& report_name = "stripe_trim.rpt");
  void trimDanglingFollowPins();
  void pruneRedundantStripes(const PGModel& pg_model);

  void buildPGNet(PGModel& pg_model);
  void classifyDedicatedPGNets(PGModel& pg_model);
  void resolveIOCoreConnectDefaults(PGModel& pg_model);
  PGNet& getPGNet(std::string net_name);

  void buildRail(PGModel& pg_model);
  void resolveAndValidateRingPlans(PGModel& pg_model);
  void materializeRingBars(PGModel& pg_model);
  void extendMeshToRings(PGModel& pg_model);
  void buildMandatoryRingConnections(PGModel& pg_model);
  void connectRingMeshCrossings(PGModel& pg_model);
  void validateRingGeometryAndClosure(PGModel& pg_model);
  void mergeRailSegmentList();
  void mergeIoWireSegmentList();
  void mergeOverlappingViaStacks();
  RoutingLayer* findRoutingLayer(std::string layer_name);
  void addLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x, int32_t start_y, int32_t end_x,
                      int32_t end_y, bool mark_macro_cut_candidates = false, int32_t spec_idx = -1);
  void addUnblockedLineSegment(std::string net_name, std::string layer_name, PGSegmentType segment_type, int32_t width, int32_t start_x, int32_t start_y,
                               int32_t end_x, int32_t end_y, bool macro_cut_candidate = false, int32_t spec_idx = -1, bool core_low_end = false,
                               bool core_high_end = false);
  std::vector<std::pair<int32_t, int32_t>> getMacroBlockageIntervalList(std::string layer_name, int32_t width, int32_t start_x, int32_t start_y, int32_t end_x,
                                                                        int32_t end_y, bool allow_perimeter_channel = true);
  PlanarRect getMacroPGBlockageRect(Instance& instance, int32_t layer_spacing = 0, bool allow_perimeter_channel = true,
                                    const std::string& layer_name = "");
  int32_t getMacroTopLayerOrder(Instance& instance);

  void buildStripe(PGModel& pg_model);
  void reserveRailChannels(size_t first_stripe);
  void addUncoveredEdgeStripes(PGModel& pg_model);
  void alignStripeSegmentList();
  void alignStripeSegment(PGSegment& stripe_segment, const PGAlignmentIndex& rails);
  int32_t getClosestRailEdgeCoord(const PGSegment& stripe, const PlanarRect& blockage, bool high_side, const PGAlignmentIndex& rails);
  int32_t getClosestCrossStripeEdgeCoord(const PGSegment& stripe, const PlanarRect& blockage, int32_t rail_coord, bool high_side,
                                         const PGAlignmentIndex& alignment);
  void extendStripeToRail(PGSegment& stripe_segment, const PGAlignmentIndex& rails);
  PlanarRect getOverlapRect(PlanarRect first_rect, PlanarRect second_rect);
  void initPowerLayerPair(PGModel& pg_model);
  void buildLayerConnect(PGModel& pg_model);
  bool addViaSegment(PGModel& pg_model, std::string net_name, std::string bottom_layer_name, std::string top_layer_name, std::string cut_layer_name, int32_t x,
                     int32_t y, int32_t width, int32_t height, bool is_followpin_via = false, const PGGeometryIndex* geometry = nullptr,
                     bool technology_rules = false, const PGCutGeometryIndex* cut_geometry = nullptr, int32_t ignore_group_a = -1, int32_t ignore_group_b = -1);
  bool viaClearsGeometry(PGSegment& via, const PGGeometryIndex& geometry, int32_t net, bool technology_rules,
                         const PGCutGeometryIndex* cut_geometry = nullptr, int32_t ignore_group_a = -1, int32_t ignore_group_b = -1);

  void buildIOCoreConnect(PGModel& pg_model);
  void buildMacroConnect(PGModel& pg_model);
  void buildDedicatedPGConnect(PGModel& pg_model);

  void repairPGConnectivity(PGModel& pg_model);
  void repairDisconnectedSupplyStripes(PGModel& pg_model);
  bool hasOrthogonalStripePair(const PGModel& pg_model, std::string& supply_layer_name, std::string& bridge_layer_name);
  std::string getRepairStripeLayerName();
  std::string getRepairTopLayerName(const std::string& repair_layer_name);
  bool isLayerPairConfigured(const std::string& first_layer_name, const std::string& second_layer_name) const;
  int32_t getRepairStripeWidth(const std::string& layer_name);
  using SupplyStripes = std::map<std::string, std::vector<PlanarRect>>;
  using RepairObstacles = std::vector<std::pair<int32_t, PlanarRect>>;
  std::vector<PGRepairGroup> buildRepairGroupList(int32_t repair_width, const std::string& repair_layer, const std::vector<bool>& supplied);
  void buildRepairCandidateList(PGRepairGroup& group, const std::string& repair_layer_name, const std::string& top_layer_name, int32_t repair_width,
                                const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry, const PGCutGeometryIndex& cut_geometry,
                                const RepairObstacles& obstacles, const std::vector<int32_t>& inherited_x_list = {});
  bool isRepairSegmentLegal(const std::string& net_name, const std::string& layer_name, int32_t width, int32_t x, int32_t y1, int32_t y2,
                            const PGGeometryIndex* repair_geometry = nullptr);
  std::vector<std::vector<int32_t>> buildRepairComponentList(const std::vector<PGRepairGroup>& group_list, int32_t spacing);
  bool isRepairRectConflict(const PlanarRect& first, const PlanarRect& second, int32_t spacing);
  bool selectRepairCandidateList(std::vector<PGRepairGroup>& group_list, const std::vector<int32_t>& group_idx_list, int32_t spacing);
  bool isRepairCandidateCompatible(const PGSegment& candidate, const std::vector<PGRepairGroup>& group_list, const std::vector<int32_t>& group_idx_list,
                                   int32_t spacing);
  void splitRepairGroupList(std::vector<PGRepairGroup>& group_list, const std::set<int32_t>& split_group_idx_set, const std::string& repair_layer_name,
                            const std::string& top_layer_name, int32_t repair_width, const SupplyStripes& supplies, const PGGeometryIndex& repair_geometry,
                            const PGCutGeometryIndex& cut_geometry, const RepairObstacles& obstacles);
  void validatePGConnectivity(PGModel& pg_model);
  void validateDedicatedPGConnectivity(PGModel& pg_model);
  std::vector<bool> getSupplyReachability(const PGModel& pg_model, bool single_component_per_net = false);
  PGConnectivity buildPGConnectivity();

  std::vector<Instance*> _placed_macro_list;
  std::unordered_map<const Instance*, int32_t> _macro_top_layer_order;
  int32_t _rejected_via_count = 0;
  std::map<std::pair<std::string, std::string>, int32_t> _grown_via_counts;
};

}  // namespace ifp

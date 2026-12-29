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

#include <atomic>
#include <mutex>

#include "ChangeType.hpp"
#include "Config.hpp"
#include "Database.hpp"
#include "Logger.hpp"
#include "Monitor.hpp"
#include "NetShape.hpp"
#include "SortStatus.hpp"
#include "Utility.hpp"

namespace irt {

#define RTDM (irt::DataManager::getInst())

class DataManager
{
 public:
  static void initInst();
  static DataManager& getInst();
  static bool hasInst() { return _dm_instance != nullptr; }
  static void destroyInst();
  // function
  void input(std::map<std::string, std::any>& config_map);
  void output();
  void releaseAfterDR();
  void releaseAfterVR();

#if 1  // 更新Database
  bool hasFixedCuts() const { return !_database.get_type_layer_fixed_rect_rtree_map()[false].empty() || !_macro_cut_trees.empty(); }
  bool hasFixedCutObstacleConflict(int32_t net_idx, const PlanarCoord& coord, const ViaMaster& via) const;
  bool hasFixedCutObstacleConflict(int32_t net_idx, const AccessPoint& ap, int32_t below_layer) const;
  bool hasEscapeCutObstacleConflict(int32_t net_idx, const LayerCoord& coord, const ViaMaster& first_via) const;
  bool filterAccessPointVias(int32_t net_idx, AccessPoint& candidate, bool is_core = true) const;
  void rebuildAccessPointRTree();
  void rebuildGlobalResultRTree();
  void updateViolationToRTree(ChangeType change_type, const Violation& violation);
  void replaceViolationRTree(const std::vector<Violation>& violation_list);
  std::map<bool, std::map<int32_t, std::map<int32_t, std::set<EXTLayerRect*>>>> getTypeLayerNetFixedRectMap(EXTPlanarRect& region);
  std::map<int32_t, std::set<EXTLayerRect*>> getNetFixedRectMap(bool is_routing, EXTLayerRect& region);
  template <typename Fn>
  void forEachFixedRect(EXTPlanarRect& region, Fn&& fn)
  {
    const auto query = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(region.get_real_rect(), _database.get_detection_distance()));
    const auto& trees = _database.get_type_layer_fixed_rect_rtree_map();
    for (bool is_routing : {false, true}) {
      for (const auto& [layer_idx, tree] : trees[is_routing]) {
        for (auto iter = tree.qbegin(bgi::intersects(query)); iter != tree.qend(); ++iter) {
          fn(is_routing, layer_idx, iter->second.first, iter->second.second);
        }
      }
    }
  }
  template <typename Fn>
  void forEachFixedRect(bool is_routing, const LayerRect& region, Fn&& fn)
  {
    const auto& layer_trees = _database.get_type_layer_fixed_rect_rtree_map()[is_routing];
    const auto tree = layer_trees.find(region.get_layer_idx());
    if (tree == layer_trees.end()) {
      return;
    }
    const auto query = RTUTIL.convertToBGRectInt(RTUTIL.getEnlargedRect(region, _database.get_detection_distance()));
    for (auto iter = tree->second.qbegin(bgi::intersects(query)); iter != tree->second.qend(); ++iter) {
      fn(iter->second.first, iter->second.second);
    }
  }
  std::map<int32_t, std::set<AccessPoint*, CmpAccessPoint>> getNetAccessPointMap(EXTPlanarRect& region);
  std::map<int32_t, std::vector<Segment<LayerCoord>>> getNetGlobalResultMap(EXTPlanarRect& region);
  std::map<int32_t, std::set<Segment<LayerCoord>*>> getNetDetailedResultMap(EXTPlanarRect& region);
  std::map<int32_t, std::set<EXTLayerRect*>> getNetDetailedPatchMap(EXTPlanarRect& region);
  std::vector<Violation> getViolationList(EXTPlanarRect& region);
  std::vector<Violation> getViolationList(EXTLayerRect& region);
  std::vector<MacroObsLayer*> getMacroObsLayerList(EXTPlanarRect& region);
  const Obstacle* findObstacle(const EXTLayerRect* rect, bool is_routing) const
  {
    if (rect == nullptr) {
      return nullptr;
    }
    const auto& list = is_routing ? _database.get_routing_obstacle_list() : _database.get_cut_obstacle_list();
    if (list.empty()) {
      return nullptr;
    }
    const EXTLayerRect* begin = list.data();
    const EXTLayerRect* end = list.data() + list.size();
    if (std::less_equal<const EXTLayerRect*>{}(begin, rect) && std::less<const EXTLayerRect*>{}(rect, end)) {
      return static_cast<const Obstacle*>(rect);
    }
    return nullptr;
  }
#endif

#if 1  // 获得NetShapeList
  std::vector<NetShape> getNetGlobalShapeList(int32_t net_idx, Segment<LayerCoord>& segment);
  std::vector<NetShape> getNetDetailedShapeList(int32_t net_idx, Segment<LayerCoord>& segment);
  void getNetDetailedShapeList(int32_t net_idx, const Segment<LayerCoord>& segment, std::vector<NetShape>& shapes);
  size_t getNetDetailedShapeCount(const Segment<LayerCoord>& segment);
#endif

  std::vector<int32_t> getLandingTracks(int32_t layer_idx, bool is_x, int32_t low_coord, int32_t high_coord, int32_t bottom_layer_idx = -1,
                                        int32_t top_layer_idx = -1);
  int32_t getNearestLandingTrack(int32_t layer_idx, bool is_x, int32_t coord);
  std::vector<LayerRect> getCrossingWireList(const EXTLayerRect& region);
  int32_t getReferencePitch();
  int32_t getReferenceOffset(Direction direction);
  int32_t getLayerPitch(int32_t layer_idx);
  int32_t getViolationPitch(const Violation& violation);
  int32_t getOnlyPitch() { return getReferencePitch(); }

  Config& getConfig() { return _config; }
  Database& getDatabase() { return _database; }

 private:
  using TrackSources = std::array<const std::vector<int32_t>*, 2>;
  TrackSources getLandingTrackSources(int32_t layer_idx, bool is_x, int32_t bottom_layer_idx, int32_t top_layer_idx);
  static DataManager* _dm_instance;
  // config & database
  Config _config;
  Database _database;
  using MacroCutTree = bgi::rtree<std::pair<BGRectInt, const MacroObsLayer*>, bgi::quadratic<16>>;
  std::map<int32_t, MacroCutTree> _macro_cut_trees;
  const ViaMaster* findViaMaster(int32_t below_layer, int32_t via_idx) const;
  std::atomic<bool> _global_result_rtree_dirty{true};
  std::mutex _global_result_rtree_mutex;

  void ensureGlobalResultRTree();

  DataManager() = default;
  DataManager(const DataManager& other) = delete;
  DataManager(DataManager&& other) = delete;
  ~DataManager() = default;
  DataManager& operator=(const DataManager& other) = delete;
  DataManager& operator=(DataManager&& other) = delete;

  std::vector<NetShape> getNetGlobalShapeList(int32_t net_idx, LayerCoord& first_coord, LayerCoord& second_coord);

#if 1  // build
  class LayerIndexLookup
  {
   public:
    explicit LayerIndexLookup(const std::map<int32_t, int32_t>& id_to_idx);
    int32_t find(int32_t id) const;

   private:
    int32_t _first_id = 0;
    std::vector<int32_t> _indices;
  };

  void buildConfig();
  void buildDatabase();
  void buildLayerList();
  void transLayerList();
  void makeLayerList();
  void makeRoutingLayerList();
  void makeCutLayerList();
  void checkLayerList();
  void buildLayerInfo();
  void buildGCellAxis();
  void makeGCellAxis();
  std::vector<ScaleGrid> makeGCellGridList(Direction direction);
  void checkGCellAxis();
  void buildDie();
  void makeDie();
  void checkDie();
  void buildMacroList();
  void makeMacroList();
  void checkMacroList();
  void buildMacroObsList();
  void transMacroObsList();
  void buildLayerViaMasterList();
  void transLayerViaMasterList();
  void makeLayerViaMasterList();
  void buildLayerViaMasterInfo();
  void buildObstacleList();
  void transObstacleList();
  void makeObstacleList();
  void checkObstacleList();
  void buildNetList();
  void buildPinList(Net& net, const LayerIndexLookup& routing_layer_indices, const LayerIndexLookup& cut_layer_indices);
  void transPinList(Net& net, const LayerIndexLookup& routing_layer_indices, const LayerIndexLookup& cut_layer_indices);
  void makePinList(Net& net);
  void checkPinList(Net& net);
  void buildDetectionDistance();
  void buildGCellMap();
  void initGCellMap();
  void buildFixRectMap();
  void printConfig();
  void printDatabase();
  void outputScript();
#endif

#if 1  // destroy
  void destroyDatabaseResult();
#endif
};

}  // namespace irt

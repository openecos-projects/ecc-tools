// SPDX-License-Identifier: MulanPSL-2.0
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "DataManager.hpp"
#include "Logger.hpp"
#include "TrackAssigner.hpp"

namespace irt {

namespace {
void require(bool ok, const std::string& message)
{
  if (!ok) {
    throw std::runtime_error("irt_track_assigner_test failed: " + message);
  }
}
}  // namespace

struct TrackAssignerTestAccess
{
  static void setupMinimalDatabase()
  {
    auto& db = RTDM.getDatabase();
    db.set_micron_dbu(1000);
    db.set_detection_distance(100);
    db.get_die().set_real_ll(0, 0);
    db.get_die().set_real_ur(200, 200);

    std::vector<int32_t> gcell_coords{0, 100, 200};
    db.get_gcell_axis().set_x_grid_list(RTUTIL.makeScaleGridList(gcell_coords));
    db.get_gcell_axis().set_y_grid_list(RTUTIL.makeScaleGridList(gcell_coords));
    db.get_die().set_grid_rect(RTUTIL.getOpenGCellGridRect(db.get_die().get_real_rect(), db.get_gcell_axis()));

    auto& layers = db.get_routing_layer_list();
    layers.clear();
    layers.resize(1);
    layers[0].set_layer_idx(0);
    layers[0].set_layer_order(0);
    layers[0].set_layer_name("M1");
    layers[0].set_min_width(10);
    layers[0].set_min_area(0);
    layers[0].set_prefer_direction(Direction::kHorizontal);
    std::vector<int32_t> x_tracks{20, 80, 120, 180};
    std::vector<int32_t> y_tracks{20, 80, 120, 180};
    layers[0].get_track_axis().set_x_grid_list(RTUTIL.makeScaleGridList(x_tracks));
    layers[0].get_track_axis().set_y_grid_list(RTUTIL.makeScaleGridList(y_tracks));

    db.get_net_list().clear();
    db.get_net_list().resize(2);
    for (int32_t idx = 0; idx < 2; ++idx) {
      db.get_net_list()[idx].set_net_idx(idx);
      db.get_net_list()[idx].set_net_name("n_" + std::to_string(idx));
      db.get_net_list()[idx].set_connect_type(ConnectType::kSignal);
    }
    db.get_net_detailed_result_map().clear();
    db.get_net_detailed_patch_map().clear();
    db.get_region_route() = RegionRoute{};
    db.get_net_global_result_map().clear();
    RTDM.rebuildGlobalResultRTree();
  }

  static void testOpenQueueExhaustion()
  {
    setupMinimalDatabase();
    TrackAssigner::initInst();
    auto& ta = TrackAssigner::getInst();

    TAComParam com_param(1.0, 3, 100.0, 50.0, 100.0, 3);
    TAPanel ta_panel;
    EXTLayerRect panel_rect;
    panel_rect.set_real_ll(0, 0);
    panel_rect.set_real_ur(200, 100);
    panel_rect.set_layer_idx(0);
    ta_panel.set_panel_rect(panel_rect);
    ta_panel.set_ta_panel_id(TAPanelId(0, 0));
    ta_panel.set_ta_com_param(&com_param);

    // Two disjoint horizontal tracks (y=20 and y=80) with NO vertical neighbor edges between them:
    // start is on y=20, end is on y=80 -> A* exhausts open_queue and sets path_head_node = nullptr, end_node_list_idx = -1.
    TATask ta_task;
    ta_task.set_net_idx(0);
    ta_task.set_task_idx(0);
    ta_task.set_connect_type(ConnectType::kSignal);
    std::vector<TAGroup> groups(2);
    groups[0].get_coord_list().emplace_back(20, 20, 0);
    groups[1].get_coord_list().emplace_back(180, 80, 0);
    ta_task.set_ta_group_list(groups);
    ta_panel.get_ta_task_list().push_back(&ta_task);

    ta.buildPanelTrackAxis(ta_panel);
    ta.buildTANodeMap(ta_panel);
    ta.buildTANodeNeighbor(ta_panel);

    // Must handle open_queue exhaustion cleanly with 0 null dereference and 0 OOB indexing.
    ta.routeTATask(ta_panel, &ta_task);

    // Direct defensive checks on helpers too.
    require(ta.getRoutingSegmentListByNode(nullptr).empty(), "getRoutingSegmentListByNode(nullptr) must return empty");
    ta_panel.set_path_head_node(nullptr);
    ta_panel.set_end_node_list_idx(-1);
    ta.updatePathResult(ta_panel);
    ta.resetStartAndEnd(ta_panel);

    ta_panel.get_ta_task_list().clear();
    ta_panel.get_ta_node_map().free();
    TrackAssigner::destroyInst();
  }

  static void testRegionRouteFrozenNetPreservation()
  {
    setupMinimalDatabase();
    auto& db = RTDM.getDatabase();

    // Freeze net 1 (only net 0 is active in region route).
    db.get_region_route().set_enable(true);
    db.get_region_route().get_net_idx_set() = {0};

    // Seed pre-existing golden detailed routing on frozen net 1.
    const Segment<LayerCoord> frozen_seg(LayerCoord(20, 80, 0), LayerCoord(180, 80, 0));
    db.get_net_detailed_result_map()[1] = {frozen_seg};

    // Seed global result segments on BOTH net 0 (active) and net 1 (frozen) in panel (0, 0).
    db.get_net_global_result_map()[0] = {Segment<LayerCoord>(LayerCoord(0, 0, 0), LayerCoord(1, 0, 0))};
    db.get_net_global_result_map()[1] = {Segment<LayerCoord>(LayerCoord(0, 0, 0), LayerCoord(1, 0, 0))};
    RTDM.rebuildGlobalResultRTree();

    TrackAssigner::initInst();
    auto& ta = TrackAssigner::getInst();
    TAModel ta_model = ta.initTAModel();
    ta.setTAComParam(ta_model);
    ta.initTAPanelMap(ta_model);

    TAPanel& panel0 = ta_model.get_layer_panel_list()[0][0];
    ta.initTATaskList(ta_model, panel0);

    bool saw_active_net0 = false;
    bool saw_frozen_net1 = false;
    for (TATask* task : panel0.get_ta_task_list()) {
      if (task->get_net_idx() == 0) {
        saw_active_net0 = true;
      }
      if (task->get_net_idx() == 1) {
        saw_frozen_net1 = true;
      }
    }
    require(saw_active_net0, "initTATaskList must schedule active net 0");
    require(!saw_frozen_net1, "initTATaskList must NOT schedule frozen/inactive net 1");

    // Simulate uploadTAModel when ta_model has new active-net result and mutated/empty frozen-net map.
    ta_model.get_net_detailed_result_map().clear();
    ta_model.get_net_detailed_result_map()[0] = {Segment<LayerCoord>(LayerCoord(20, 20, 0), LayerCoord(180, 20, 0))};
    ta_model.get_net_detailed_result_map()[1] = {Segment<LayerCoord>(LayerCoord(20, 20, 0), LayerCoord(80, 20, 0))};
    ta.uploadTAModel(ta_model);

    const auto& final_results = db.get_net_detailed_result_map();
    require(final_results.contains(0) && final_results.at(0).size() == 1, "uploadTAModel failed to update active net 0");
    require(final_results.contains(1) && final_results.at(1).size() == 1, "uploadTAModel lost frozen net 1");
    require(final_results.at(1).front().get_first() == frozen_seg.get_first()
                && final_results.at(1).front().get_second() == frozen_seg.get_second(),
            "uploadTAModel overwrote frozen/inactive net 1 detailed routing");

    for (TATask* task : panel0.get_ta_task_list()) {
      delete task;
    }
    panel0.get_ta_task_list().clear();
    TrackAssigner::destroyInst();
  }
};

}  // namespace irt

int main()
{
  try {
    irt::Logger::initInst();
    irt::DataManager::initInst();
    irt::TrackAssignerTestAccess::testOpenQueueExhaustion();
    irt::TrackAssignerTestAccess::testRegionRouteFrozenNetPreservation();
    irt::DataManager::destroyInst();
    irt::Logger::destroyInst();
    std::cout << "irt_track_assigner_test: all checks passed\n";
    return 0;
  } catch (const std::exception& err) {
    std::cerr << err.what() << '\n';
    return 1;
  }
}

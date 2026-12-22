#include "DetailedRouter.hpp"
#include "ReplayCapture.h"
#include "ReplayRouting.hpp"

namespace irt {
void DetailedRouter::rememberReplayRegions(DRModel& model)
{
  // Refinement publishes an iteration after releasing its box grid.
  if (!ecc::replay::enabled())
    return;
  ecc::replay::guarded([&] {
    auto areas = nlohmann::json::object();
    auto& boxes = model.get_dr_box_map();
    for (int x = 0; x < boxes.get_x_size(); ++x) {
      for (int y = 0; y < boxes.get_y_size(); ++y) {
        auto& box = boxes[x][y];
        const auto& rect = box.get_box_rect().get_real_rect();
        areas["region:" + std::to_string(x) + ":" + std::to_string(y)] =
            {{"kind", "route_region"},
             {"bbox", {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()}},
             {"active", box.get_dirty()}};
      }
    }
    _replay_regions = std::move(areas);
  });
}

void DetailedRouter::captureReplay(DRModel& model, std::string_view phase)
{
  ecc::replay::guarded([&] {
    auto regions = phase == "detailed_route_iteration" ? std::move(_replay_regions) : nlohmann::json{};
    auto& result = model.get_curr_result();
    const auto& violations = result.get_route_violation_list();
    captureReplayRouting(phase, result.get_net_detailed_result_map(), result.get_net_detailed_patch_map(), model.get_iter(),
                         static_cast<int>(violations.size()), &violations, {{"violation_evaluation", "current"}}, std::move(regions));
  });
}
}  // namespace irt

#include "DetailedRouter.hpp"
#include "ReplayCapture.h"
#include "ReplayRouting.hpp"

namespace irt {
void DetailedRouter::captureReplay(DRModel& model, std::string_view phase)
{
  ecc::replay::guarded([&] {
    auto& result = model.get_curr_result();
    const auto& violations = result.get_route_violation_list();
    captureReplayRouting(phase, result.get_net_detailed_result_map(), result.get_net_detailed_patch_map(), model.get_iter(),
                         static_cast<int>(violations.size()), &violations, {{"violation_evaluation", "current"}});
  });
}
}  // namespace irt

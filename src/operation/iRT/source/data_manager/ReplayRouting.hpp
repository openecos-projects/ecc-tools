#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "EXTLayerRect.hpp"
#include "LayerCoord.hpp"
#include "Segment.hpp"
#include "Violation.hpp"
#include "json.hpp"

namespace irt {
#ifdef IRT_REPLAY_TEST_COUNTERS
extern thread_local size_t replay_shape_expansions;
#endif
// Called after worker results are joined; never reads a concurrently-mutating RTDM.
void captureReplayRouting(std::string_view phase, const std::map<int32_t, std::vector<Segment<LayerCoord>>>& routes,
                          const std::map<int32_t, std::vector<EXTLayerRect>>& patches, int iteration = 0, int violations = -1,
                          const std::vector<Violation>* violation_shapes = nullptr, nlohmann::json extras = nullptr);
}  // namespace irt

#pragma once

#include <string_view>

namespace ifp {
// No model traversal or allocation when capture is disabled.
void beginReplayCapture();
void captureReplay(std::string_view phase, std::string_view subflow, std::string_view domain = "algorithm_state");
void endReplayCapture();
}  // namespace ifp

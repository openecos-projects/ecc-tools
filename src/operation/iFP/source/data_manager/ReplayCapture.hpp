#pragma once

#include <string_view>

namespace ifp {
// No model traversal or allocation when capture is disabled.
void beginReplayCapture() noexcept;
void captureReplay(std::string_view phase, std::string_view subflow, std::string_view domain = "algorithm_state");
void endReplayCapture() noexcept;

// Public floorplan stages share one generation across successful calls.
class ReplayCaptureGuard
{
 public:
  ReplayCaptureGuard() = default;
  ReplayCaptureGuard(const ReplayCaptureGuard&) = delete;
  ReplayCaptureGuard& operator=(const ReplayCaptureGuard&) = delete;
  ~ReplayCaptureGuard()
  {
    if (_active)
      endReplayCapture();
  }
  void release() noexcept { _active = false; }

 private:
  bool _active = true;
};
}  // namespace ifp

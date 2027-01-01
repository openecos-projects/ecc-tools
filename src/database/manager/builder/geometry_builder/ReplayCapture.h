#pragma once

#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "json.hpp"

namespace idb {
class IdbDesign;
class IdbLayout;
class IdbInstance;
}  // namespace idb

namespace ecc::replay {
bool enabled() noexcept;
void reset() noexcept;
void failure(const char* message) noexcept;
template <typename Capture>
void guarded(Capture&& capture) noexcept
{
  if (!enabled())
    return;
  try {
    capture();
  } catch (const std::exception& error) {
    failure(error.what());
  } catch (...) {
    failure("unknown capture failure");
  }
}
nlohmann::json instance(idb::IdbInstance& instance);
nlohmann::json geometry(idb::IdbDesign& design, idb::IdbLayout& layout);
// A producer owns the concrete type. Serialize its read/diff/commit/apply
// cycle at stable algorithm boundaries; the capture lock never calls into iRT.
struct RoutingSession
{
  uint64_t epoch = 0;
  std::shared_ptr<void> cache;
};
RoutingSession routingSession(std::string_view producer) noexcept;
void invalidateRoutingCache() noexcept;
std::optional<uint64_t> commitRoutingSample(std::string_view producer, uint64_t expected_epoch, const std::string& phase,
                                            const std::string& subflow, nlohmann::json objects, nlohmann::json remove,
                                            const std::string& scope, const std::string& domain = "algorithm_state",
                                            nlohmann::json metrics = nlohmann::json::object(), bool skip_if_empty = false,
                                            std::shared_ptr<void> new_cache = nullptr) noexcept;

// Invoke only at stable algorithm boundaries. The payload owns its values.
void sample(const std::string& phase, const std::string& subflow, nlohmann::json objects, const std::string& scope = "full",
            const std::string& domain = "algorithm_state", nlohmann::json metrics = nlohmann::json::object(),
            bool skip_unchanged_routing = false) noexcept;
void database(idb::IdbDesign& design, idb::IdbLayout& layout, const std::string& phase, const std::string& subflow) noexcept;
// Analysis progress has no physical mutation and must not replace the scene.
inline void analysisPhase(const char* phase, const char* subflow) noexcept
{
  guarded([&] { ecc::replay::sample(phase, subflow, nlohmann::json::object(), "patch", "analysis_state"); });
}
}  // namespace ecc::replay

#pragma once

#include <exception>
#include <string>

#include "json.hpp"

#include "design/common/DesignTypes.h"

namespace eccdb {
class PhysicalDesignService;
}  // namespace eccdb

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
nlohmann::json instance(const eccdb::PhysicalDesignService& service, eccdb::DesignInstanceId id);
nlohmann::json geometry(const eccdb::PhysicalDesignService& service);
// Invoke only at stable algorithm boundaries. The payload owns its values.
void sample(const std::string& phase, const std::string& subflow, nlohmann::json objects, const std::string& scope = "full",
            const std::string& domain = "algorithm_state", nlohmann::json metrics = nlohmann::json::object(),
            bool skip_unchanged_routing = false) noexcept;
void database(const eccdb::PhysicalDesignService& service, const std::string& phase, const std::string& subflow) noexcept;
// Analysis progress has no physical mutation and must not replace the scene.
inline void analysisPhase(const char* phase, const char* subflow) noexcept
{
  guarded([&] { ecc::replay::sample(phase, subflow, nlohmann::json::object(), "patch", "analysis_state"); });
}
}  // namespace ecc::replay

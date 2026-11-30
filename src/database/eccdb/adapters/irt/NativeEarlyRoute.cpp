// SPDX-License-Identifier: MulanPSL-2.0

#include "NativeEarlyRoute.h"

#include <cstdlib>
#include <stdexcept>

#include "RTInterface.hpp"
#include "RTInterfaceEccdb.h"
#include "adapters/common/NativeStageMutex.h"
#include "service/context/DatabaseContext.h"
#include "service/geometry/PhysicalDesignService.h"

namespace eccdb::adapters {
namespace {

class RoutingRun
{
 public:
  RoutingRun(DatabaseContext& db, const std::filesystem::path& work_dir)
  {
    const auto parent = work_dir.empty() ? std::filesystem::temp_directory_path() : work_dir;
    if (!work_dir.empty()) std::filesystem::create_directories(parent);
    auto pattern = (parent / "eccdb-egr-XXXXXX").string();
    const auto* directory = ::mkdtemp(pattern.data());
    if (!directory) throw std::runtime_error("cannot create early-router scratch directory");
    path = directory;
    try {
      adapters::bindRtSource(RTI, &db);
    } catch (...) {
      std::filesystem::remove_all(path);
      throw;
    }
  }

  ~RoutingRun()
  {
    RTI.abortRT();
    adapters::bindRtSource(RTI, static_cast<DatabaseContext*>(nullptr));
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  std::string path;
};

}  // namespace

irt::EarlyRouteCongestionGrid runNativeEarlyRoute(DatabaseContext& context, int threads, const std::string& stage,
                                                    const std::string& resolve, const std::filesystem::path& work_dir, bool metrics)
{
  if (threads <= 0) throw std::invalid_argument("early routing requires a positive thread count");
  std::lock_guard lock(nativeStageMutex());
  const auto guard = context.freezeReads();
  const PhysicalDesignService physical(context);
  physical.forEachRegularNet([&](auto id, const DesignNet& net) {
    if (net.use == DesignSignalUse::kPower || net.use == DesignSignalUse::kGround || net.use == DesignSignalUse::kAnalog)
      return;
    physical.forEachNetPin(id, {.instance_pin = [&](auto, const auto& term, const auto& instance, const auto&) {
                             if (!physical.isPlaced(term.instance))
                               throw std::invalid_argument("early routing requires placed instance " + instance.name);
                           }});
  });
  RoutingRun run(context, work_dir);
  RTI.initRT({{"-temp_directory_path", run.path},
              {"-thread_number", threads},
              {"-output_inter_result", 0},
              {"-enable_notification", 0},
              {"-enable_timing", 0}});
  RTI.runERT({{"-stage", stage}, {"-resolve_congestion", resolve}, {"-collect_egr_metrics", metrics}});
  return RTI.exportEarlyRouteCongestionGrid();
}

}  // namespace eccdb::adapters

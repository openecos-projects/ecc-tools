// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <memory>
#include <string_view>

#include "session/ClockTreePack.h"

namespace eccdb {
class DatabaseContext;
}
namespace icts {
struct CTSClockGraph;
}
namespace ista {
struct ClockTreeGraphData;
}

namespace ecc::scripting {

struct ClockTreeMetadata
{
  eccdb::ClockTreeStage stage;
  eccdb::ClockTreeAnalysisSource source;
  std::string rc_corner;
  std::string liberty_corner;
  double temperature_c = 0.0;
  std::vector<std::string> diagnostics;
};

eccdb::ClockTreeStage parseClockTreeStage(std::string_view stage);
std::unique_ptr<eccdb::ClockTreePack> buildTopologyClockTreePack(const eccdb::DatabaseContext& context, eccdb::ClockTreeStage stage);
std::unique_ptr<eccdb::ClockTreePack> buildCtsClockTreePack(const eccdb::DatabaseContext& context, const icts::CTSClockGraph& graph);
std::unique_ptr<eccdb::ClockTreePack> buildStaClockTreePack(const eccdb::DatabaseContext& context, const ista::ClockTreeGraphData& graph,
                                                            const ClockTreeMetadata& metadata);

}  // namespace ecc::scripting

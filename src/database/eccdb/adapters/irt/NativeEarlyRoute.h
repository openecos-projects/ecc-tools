// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <filesystem>
#include <string>

#include "EarlyRouteCongestionGrid.hpp"

namespace eccdb {
class DatabaseContext;

namespace adapters {

irt::EarlyRouteCongestionGrid runNativeEarlyRoute(DatabaseContext& context, int threads, const std::string& stage,
                                                    const std::string& resolve, const std::filesystem::path& work_dir = {},
                                                    bool metrics = false);

}  // namespace adapters
}  // namespace eccdb

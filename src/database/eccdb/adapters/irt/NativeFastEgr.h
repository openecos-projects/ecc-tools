// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>

namespace irt {
struct FastEgrInitConfig;
class FastEgrSession;
}  // namespace irt

namespace eccdb {
class DatabaseContext;
namespace adapters {
std::unique_ptr<irt::FastEgrSession> makeFastEgr(DatabaseContext& context, irt::FastEgrInitConfig config);
}
}  // namespace eccdb

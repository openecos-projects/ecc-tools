// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace irt {
struct ExactEgrConfig;
struct ExactEgrDesignSpec;
}  // namespace irt

namespace eccdb {
class DatabaseContext;

namespace adapters {
// The returned snapshot owns its geometry and can outlive the read guard.
irt::ExactEgrDesignSpec extractExactEgrSpec(DatabaseContext& context, const irt::ExactEgrConfig& config);
}  // namespace adapters
}  // namespace eccdb

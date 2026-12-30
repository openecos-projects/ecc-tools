// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace imj {
class DAModel;
}

namespace eccdb {
class DatabaseContext;

namespace adapters {
void wrapMjDriverDesign(const DatabaseContext& context, imj::DAModel& model);
}  // namespace adapters
}  // namespace eccdb

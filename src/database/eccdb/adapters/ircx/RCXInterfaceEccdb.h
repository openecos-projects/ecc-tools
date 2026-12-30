// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace ircx {
class RCXInterface;
}

namespace eccdb {
class DatabaseContext;

namespace adapters {

// The borrowed context must outlive extraction. Passing nullptr detaches it.
void bindRcxSource(ircx::RCXInterface& interface, DatabaseContext* context);

}  // namespace adapters
}  // namespace eccdb

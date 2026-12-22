// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>
#include <unordered_set>

namespace eccdb {
class DatabaseContext;
class PhysicalDesignService;
class DesignStore;
class TechStore;
class LibraryStore;
}  // namespace eccdb

namespace irt {
class RTInterface;
class Config;
class Database;

namespace eccdb_detail {
struct WrapperEntityTables;
class EccdbLayerTable;
struct NetSkipCache;
void wrapNetsAndObstacles(Database& database, const Config& config, const eccdb::DesignStore& design, const eccdb::LibraryStore& library,
                            const eccdb::PhysicalDesignService& physical, const WrapperEntityTables& entities,
                            const EccdbLayerTable& layers, NetSkipCache& skip_cache,
                            const std::unordered_set<std::string>* eco_dirty_nets);
}  // namespace eccdb_detail
}  // namespace irt

namespace eccdb::adapters {

// The source borrows the supplied EccDB objects for the complete iRT session.
// Bind or detach only after iRT has finished or aborted its active session.
// Detach before destroying the tool singleton or the borrowed stores. The
// binder also attaches/detaches the iDRC source used by the routing session.
void bindRtSource(irt::RTInterface& tool, DatabaseContext* context);
void bindRtSource(irt::RTInterface& tool, DesignStore* design, TechStore* technology, LibraryStore* library);

}  // namespace eccdb::adapters

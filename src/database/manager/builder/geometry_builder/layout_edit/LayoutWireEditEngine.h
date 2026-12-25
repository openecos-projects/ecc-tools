#pragma once

#include <string>

namespace idb {
class IdbDesign;
}

namespace ecc::geometry {

class GeometryStore;

std::string layout_edit_inspect(idb::IdbDesign& design);
std::string layout_edit_apply(idb::IdbDesign& design, const std::string& patch_json, bool dry_run = false, bool snap_to_grid = true,
                              int geometry_schema_version = 1);

std::string layout_edit_apply(idb::IdbDesign& design, const std::string& patch_json, bool dry_run, bool snap_to_grid,
                              const GeometryStore* live_store, int geometry_schema_version = 1);

}  // namespace ecc::geometry

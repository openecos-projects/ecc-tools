#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "GeometryBuilder.h"

namespace idb {
class IdbCellMaster;
class IdbDesign;
class IdbInstance;
class IdbLayer;
class IdbLayout;
class IdbPin;
class IdbRect;
class IdbVia;
}  // namespace idb

namespace ecc::geometry::build_detail {

OwnerId make_derived_owner_id(OwnerType parent_type, OwnerId parent_owner_id);
OwnerId pin_owner_id_from_path(idb::IdbPin* pin, uint32_t path0, uint32_t path1);
Rect32 rect_from_idb(idb::IdbRect* rect);
LayerId layer_id_from_idb(idb::IdbLayer* layer);
bool is_non_empty(Rect32 rect);
std::string master_local_name(idb::IdbCellMaster* master);
std::string via_local_name(idb::IdbVia* via, bool use_master_name = false);

// A visitor redirects physical route/IO vias into v2 tables and leaves grids and instances
// to the instanced exporter. Fill vias always retain their flat kFill ownership.
using ViaVisitor = std::function<void(idb::IdbVia*, const OwnerRef&, uint16_t)>;
// Returning false keeps a rectangle in the flat store without narrowing any owner fields.
using WireVisitor = std::function<bool(LayerId, Rect32, const OwnerRef&, uint16_t)>;
GeometryBuildResult rebuild_geometry(idb::IdbDesign& design, idb::IdbLayout& layout, GeometryStore& store, const ViaVisitor& instanced_via,
                                     const WireVisitor& compact_wire);

}  // namespace ecc::geometry::build_detail

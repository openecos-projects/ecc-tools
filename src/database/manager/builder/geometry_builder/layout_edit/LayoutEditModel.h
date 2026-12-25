#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "IdbEnum.h"

namespace idb {
class IdbDesign;
class IdbLayerRouting;
class IdbVia;
class IdbRegularWire;
class IdbRegularWireSegment;
class IdbSpecialWire;
class IdbSpecialWireSegment;
}  // namespace idb

namespace ecc::geometry {

class GeometryStore;

// A staged component of a routing statement. Compound paths can own both metal
// and vias, each with an independent target identity and status after an edit.
struct EditShape
{
  bool pdn = false;
  bool removed = false;
  bool dirty = false;
  std::string net;
  idb::IdbConnectType use = idb::IdbConnectType::kNone;
  idb::IdbWiringStatement status = idb::IdbWiringStatement::kFixed;
  idb::IdbWireShapeType kind = idb::IdbWireShapeType::kNone;
  idb::IdbLayerRouting* layer = nullptr;
  int width = 0;
  int mask = 0;
  std::array<int, 2> a{}, b{};
  idb::IdbVia* master = nullptr;
  std::vector<uint64_t> ids;
  std::optional<int> ext_a, ext_b;
  std::optional<std::array<int, 4>> original_bbox;
  idb::IdbRegularWire* regular_wire = nullptr;
  idb::IdbRegularWireSegment* regular_segment = nullptr;
  idb::IdbSpecialWire* special_wire = nullptr;
  idb::IdbSpecialWireSegment* special_segment = nullptr;
  bool virtual_a = false;
  bool virtual_b = false;

  bool uses_special_wire() const { return pdn || special_wire != nullptr; }
  bool is_special_diagonal() const { return special_segment && !master && a[0] != b[0] && a[1] != b[1]; }
  int default_extension() const;
};

std::vector<EditShape> load_edit_shapes(idb::IdbDesign& design, bool include_shape_ids = true, const GeometryStore* live_store = nullptr,
                                        int geometry_schema_version = 1);
void commit_edit_shapes(idb::IdbDesign& design, std::vector<EditShape>& shapes);

}  // namespace ecc::geometry

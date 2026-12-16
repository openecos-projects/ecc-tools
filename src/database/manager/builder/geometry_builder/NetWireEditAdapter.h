#pragma once

#include "GeometryTypes.h"
#include "OwnerRef.h"

namespace idb {
class IdbDesign;
}

namespace ecc::geometry {

// Keep paths stable when the router replaces all ordinary wires on the same owner.
inline constexpr uint32_t kSpecialWirePathBit = 1U << 31U;

class NetWireEditAdapter
{
 public:
  bool move_regular_segment(idb::IdbDesign& design, OwnerRef owner, Rect32 current_bbox, Rect32 requested_bbox,
                            Rect32& committed_bbox) const;
  bool resize_regular_segment(idb::IdbDesign& design, OwnerRef owner, Rect32 current_bbox, Rect32 requested_bbox,
                              Rect32& committed_bbox) const;
  bool move_special_segment(idb::IdbDesign& design, OwnerRef owner, Rect32 current_bbox, Rect32 requested_bbox,
                            Rect32& committed_bbox) const;
  bool resize_special_segment(idb::IdbDesign& design, OwnerRef owner, Rect32 current_bbox, Rect32 requested_bbox,
                              Rect32& committed_bbox) const;
};

}  // namespace ecc::geometry

// SPDX-License-Identifier: MulanPSL-2.0

// Keep this translation unit separate from the full DesignStore and TechStore.
// A placement or a layer reference only needs the ID of its definition.
#include "design/GeometryTransform.h"
#include "design/fill/model/FillComponents.h"
#include "design/floorplan/model/DefFloorplanComponents.h"
#include "library/master_port/model/MasterPortComponents.h"

#include <type_traits>

namespace eccdb {

struct ShapeHandle;

template <typename T>
concept CompleteType = requires { sizeof(T); };

static_assert(!CompleteType<ShapeHandle>);
static_assert(!CompleteType<TechViaMaster>);
static_assert(!CompleteType<TechViaRuleGenerate>);
static_assert(std::is_same_v<decltype(DefFloorplanExtensions::slots), decltype(LibraryMasterPort::layer_clauses)>);
static_assert(std::is_same_v<decltype(LibraryViaPlacement::via), decltype(DesignFill::tech_via)>);

}  // namespace eccdb

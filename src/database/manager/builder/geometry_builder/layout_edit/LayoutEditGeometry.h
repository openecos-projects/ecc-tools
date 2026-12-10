#pragma once

#include <array>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "layout_edit/LayoutEditModel.h"
#include "json.hpp"

namespace idb {
class IdbDesign;
}

namespace ecc::geometry {

using EditBox = std::array<int, 4>;

std::vector<std::pair<std::string, EditBox>> shape_boxes(const EditShape& shape);
std::vector<EditShape> edit_pin_metal(idb::IdbDesign& design);
void append_edit_diagnostics(const std::vector<EditShape>& shapes, std::size_t index, nlohmann::json& diagnostics,
                             const std::vector<EditShape>& pin_metal = {});

}  // namespace ecc::geometry

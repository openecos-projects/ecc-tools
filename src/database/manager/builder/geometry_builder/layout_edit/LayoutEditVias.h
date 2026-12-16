#pragma once

#include <string>
#include <vector>

namespace idb {
class IdbDesign;
class IdbVia;
class IdbVias;
}  // namespace idb

namespace ecc::geometry {
// Returns borrowed masters. Newly generated masters are owned by staged until the caller commits.
std::vector<idb::IdbVia*> resolve_edit_vias(idb::IdbDesign& design, idb::IdbVias& staged, const std::string& master,
                                            const std::string& from, const std::string& to, int rows, int cols);
}  // namespace ecc::geometry

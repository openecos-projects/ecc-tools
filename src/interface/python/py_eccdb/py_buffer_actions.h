// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "adapters/place/PlaceSession.h"
#include "bindings.h"

namespace python_interface::sdk {

std::vector<eccdb::PlaceBufferAction> parseActions(const std::vector<py::dict>& actions);
std::vector<eccdb::PlaceBufferRemoval> parseRemovals(const py::sequence& actions);
py::dict validateInsert(eccdb::PlaceSession& session, const py::dict& action, const std::string& instance, const std::string& input,
                        const std::string& output);

}  // namespace python_interface::sdk

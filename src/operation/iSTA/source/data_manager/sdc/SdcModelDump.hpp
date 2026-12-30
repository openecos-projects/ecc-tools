// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "json.hpp"

namespace ista {
class Database;

// Serialize the stored constraints without running timing or rendering Tcl.
nlohmann::json dumpSdcModel(const Database& database);
}  // namespace ista

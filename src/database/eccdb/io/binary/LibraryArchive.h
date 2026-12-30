// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstdint>

namespace eccdb {
class LibraryStore;

namespace binary_detail {
class BinaryInputArchive;
class BinaryOutputArchive;

void writeLibrarySnapshot(BinaryOutputArchive& archive, const LibraryStore& library);
void readLibrarySnapshot(BinaryInputArchive& archive, LibraryStore& library, uint32_t schema_version);

}  // namespace binary_detail
}  // namespace eccdb

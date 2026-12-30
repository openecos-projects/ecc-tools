// SPDX-License-Identifier: MulanPSL-2.0

#include "binary/LibraryArchive.h"

#include <stdexcept>

#include "binary/BinaryArchive.h"
#include "binary/BinarySchema.h"
#include "library/LibraryStore.h"

namespace eccdb::binary_detail {
void writeLibrarySnapshot(BinaryOutputArchive& archive, const LibraryStore& library)
{
  writeRegistrySnapshot<LibraryEntity>(library.libraryRegistry().registry(), archive, LibraryBinaryComponents{});
}

void readLibrarySnapshot(BinaryInputArchive& archive, LibraryStore& library, uint32_t schema_version)
{
  if (schema_version != kLibrarySchemaVersion) throw std::runtime_error("unsupported Library snapshot schema");
  readRegistrySnapshot<LibraryEntity>(library.libraryRegistry().registry(), archive, LibraryBinaryComponents{});
  library.masterTermStorage().rebuildNameIndexes();
}

}  // namespace eccdb::binary_detail

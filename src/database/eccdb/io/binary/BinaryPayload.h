// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <cstdint>
#include <iosfwd>

namespace eccdb {

class DesignStore;
class LibraryStore;
class TechStore;
class TechRegistry;

namespace binary_detail {

class BinaryInputArchive;
void readTechSnapshot(BinaryInputArchive& archive, TechRegistry& tech, uint32_t version);
void writeTechPayload(std::ostream& output, const TechStore& database);
void writeLibraryPayload(std::ostream& output, const LibraryStore& database);
void writeDesignPayload(std::ostream& output, const DesignStore& database);

}  // namespace binary_detail
}  // namespace eccdb

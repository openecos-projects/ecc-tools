// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <array>
#include <unordered_map>

#include "binary/v3/ChunkData.h"

namespace eccdb {
class DesignStore;
class LibraryStore;
class TechStore;
class ChipSession;
class DesignHierarchyStorage;
}

namespace eccdb::binary_v3::detail {

using DenseIndices = std::unordered_map<uint64_t, uint32_t>;

struct DesignIndices
{
  DenseIndices instances;
  DenseIndices nets;
  DenseIndices wires;
  DenseIndices block_pins;
  DenseIndices floorplan;
};

struct LibraryIndices
{
  DenseIndices sites;
  DenseIndices masters;
  DenseIndices terms;
};

inline uint32_t indexOf(const DenseIndices& indices, uint64_t key)
{
  const auto it = indices.find(key);
  return it == indices.end() ? kNoIndex : it->second;
}

inline uint32_t symbol(SymbolTable& symbols, std::string_view text)
{
  return static_cast<uint32_t>(symbols.intern(text));
}

uint64_t morton(int32_t x, int32_t y);

void encodeTech(std::vector<BinaryV3Chunk>& chunks, const TechStore& tech, SymbolTable& symbols);
LibraryIndices encodeLibrary(std::vector<BinaryV3Chunk>* chunks, const LibraryStore& library, const TechStore& tech,
                             SymbolTable& symbols,
                             std::span<const char> archive);
BinaryV3Chunk encodeInstances(const DesignStore& design, const LibraryIndices& library, DenseIndices& indices,
                              SymbolTable& symbols, std::span<const char> archive);
BinaryV3Chunk encodeNetlist(const DesignStore& design, const DesignHierarchyStorage& hierarchy,
                            const LibraryIndices& library, DesignIndices& indices, SymbolTable& symbols,
                            std::span<const char> archive);
void restoreInstanceTermFlags(const BinaryV3Chunk& netlist, DesignStore& design);
BinaryV3Chunk encodeRouting(const DesignStore& design, DesignIndices& indices);
void restoreRouting(const BinaryV3Chunk& routing, const BinaryV3Chunk& netlist, DesignStore& design);
BinaryV3Chunk encodeFloorplan(const DesignStore& design, const LibraryIndices& library, DesignIndices& indices,
                              SymbolTable& symbols, std::span<const char> archive);
BinaryV3Chunk encodeGeometry(const DesignStore& design, std::span<const char> archive);
BinaryV3Chunk encodeRender(const DesignStore& design, const DesignIndices& indices, DesignGlobalPod& global);
BinaryV3Chunk encodeOverview(const DesignStore& design, Rect coverage);
void restoreOverview(const BinaryV3Chunk& chunk, DesignStore& design);
void encodePacks(std::vector<BinaryV3Chunk>& chunks, const ChipSession& session);
void restorePack(const BinaryV3Chunk& chunk, ChipSession& session);

}  // namespace eccdb::binary_v3::detail

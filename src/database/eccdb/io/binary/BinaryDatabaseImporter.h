// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2023-2025 Peng Cheng Laboratory; Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences; Copyright (c) 2023-2025 Beijing Institute of Open Source Chip

#pragma once

#include <filesystem>
#include <memory>

namespace eccdb {

namespace binary_detail { class BinaryInputArchive; }
namespace binary_v3 { class BinaryV3Archive; }

class ChipSession;
struct BinaryFiles;
class DesignStore;
class LibraryStore;
class TechStore;

class BinaryDatabaseImporter
{
 public:
  [[nodiscard]] static std::unique_ptr<TechStore> loadTech(const std::filesystem::path& path);
  [[nodiscard]] static std::unique_ptr<LibraryStore> loadLibrary(const std::filesystem::path& path,
                                                                    const TechStore& technology);
  [[nodiscard]] static std::unique_ptr<DesignStore> loadDesign(const std::filesystem::path& path, const TechStore& technology,
                                                                  const LibraryStore& library);

 private:
  friend class Database;
  friend class binary_v3::BinaryV3Archive;
  // Only restore into a fresh, unpublished session.
  static void restore(const BinaryFiles& files, ChipSession& session);
  static void restoreTech(const std::filesystem::path& path, TechStore& store);
  static void restoreLibrary(const std::filesystem::path& path, LibraryStore& store);
  static void readDesign(binary_detail::BinaryInputArchive& archive, DesignStore& store);
  static void restoreDesign(const std::filesystem::path& path, DesignStore& store);
};

}  // namespace eccdb

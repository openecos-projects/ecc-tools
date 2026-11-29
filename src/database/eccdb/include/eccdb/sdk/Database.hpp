// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <eccdb_c/eccdb_batch.h>
#include <eccdb_c/eccdb_db.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "Editors.hpp"

namespace eccdb::sdk {

enum class LoadMask : eccdb_load_mask_t
{
  kGlobalOnly = ECCDB_LOAD_GLOBAL_ONLY,
  kNetlistOnly = ECCDB_LOAD_NETLIST_ONLY,
  kViewerFirstFrame = ECCDB_LOAD_VIEWER_FIRST_FRAME,
  kFull = ECCDB_LOAD_FULL,
};

enum class BinaryDomain : eccdb_binary_domain_t
{
  kTech = ECCDB_DOMAIN_TECH,
  kLibrary = ECCDB_DOMAIN_LIBRARY,
  kDesign = ECCDB_DOMAIN_DESIGN,
  kBundle = ECCDB_DOMAIN_BUNDLE,
};

enum class BinaryCodec : eccdb_binary_codec_t
{
  kNone = ECCDB_CODEC_NONE,
  kZstd = ECCDB_CODEC_ZSTD,
  kZlib = ECCDB_CODEC_ZLIB,
};

class Database
{
 public:
  [[nodiscard]] static Database createEmpty() { return Database(detail::read<eccdb_db_t*>(eccdb_create_empty)); }

  [[nodiscard]] static Database openLefDef(std::span<const std::filesystem::path> lefPaths, const std::filesystem::path& defPath)
  {
    const LefPaths lefs(lefPaths);
    return Database(detail::read<eccdb_db_t*>(eccdb_open_lef_def, lefs.count(), lefs.data(), defPath.string().c_str()));
  }

  [[nodiscard]] static Database openLefVerilog(std::span<const std::filesystem::path> lefPaths, const std::filesystem::path& verilogPath,
                                               std::optional<std::string_view> top = std::nullopt)
  {
    const LefPaths lefs(lefPaths);
    const std::string topName(top.value_or(std::string_view{}));
    return Database(detail::read<eccdb_db_t*>(eccdb_open_lef_verilog, lefs.count(), lefs.data(), verilogPath.string().c_str(),
                                              top ? topName.c_str() : nullptr));
  }

  [[nodiscard]] static Database openBinaryV3(const std::filesystem::path& path, LoadMask mask = LoadMask::kFull,
                                             const std::optional<std::filesystem::path>& techDep = std::nullopt,
                                             const std::optional<std::filesystem::path>& libDep = std::nullopt)
  {
    return Database(detail::read<eccdb_db_t*>(eccdb_open_binary_v3, path.string().c_str(), static_cast<eccdb_load_mask_t>(mask),
                                              techDep ? techDep->string().c_str() : nullptr, libDep ? libDep->string().c_str() : nullptr));
  }

  void writeDef(const std::filesystem::path& path) const { checkStatus(eccdb_write_def(_db.get(), path.string().c_str())); }
  void writeVerilog(const std::filesystem::path& path) const { checkStatus(eccdb_write_verilog(_db.get(), path.string().c_str())); }
  void writeGds(const std::filesystem::path& path) const { checkStatus(eccdb_write_gds(_db.get(), path.string().c_str())); }
  void writeAbstractLef(const std::filesystem::path& path) const
  {
    checkStatus(eccdb_write_abstract_lef(_db.get(), path.string().c_str()));
  }
  void writeMacroTcl(const std::filesystem::path& path) const { checkStatus(eccdb_write_macro_tcl(_db.get(), path.string().c_str())); }

  void writeBinaryV3(const std::filesystem::path& path, BinaryDomain domain = BinaryDomain::kBundle,
                     BinaryCodec codec = BinaryCodec::kNone) const
  {
    checkStatus(eccdb_write_binary_v3(_db.get(), path.string().c_str(), static_cast<eccdb_binary_domain_t>(domain),
                                      static_cast<eccdb_binary_codec_t>(codec)));
  }

  void renderThumbnailPng(const std::filesystem::path& path, std::uint32_t width, std::uint32_t height) const
  {
    checkStatus(eccdb_render_thumbnail_png(_db.get(), path.string().c_str(), width, height));
  }

  void prepareReadViews() const { checkStatus(eccdb_prepare_read_views(_db.get())); }

  [[nodiscard]] std::uint64_t revision() const
  {
    const auto revision = eccdb_revision(_db.get());
    // The ABI returns zero on error. Live databases start at revision 1.
    if (revision == 0) {
      throw Error(_db ? ECCDB_ERR_CONFLICT : ECCDB_ERR_INVALID_DB_HANDLE);
    }
    return revision;
  }

  [[nodiscard]] DesignInfo designInfo() const
  {
    const auto info = detail::read<eccdb_design_info_t>(eccdb_design_info, _db.get());
    return {detail::stringView(info.name), info.dbu_per_micron, info.instance_count, info.net_count, info.wire_count};
  }

  [[nodiscard]] TechView tech() const noexcept { return TechView(_db.get()); }
  [[nodiscard]] LibraryView library() const noexcept { return LibraryView(_db.get()); }
  [[nodiscard]] DesignEditor design() noexcept { return DesignEditor(_db.get()); }
  [[nodiscard]] GeometryView geometry() const noexcept { return GeometryView(_db.get()); }
  [[nodiscard]] PacksEditor packs() noexcept { return PacksEditor(_db.get()); }

  [[nodiscard]] PlacementBatch exportPlacementBatch() const
  {
    eccdb_placement_batch_t* handle{};
    eccdb_placement_arrays_view_t view{};
    checkStatus(eccdb_export_placement_batch(_db.get(), &handle, &view));
    return PlacementBatch(handle, view);
  }

  [[nodiscard]] InstanceViewBatch exportInstanceViewBatch() const
  {
    eccdb_instance_view_batch_t* handle{};
    eccdb_instance_view_t view{};
    checkStatus(eccdb_export_instance_view_batch(_db.get(), &handle, &view));
    return InstanceViewBatch(handle, view);
  }

  void applyPlacementBatch(std::span<const std::uint64_t> instanceIds, std::span<const std::int32_t> x, std::span<const std::int32_t> y,
                           std::span<const Orientation> orient = {})
  {
    if (x.size() != instanceIds.size() || y.size() != instanceIds.size() || (!orient.empty() && orient.size() != instanceIds.size())) {
      throw Error(ECCDB_ERR_INVALID_ARGUMENT, "placement columns have different lengths");
    }
    checkStatus(eccdb_apply_placement_batch(_db.get(), detail::abiCount(instanceIds.size()), instanceIds.data(), x.data(), y.data(),
                                            orient.empty() ? nullptr : orient.data()));
  }

  void applyPlacementBatch(const PlacementBatch& batch) { applyPlacementBatch(batch.instanceIds(), batch.x(), batch.y(), batch.orient()); }

  [[nodiscard]] Transaction beginTransaction() { return Transaction(detail::read<eccdb_tx_t*>(eccdb_tx_begin, _db.get())); }

  [[nodiscard]] EditSession beginEditSession(std::uint64_t expectedRevision)
  {
    return EditSession(detail::read<eccdb_edit_session_t*>(eccdb_edit_session_begin, _db.get(), expectedRevision));
  }

 private:
  class LefPaths
  {
   public:
    explicit LefPaths(std::span<const std::filesystem::path> paths)
    {
      detail::abiCount(paths.size());
      _strings.reserve(paths.size());
      _paths.reserve(paths.size());
      for (const auto& path : paths) {
        _strings.push_back(path.string());
      }
      for (const auto& path : _strings) {
        _paths.push_back(path.c_str());
      }
    }

    [[nodiscard]] std::uint32_t count() const noexcept { return static_cast<std::uint32_t>(_paths.size()); }
    [[nodiscard]] const char* const* data() const noexcept { return _paths.data(); }

   private:
    std::vector<std::string> _strings;
    std::vector<const char*> _paths;
  };

  explicit Database(eccdb_db_t* db) noexcept : _db(db) {}

  detail::UniqueHandle<eccdb_db_t, eccdb_close> _db;
};

}  // namespace eccdb::sdk

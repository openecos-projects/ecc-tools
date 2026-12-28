#pragma once

#include <cstdint>
#include <filesystem>

namespace idb {
class IdbDesign;
class IdbLayout;
}  // namespace idb

namespace ecc::geometry {

bool render_idb_thumbnail_png(idb::IdbDesign& design, idb::IdbLayout& layout, const std::filesystem::path& png_path, uint32_t width = 1024,
                              uint32_t height = 1024);

}  // namespace ecc::geometry

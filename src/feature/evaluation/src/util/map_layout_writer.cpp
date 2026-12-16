/*
 * @FilePath: map_layout_writer.cpp
 * @Author: Yihang Qiu (qiuyihang23@mails.ucas.ac.cn)
 * @Date: 2026-07-08
 * @Description:
 */

#include "map_layout_writer.h"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>

#include "GeometryDisplayWriter.h"

namespace ieval {

namespace {
bool isMapLayoutCsvEnabled()
{
  const char* value = std::getenv("ECC_MAP_EXPORT_LAYOUT_CSV");
  return value != nullptr && (std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0);
}

class LayoutPublishLock
{
 public:
  explicit LayoutPublishLock(const std::filesystem::path& directory) : _fd(open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC))
  {
    if (_fd < 0)
      throw std::runtime_error("Cannot open map layout directory");
    if (flock(_fd, LOCK_EX) != 0) {
      close(_fd);
      throw std::runtime_error("Cannot lock map layout directory");
    }
  }

  LayoutPublishLock(const LayoutPublishLock&) = delete;
  LayoutPublishLock& operator=(const LayoutPublishLock&) = delete;
  ~LayoutPublishLock() { close(_fd); }

 private:
  int _fd;
};

bool writeCells(const std::string& map_dir, const std::vector<MapLayoutCell>& cells)
try {
  if (map_dir.empty() || cells.empty())
    return false;

  namespace fs = std::filesystem;
  const fs::path directory(map_dir);
  auto pattern = (directory / ".layout-XXXXXX").string();
  if (!mkdtemp(pattern.data()))
    return false;
  struct Staging
  {
    const std::string& path;
    ~Staging()
    {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  } cleanup{pattern};
  const fs::path staging(pattern);
  const bool emit_csv = isMapLayoutCsvEnabled();
  const auto csv = directory / "layout.csv", glayout = directory / "layout.glayout";
  const auto staged_csv = staging / csv.filename(), staged_glayout = staging / glayout.filename();

  std::ofstream layout_file;
  if (emit_csv) {
    layout_file.exceptions(std::ios::failbit | std::ios::badbit);
    layout_file.open(staged_csv);
    layout_file << "pixel_row,pixel_col,grid_x,grid_y,lx,ly,ux,uy\n";
  }
  using Writer = ecc::geometry::GeometryDisplayWriter;
  Writer binary(staged_glayout, {{"kind", "layout"}, {"key", "layout"}, {"label", "layout"}}, Writer::Encoding::kCells);
  for (const auto& cell : cells) {
    if (emit_csv) {
      layout_file << cell.pixel_row << "," << cell.pixel_col << "," << cell.grid_x << "," << cell.grid_y << "," << cell.lx << "," << cell.ly
                  << "," << cell.ux << "," << cell.uy << "\n";
    }
    binary.cell(cell.pixel_row, cell.pixel_col, {cell.lx, cell.ly, cell.ux, cell.uy}, 0.0);
  }
  if (emit_csv) {
    layout_file.close();
  }
  binary.finish();

  LayoutPublishLock lock(directory);
  const auto csv_status = fs::symlink_status(csv);
  const auto binary_status = fs::symlink_status(glayout);
  if (fs::exists(binary_status) && !fs::is_regular_file(binary_status))
    return false;
  if (emit_csv && fs::exists(csv_status) && !fs::is_regular_file(csv_status))
    return false;

  if (!emit_csv) {
    fs::rename(staged_glayout, glayout);
    if (fs::exists(csv_status) && fs::is_regular_file(csv_status)) {
      std::error_code ec;
      fs::remove(csv, ec);
    }
    return true;
  }

  // Each rename is atomic. Keep the previous CSV available for rollback until
  // its binary counterpart has also been published.
  const auto backup = staging / "previous.csv";
  if (fs::exists(csv_status))
    fs::create_hard_link(csv, backup);
  fs::rename(staged_csv, csv);
  try {
    fs::rename(staged_glayout, glayout);
  } catch (...) {
    if (fs::exists(csv_status))
      fs::rename(backup, csv);
    else
      fs::remove(csv);
    throw;
  }
  return true;
} catch (const std::exception& e) {
  std::fprintf(stderr, "Map layout display failed: %s\n", e.what());
  return false;
} catch (...) {
  return false;
}

bool parseCoordinate(const std::string& field, int32_t& coordinate)
{
  const auto first = field.find_first_not_of(" \t\r");
  if (first == std::string::npos)
    return false;
  const auto* begin = field.data() + first;
  const auto* end = field.data() + field.find_last_not_of(" \t\r") + 1;
  if (*begin == '+') {
    ++begin;
    if (begin == end || *begin < '0' || *begin > '9')
      return false;
  }
  const auto result = std::from_chars(begin, end, coordinate);
  return result.ec == std::errc{} && result.ptr == end;
}
}  // namespace

void writeMapDisplay(const std::string& csv_path, const std::vector<std::vector<double>>& matrix, bool reverse_rows)
try {
  using Writer = ecc::geometry::GeometryDisplayWriter;
  if (matrix.empty() || matrix.front().empty())
    return;
  const std::filesystem::path source(csv_path);
  const auto category = source.parent_path().filename().string();
  auto destination = source;
  destination.replace_extension(".gdisplay");
  std::ifstream layout(source.parent_path() / "layout.glayout", std::ios::binary);
  layout.exceptions(std::ios::failbit | std::ios::badbit);
  auto integer = [&](unsigned count) {
    uint64_t value = 0;
    for (unsigned i = 0; i < count; ++i)
      value |= uint64_t(static_cast<unsigned char>(layout.get())) << (i * 8);
    return value;
  };
  char magic[8];
  layout.read(magic, 8);
  if (std::string(magic, 8) != "ECOSDSP1" || integer(4) != 1 || integer(4) != 1)
    throw std::runtime_error("Invalid map layout binary");
  const auto metadata = integer(4);
  if (integer(4) != 32)
    throw std::runtime_error("Invalid layout cell size");
  const auto count = integer(8);
  integer(8);
  layout.seekg(40 + metadata);
  Writer output(destination,
                {{"kind", "map"},
                 {"key", category + ":" + source.stem().string()},
                 {"label", source.stem().string()},
                 {"category", category},
                 {"rows", matrix.size()},
                 {"columns", matrix.front().size()},
                 {"coordinate_unit", "dbu"}},
                Writer::Encoding::kCells);
  for (uint64_t i = 0; i < count; ++i) {
    const auto row = integer(4), col = integer(4);
    std::array<int32_t, 4> bounds;
    for (auto& value : bounds)
      value = static_cast<int32_t>(integer(4));
    integer(8);
    if (row >= matrix.size() || col >= matrix.front().size())
      throw std::runtime_error("Map layout exceeds matrix");
    const auto& values = matrix[reverse_rows ? matrix.size() - 1 - row : row];
    if (values.size() != matrix.front().size())
      throw std::runtime_error("Ragged map matrix");
    if (std::isfinite(values[col]))
      output.cell(row, col, bounds, values[col]);
  }
  output.finish();
} catch (const std::exception& e) {
  std::fprintf(stderr, "Map display export failed: %s\n", e.what());
} catch (...) {
  std::fputs("Map display export failed\n", stderr);
}

void writeEGRMapDisplay(const std::string& csv_path, const std::string& gcell_info_path, const std::vector<std::vector<double>>& matrix)
try {
  if (matrix.empty() || matrix.front().empty())
    return;
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path gcell_path(gcell_info_path);
  if (!fs::is_regular_file(gcell_path, ec)) {
    return;
  }
  const auto map_dir_path = fs::path(csv_path).parent_path();
  const auto map_dir = map_dir_path.string();
  const int32_t cols = static_cast<int32_t>(matrix.front().size());
  const int32_t rows = static_cast<int32_t>(matrix.size());
  const bool emit_csv = isMapLayoutCsvEnabled();

  struct EgrLayoutCache
  {
    std::string map_dir;
    std::string gcell_path;
    fs::file_time_type gcell_mtime{};
    uintmax_t gcell_size = 0;
    int32_t cols = 0;
    int32_t rows = 0;
    bool emit_csv = false;
    bool valid = false;
  };
  static std::mutex cache_mutex;
  static EgrLayoutCache cache;

  const auto gcell_mtime = fs::last_write_time(gcell_path, ec);
  const auto gcell_size = fs::file_size(gcell_path, ec);
  bool layout_ready = false;
  if (!ec) {
    const auto glayout_path = map_dir_path / "layout.glayout";
    const auto csv_layout_path = map_dir_path / "layout.csv";
    std::lock_guard<std::mutex> guard(cache_mutex);
    if (cache.valid && cache.map_dir == map_dir && cache.gcell_path == gcell_info_path && cache.gcell_mtime == gcell_mtime
        && cache.gcell_size == gcell_size && cache.cols == cols && cache.rows == rows && cache.emit_csv == emit_csv
        && fs::is_regular_file(glayout_path, ec) && (!emit_csv || fs::is_regular_file(csv_layout_path, ec))) {
      layout_ready = true;
    }
  }
  if (!layout_ready) {
    layout_ready = writeEGRLayoutCsv(map_dir, gcell_info_path, cols, rows);
    if (layout_ready && !ec) {
      std::lock_guard<std::mutex> guard(cache_mutex);
      cache = EgrLayoutCache{map_dir, gcell_info_path, gcell_mtime, gcell_size, cols, rows, emit_csv, true};
    }
  }
  if (layout_ready) {
    writeMapDisplay(csv_path, matrix, false);
  }
} catch (const std::exception& e) {
  std::fprintf(stderr, "Map layout export failed: %s\n", e.what());
} catch (...) {
  std::fputs("Map layout export failed\n", stderr);
}

bool writeMapLayoutCsv(const std::string& map_dir, int32_t grid_cols, int32_t grid_rows, int32_t grid_size, int32_t lx, int32_t ly,
                       int32_t ux, int32_t uy)
try {
  if (map_dir.empty() || grid_cols <= 0 || grid_rows <= 0 || grid_size <= 0 || lx >= ux || ly >= uy) {
    return false;
  }

  std::vector<MapLayoutCell> cells;
  cells.reserve(static_cast<size_t>(grid_cols) * static_cast<size_t>(grid_rows));
  for (int32_t pixel_row = 0; pixel_row < grid_rows; ++pixel_row) {
    int32_t grid_row = grid_rows - 1 - pixel_row;
    for (int32_t grid_col = 0; grid_col < grid_cols; ++grid_col) {
      int32_t grid_lx = lx + grid_col * grid_size;
      int32_t grid_ly = ly + grid_row * grid_size;
      int32_t grid_ux = std::min(lx + (grid_col + 1) * grid_size, ux);
      int32_t grid_uy = std::min(ly + (grid_row + 1) * grid_size, uy);
      cells.push_back({pixel_row, grid_col, grid_col, grid_row, grid_lx, grid_ly, grid_ux, grid_uy});
    }
  }

  return writeCells(map_dir, cells);
} catch (const std::exception& e) {
  std::fprintf(stderr, "Map layout export failed: %s\n", e.what());
  return false;
} catch (...) {
  std::fputs("Map layout export failed\n", stderr);
  return false;
}

bool writeMapLayoutCsv(const std::string& map_dir, const std::vector<MapLayoutCell>& cells)
{
  return writeCells(map_dir, cells);
}

bool writeEGRLayoutCsv(const std::string& map_dir, const std::string& gcell_info_path, int32_t matrix_cols, int32_t matrix_rows)
try {
  if (matrix_cols <= 0 || matrix_rows <= 0) {
    return false;
  }
  std::ifstream gcell_file(gcell_info_path);
  if (!gcell_file.is_open()) {
    return false;
  }

  std::vector<MapLayoutCell> cells;
  std::string line;
  while (std::getline(gcell_file, line)) {
    std::istringstream input(line);
    std::array<int32_t, 6> row{};
    if (!std::ranges::all_of(row,
                             [&](int32_t& coordinate) {
                               std::string field;
                               return std::getline(input, field, ',') && parseCoordinate(field, coordinate);
                             })
        || !input.eof()) {
      continue;
    }
    const int32_t grid_x = row[0];
    const int32_t grid_y = row[1];
    if (grid_x < 0 || grid_x >= matrix_cols || grid_y < 0 || grid_y >= matrix_rows || row[2] > row[4] || row[3] > row[5]) {
      continue;
    }
    cells.push_back({matrix_rows - 1 - grid_y, grid_x, grid_x, grid_y, row[2], row[3], row[4], row[5]});
  }
  return !gcell_file.bad() && writeCells(map_dir, cells);
} catch (const std::exception& e) {
  std::fprintf(stderr, "EGR layout export failed: %s\n", e.what());
  return false;
} catch (...) {
  return false;
}

}  // namespace ieval

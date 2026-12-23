// SPDX-License-Identifier: MulanPSL-2.0
#include "GdsMasterReader.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gdstk/clipper_tools.hpp>
#include <gdstk/gdstk.hpp>

namespace iemir {
namespace {

struct MappedLayerInfo
{
  std::string layer_name;
  bool is_via = false;
};

struct MasterSpec
{
  int32_t width = 0;
  int32_t height = 0;
  int32_t origin_x = 0;
  int32_t origin_y = 0;
};

struct GdsLibraryGuard
{
  gdstk::Library lib{};
  ~GdsLibraryGuard() { lib.free_all(); }
};

struct GdsInfoGuard
{
  gdstk::LibraryInfo info{};
  ~GdsInfoGuard() { info.clear(); }
};

struct PolygonArrayGuard
{
  gdstk::Array<gdstk::Polygon*> polys{};
  ~PolygonArrayGuard()
  {
    for (uint64_t i = 0; i < polys.count; ++i) {
      if (polys[i] != nullptr) {
        polys[i]->clear();
        gdstk::free_allocation(polys[i]);
      }
    }
    polys.clear();
  }
};

struct TagSetGuard
{
  gdstk::Set<gdstk::Tag> tags{};
  ~TagSetGuard() { tags.clear(); }
};

std::string gdsErrorName(gdstk::ErrorCode code)
{
  switch (code) {
    case gdstk::ErrorCode::NoError:
      return "NoError";
    case gdstk::ErrorCode::InputFileOpenError:
      return "InputFileOpenError";
    case gdstk::ErrorCode::InputFileError:
      return "InputFileError";
    case gdstk::ErrorCode::FileError:
      return "FileError";
    case gdstk::ErrorCode::BooleanError:
      return "BooleanError";
    case gdstk::ErrorCode::MissingReference:
      return "MissingReference";
    default:
      return "ErrorCode(" + std::to_string(static_cast<int>(code)) + ")";
  }
}

std::string toUpperAscii(const std::string& value)
{
  std::string out = value;
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  return out;
}

bool parseUint16(const std::string& token, uint32_t& out)
{
  if (token.empty() || token[0] == '-') {
    return false;
  }
  try {
    std::size_t parsed = 0;
    const unsigned long long val = std::stoull(token, &parsed, 10);
    if (parsed != token.size() || val > 65535ULL) {
      return false;
    }
    out = static_cast<uint32_t>(val);
    return true;
  } catch (...) {
    return false;
  }
}

// Strict exact-"drawing" layer map loader: never falls back to "ALL" or non-drawing purposes.
std::unordered_map<std::string, gdstk::Tag> loadExactDrawingLayerMap(const std::filesystem::path& path)
{
  std::ifstream input(path);
  if (!input.is_open()) {
    throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Cannot open GDS layer map: '" + path.string() + "'");
  }

  std::unordered_map<std::string, gdstk::Tag> drawing_entries;
  std::string line;
  std::size_t line_number = 0;
  while (std::getline(input, line)) {
    ++line_number;
    if (const auto comment = line.find('#'); comment != std::string::npos) {
      line.erase(comment);
    }
    std::istringstream stream(line);
    std::vector<std::string> fields;
    for (std::string tok; stream >> tok;) {
      fields.push_back(std::move(tok));
    }
    if (fields.empty()) {
      continue;
    }
    if (fields.size() != 4) {
      throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Expected 4 columns at line " + std::to_string(line_number)
                               + " in '" + path.string() + "'");
    }
    uint32_t gds_layer = 0;
    uint32_t gds_dtype = 0;
    if (!parseUint16(fields[2], gds_layer) || !parseUint16(fields[3], gds_dtype)) {
      throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Invalid GDS layer/datatype at line " + std::to_string(line_number)
                               + " in '" + path.string() + "'");
    }

    // Parse comma-separated purpose list (rejecting :MASK: qualified entries as exact unmasked drawing).
    const std::string layer_key = toUpperAscii(fields[0]);
    const std::string purpose_field = toUpperAscii(fields[1]);
    if (purpose_field.find(":MASK:") != std::string::npos) {
      continue;
    }
    bool has_drawing = false;
    std::size_t begin = 0;
    while (begin <= purpose_field.size()) {
      const std::size_t comma = purpose_field.find(',', begin);
      const std::string purpose = purpose_field.substr(begin, comma == std::string::npos ? std::string::npos : comma - begin);
      if (purpose == "DRAWING") {
        has_drawing = true;
        break;
      }
      if (comma == std::string::npos) {
        break;
      }
      begin = comma + 1;
    }
    if (!has_drawing) {
      continue;
    }

    const gdstk::Tag tag = gdstk::make_tag(gds_layer, gds_dtype);
    auto [it, inserted] = drawing_entries.emplace(layer_key, tag);
    if (!inserted && it->second != tag) {
      throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Conflicting 'drawing' mapping for layer '" + fields[0]
                               + "' at line " + std::to_string(line_number) + " in '" + path.string() + "'");
    }
  }
  if (input.bad()) {
    throw std::runtime_error("[GDS_LAYER_MAP_ERROR] I/O error while reading GDS layer map: '" + path.string() + "'");
  }
  return drawing_entries;
}

std::unordered_map<gdstk::Tag, MappedLayerInfo> buildTagTable(const Design& design, const Technology& technology,
                                                              const std::filesystem::path& gds_layer_map)
{
  if (gds_layer_map.empty()) {
    throw std::invalid_argument("[GDS_LAYER_MAP_ERROR] gds_layer_map is required when gds_files is provided");
  }
  const auto drawing_entries = loadExactDrawingLayerMap(gds_layer_map);

  std::unordered_map<gdstk::Tag, MappedLayerInfo> tag_table;
  std::set<std::string> mapped_metals;

  auto registerLayer = [&](const std::string& layer_name, bool is_via) {
    const auto found = drawing_entries.find(toUpperAscii(layer_name));
    if (found == drawing_entries.end()) {
      throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Missing exact 'drawing' GDS layer mapping for "
                               + std::string(is_via ? "via" : "metal") + " layer '" + layer_name + "' in '"
                               + gds_layer_map.string() + "'");
    }
    const gdstk::Tag tag = found->second;
    auto [it, inserted] = tag_table.emplace(tag, MappedLayerInfo{layer_name, is_via});
    if (!inserted) {
      throw std::runtime_error("[GDS_LAYER_MAP_ERROR] Ambiguous GDS tag (" + std::to_string(gdstk::get_layer(tag)) + ", "
                               + std::to_string(gdstk::get_type(tag)) + ") mapped to both '" + it->second.layer_name
                               + "' and '" + layer_name + "' in '" + gds_layer_map.string() + "'");
    }
  };

  for (const auto& [layer_id, layer_name] : design.layer_names) {
    if (technology.findMetal(layer_name) == nullptr) {
      continue;
    }
    if (mapped_metals.insert(layer_name).second) {
      registerLayer(layer_name, false);
    }
  }
  if (mapped_metals.empty()) {
    throw std::runtime_error("[GDS_LAYER_MAP_ERROR] No routing metal layers matched both design and technology");
  }

  for (const auto& [via_name, rule] : technology.viaRules()) {
    std::string lower = rule.lower_layer;
    std::string upper = rule.upper_layer;
    if (lower.empty() || upper.empty()) {
      if (const auto stack_it = design.cut_layer_stack.find(via_name); stack_it != design.cut_layer_stack.end()) {
        if (lower.empty()) {
          lower = stack_it->second.lower_layer;
        }
        if (upper.empty()) {
          upper = stack_it->second.upper_layer;
        }
      }
    }
    if (!mapped_metals.contains(lower) || !mapped_metals.contains(upper)) {
      continue;
    }
    registerLayer(via_name, true);
  }

  return tag_table;
}

void validateCellReferences(const gdstk::Cell* cell, const std::string& root_master,
                            const std::filesystem::path& gds_path,
                            const std::unordered_set<std::string>& duplicate_cells_in_file,
                            std::unordered_set<const gdstk::Cell*>& active,
                            std::unordered_set<const gdstk::Cell*>& visited)
{
  if (cell == nullptr) {
    throw std::runtime_error("[GDS_UNRESOLVED_REF] Null cell reference in master '" + root_master + "' ("
                             + gds_path.string() + ")");
  }
  if (visited.contains(cell)) {
    return;
  }
  if (cell->name != nullptr && duplicate_cells_in_file.contains(cell->name)) {
    throw std::runtime_error("[GDS_DUPLICATE_MASTER] Referenced cell '" + std::string(cell->name)
                             + "' inside IO master '" + root_master + "' is defined multiple times in GDS library '"
                             + gds_path.string() + "'");
  }
  if (!active.insert(cell).second) {
    throw std::runtime_error("[GDS_UNRESOLVED_REF] Cyclic cell reference involving '"
                             + std::string(cell->name ? cell->name : "<unnamed>") + "' in master '" + root_master
                             + "' (" + gds_path.string() + ")");
  }
  for (uint64_t i = 0; i < cell->reference_array.count; ++i) {
    const gdstk::Reference* ref = cell->reference_array[i];
    if (ref == nullptr) {
      continue;
    }
    if (ref->type == gdstk::ReferenceType::Name) {
      throw std::runtime_error("[GDS_UNRESOLVED_REF] Unresolved cell reference '"
                               + std::string(ref->name ? ref->name : "<unnamed>") + "' inside IO master '"
                               + root_master + "' in '" + gds_path.string() + "'");
    }
    if (ref->type == gdstk::ReferenceType::RawCell) {
      throw std::runtime_error("[GDS_UNRESOLVED_REF] Unsupported RawCell reference inside IO master '" + root_master
                               + "' in '" + gds_path.string() + "'");
    }
    if (ref->cell == nullptr) {
      throw std::runtime_error("[GDS_UNRESOLVED_REF] Missing target cell reference inside IO master '" + root_master
                               + "' in '" + gds_path.string() + "'");
    }
    validateCellReferences(ref->cell, root_master, gds_path, duplicate_cells_in_file, active, visited);
  }
  active.erase(cell);
  visited.insert(cell);
}

int32_t toDbuChecked(double um_val, int32_t micron_dbu, int32_t origin_shift, const std::string& master_name)
{
  const double scaled = std::round(um_val * static_cast<double>(micron_dbu)) + static_cast<double>(origin_shift);
  if (!std::isfinite(scaled) || scaled < std::numeric_limits<int32_t>::min()
      || scaled > std::numeric_limits<int32_t>::max()) {
    throw std::runtime_error("GDS coordinate out of 32-bit DBU range in master '" + master_name + "'");
  }
  return static_cast<int32_t>(scaled);
}

bool convertMergedPolygon(const gdstk::Polygon& poly, int32_t micron_dbu, const MasterSpec& spec,
                          const std::string& master_name, Polygon2D& out)
{
  const uint64_t n = poly.point_array.count;
  if (n < 3) {
    return false;
  }
  std::vector<Point> pts;
  pts.reserve(static_cast<std::size_t>(n));
  for (uint64_t i = 0; i < n; ++i) {
    const Point p{
        toDbuChecked(poly.point_array[i].x, micron_dbu, spec.origin_x, master_name),
        toDbuChecked(poly.point_array[i].y, micron_dbu, spec.origin_y, master_name),
    };
    if (pts.empty() || pts.back() != p) {
      pts.push_back(p);
    }
  }
  while (pts.size() >= 2 && pts.front() == pts.back()) {
    pts.pop_back();
  }
  if (pts.size() < 3) {
    return false;
  }

  int64_t area2 = 0;
  for (std::size_t i = 0; i < pts.size(); ++i) {
    const Point& a = pts[i];
    const Point& b = pts[(i + 1) % pts.size()];
    area2 += static_cast<int64_t>(a.x) * static_cast<int64_t>(b.y)
             - static_cast<int64_t>(b.x) * static_cast<int64_t>(a.y);
  }
  if (area2 == 0) {
    return false;
  }
  out.vertices = std::move(pts);
  return true;
}

bool convertViaCut(const gdstk::Polygon& poly, int32_t micron_dbu, const MasterSpec& spec,
                   const std::string& master_name, RawViaCut& out)
{
  const uint64_t n = poly.point_array.count;
  if (n < 3) {
    return false;
  }
  int32_t min_x = std::numeric_limits<int32_t>::max();
  int32_t min_y = std::numeric_limits<int32_t>::max();
  int32_t max_x = std::numeric_limits<int32_t>::min();
  int32_t max_y = std::numeric_limits<int32_t>::min();
  for (uint64_t i = 0; i < n; ++i) {
    const int32_t x = toDbuChecked(poly.point_array[i].x, micron_dbu, spec.origin_x, master_name);
    const int32_t y = toDbuChecked(poly.point_array[i].y, micron_dbu, spec.origin_y, master_name);
    min_x = std::min(min_x, x);
    min_y = std::min(min_y, y);
    max_x = std::max(max_x, x);
    max_y = std::max(max_y, y);
  }
  if (max_x <= min_x || max_y <= min_y) {
    return false;
  }
  const double area = std::abs(poly.signed_area());
  if (!std::isfinite(area) || area <= 0.0) {
    return false;
  }
  out.box = Rect{min_x, min_y, max_x, max_y};
  out.center = Point{
      static_cast<int32_t>((static_cast<int64_t>(min_x) + static_cast<int64_t>(max_x)) / 2),
      static_cast<int32_t>((static_cast<int64_t>(min_y) + static_cast<int64_t>(max_y)) / 2),
  };
  out.area_um2 = area;
  return true;
}

}  // namespace

std::map<std::string, RawMasterGeometry> extractMasterGeometries(const Design& design, const Technology& technology,
                                                                 const std::vector<std::filesystem::path>& gds_files,
                                                                 const std::filesystem::path& gds_layer_map)
{
  std::map<std::string, RawMasterGeometry> result;
  if (gds_files.empty() || design.io_instances.empty()) {
    return result;
  }

  // 1. Collect unique required IO masters and verify consistent LEF dimensions.
  std::map<std::string, MasterSpec> required_masters;
  for (const auto& inst : design.io_instances) {
    if (inst.master_name.empty()) {
      continue;
    }
    const MasterSpec spec{inst.master_width, inst.master_height, inst.master_origin_x, inst.master_origin_y};
    auto [it, inserted] = required_masters.emplace(inst.master_name, spec);
    if (!inserted
        && (it->second.width != spec.width || it->second.height != spec.height || it->second.origin_x != spec.origin_x
            || it->second.origin_y != spec.origin_y)) {
      throw std::runtime_error("Inconsistent LEF geometry for IO master '" + inst.master_name + "'");
    }
  }
  if (required_masters.empty()) {
    return result;
  }

  // 2. Build strict exact-"drawing" inverse tag table from layermap + technology.
  const auto tag_table = buildTagTable(design, technology, gds_layer_map);

  // 3. Canonicalize & deduplicate GDS file paths, then index cell names via gds_info.
  std::vector<std::filesystem::path> unique_gds;
  std::set<std::filesystem::path> seen_paths;
  for (const auto& raw_path : gds_files) {
    const auto canonical = std::filesystem::weakly_canonical(std::filesystem::absolute(raw_path));
    if (!std::filesystem::is_regular_file(canonical)) {
      throw std::runtime_error("[GDS_FILE_ERROR] Cannot read GDS library: " + raw_path.string());
    }
    if (seen_paths.insert(canonical).second) {
      unique_gds.push_back(canonical);
    }
  }

  std::map<std::string, std::vector<std::filesystem::path>> master_to_files;
  std::map<std::filesystem::path, std::unordered_set<std::string>> duplicates_per_file;
  for (const auto& gds_path : unique_gds) {
    GdsInfoGuard info_guard;
    const gdstk::ErrorCode err = gdstk::gds_info(gds_path.c_str(), info_guard.info);
    if (err != gdstk::ErrorCode::NoError) {
      throw std::runtime_error("[GDS_FILE_ERROR] Failed to inspect GDS library '" + gds_path.string() + "': "
                               + gdsErrorName(err));
    }
    std::unordered_set<std::string> cells_in_file;
    auto& dup_cells = duplicates_per_file[gds_path];
    for (uint64_t i = 0; i < info_guard.info.cell_names.count; ++i) {
      if (info_guard.info.cell_names[i] == nullptr) {
        continue;
      }
      const std::string cell_name = info_guard.info.cell_names[i];
      if (!cells_in_file.insert(cell_name).second) {
        dup_cells.insert(cell_name);
        if (required_masters.contains(cell_name)) {
          throw std::runtime_error("[GDS_DUPLICATE_MASTER] IO master '" + cell_name
                                   + "' is defined multiple times within GDS library '" + gds_path.string() + "'");
        }
        continue;
      }
      if (required_masters.contains(cell_name)) {
        master_to_files[cell_name].push_back(gds_path);
      }
    }
  }

  // Validate every required IO master is defined in exactly one GDS library.
  std::map<std::filesystem::path, std::vector<std::string>> file_to_masters;
  for (const auto& [master_name, spec] : required_masters) {
    const auto it = master_to_files.find(master_name);
    if (it == master_to_files.end() || it->second.empty()) {
      throw std::runtime_error("[GDS_MASTER_MISSING] Required IO master '" + master_name
                               + "' was not found in any provided GDS library");
    }
    if (it->second.size() > 1) {
      std::ostringstream msg;
      msg << "[GDS_DUPLICATE_MASTER] Required IO master '" << master_name << "' is defined in " << it->second.size()
          << " distinct GDS libraries: ";
      for (std::size_t i = 0; i < it->second.size(); ++i) {
        if (i > 0) {
          msg << ", ";
        }
        msg << it->second[i].string();
      }
      throw std::runtime_error(msg.str());
    }
    file_to_masters[it->second.front()].push_back(master_name);
  }

  // 4. Build gdstk shape_tags filter for only the mapped conductor & via "drawing" tags.
  TagSetGuard tag_set_guard;
  for (const auto& [tag, unused] : tag_table) {
    tag_set_guard.tags.add(tag);
  }

  // 5. Read only GDS libraries that own at least one required IO master.
  const double merge_scaling = static_cast<double>(design.micron_dbu);
  for (const auto& [gds_path, masters] : file_to_masters) {
    gdstk::ErrorCode err = gdstk::ErrorCode::NoError;
    GdsLibraryGuard lib_guard;
    lib_guard.lib = gdstk::read_gds(gds_path.c_str(), 1.0e-6, 0.0, &tag_set_guard.tags, &err);
    // Allow MissingReference here so unused cells in a large PDK library do not fail
    // extraction; validateCellReferences() strictly rejects any unresolved or duplicate
    // reference reachable from a required IO master.
    if (err != gdstk::ErrorCode::NoError && err != gdstk::ErrorCode::MissingReference) {
      throw std::runtime_error("[GDS_FILE_ERROR] Failed to read GDS library '" + gds_path.string() + "': "
                               + gdsErrorName(err));
    }
    const auto& dup_cells = duplicates_per_file[gds_path];

    for (const std::string& master_name : masters) {
      const gdstk::Cell* cell = lib_guard.lib.get_cell(master_name.c_str());
      if (cell == nullptr) {
        throw std::runtime_error("[GDS_MASTER_MISSING] Indexed IO master '" + master_name
                                 + "' could not be loaded from '" + gds_path.string() + "'");
      }

      std::unordered_set<const gdstk::Cell*> active;
      std::unordered_set<const gdstk::Cell*> visited;
      validateCellReferences(cell, master_name, gds_path, dup_cells, active, visited);

      const MasterSpec& spec = required_masters.at(master_name);
      RawMasterGeometry raw;
      raw.master_name = master_name;
      raw.width = spec.width;
      raw.height = spec.height;

      PolygonArrayGuard flat_guard;
      cell->get_polygons(true /*apply_repetitions*/, true /*include_paths*/, -1 /*all depths*/, false /*filter*/, 0,
                         flat_guard.polys);

      std::map<std::string, std::vector<gdstk::Polygon*>> metal_buckets;
      for (uint64_t i = 0; i < flat_guard.polys.count; ++i) {
        gdstk::Polygon* poly = flat_guard.polys[i];
        if (poly == nullptr) {
          continue;
        }
        const auto tag_it = tag_table.find(poly->tag);
        if (tag_it == tag_table.end()) {
          continue;
        }
        if (tag_it->second.is_via) {
          RawViaCut cut;
          if (convertViaCut(*poly, design.micron_dbu, spec, master_name, cut)) {
            raw.via_cuts[tag_it->second.layer_name].push_back(cut);
          }
        } else {
          metal_buckets[tag_it->second.layer_name].push_back(poly);
        }
      }

      for (const auto& [layer_name, bucket] : metal_buckets) {
        if (bucket.empty()) {
          continue;
        }
        gdstk::Array<gdstk::Polygon*> input{};
        input.count = bucket.size();
        input.capacity = bucket.size();
        input.items = const_cast<gdstk::Polygon**>(bucket.data());

        PolygonArrayGuard merged_guard;
        const gdstk::ErrorCode merge_err = gdstk::merge(input, merge_scaling, merged_guard.polys);
        if (merge_err != gdstk::ErrorCode::NoError) {
          throw std::runtime_error("[GDS_GEOMETRY_ERROR] Failed to merge metal polygons on layer '" + layer_name
                                   + "' of IO master '" + master_name + "': " + gdsErrorName(merge_err));
        }

        auto& out_polys = raw.metal_polygons[layer_name];
        out_polys.reserve(static_cast<std::size_t>(merged_guard.polys.count));
        for (uint64_t i = 0; i < merged_guard.polys.count; ++i) {
          if (merged_guard.polys[i] == nullptr) {
            continue;
          }
          Polygon2D converted;
          if (convertMergedPolygon(*merged_guard.polys[i], design.micron_dbu, spec, master_name, converted)) {
            out_polys.push_back(std::move(converted));
          }
        }
      }

      result.emplace(master_name, std::move(raw));
    }
  }

  return result;
}

}  // namespace iemir

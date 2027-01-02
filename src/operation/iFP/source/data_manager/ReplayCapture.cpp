#include "ReplayCapture.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>

#include "DataManager.hpp"
#include "ReplayShapeKey.h"
#include "ReplayTiming.h"
#include "json.hpp"

namespace ifp {
namespace {
std::mutex capture_mutex;
std::string directory;
std::string offset_setting;
std::string producer;
std::chrono::steady_clock::time_point started;
int64_t offset = 0;
uint64_t sequence = 0;
uint64_t generation = 0;
using Json = nlohmann::json;
template <typename Rect>
Json bounds(const Rect& rect)
{
  return {rect.get_ll_x(), rect.get_ll_y(), rect.get_ur_x(), rect.get_ur_y()};
}
void failure(const char* message) noexcept
{
  try {
    std::fprintf(stderr, "iFP replay capture failed: %s\n", message);
    if (const auto* path = std::getenv("ECC_REPLAY_CAPTURE_DIR"); path && *path)
      std::ofstream(std::filesystem::path(path) / "error.json") << "{\"error\":\"iFP capture failed\"}";
  } catch (...) {
  }
}
void clearCapture()
{
  directory.clear();
  producer.clear();
  offset_setting.clear();
  sequence = 0;
  offset = 0;
}

void startCapture(const char* path, std::string_view setting)
{
  std::string next_directory(path);
  std::filesystem::create_directories(next_directory);
  started = std::chrono::steady_clock::now();
  producer = "ifp-" + std::to_string(started.time_since_epoch().count()) + "-" + std::to_string(generation++);
  offset_setting = setting;
  offset = ecc::replay::captureOffset(setting);
  sequence = 0;
  directory.swap(next_directory);
}
}  // namespace

void beginReplayCapture() noexcept
{
  std::lock_guard lock(capture_mutex);
  clearCapture();
  if (ecc::replay::isReplayDisabled())
    return;
  const auto* path = std::getenv("ECC_REPLAY_CAPTURE_DIR");
  if (!path || !*path)
    return;
  try {
    startCapture(path, ecc::replay::captureOffsetSetting());
  } catch (const std::exception& e) {
    failure(e.what());
    clearCapture();
  } catch (...) {
    failure("initialization failed");
    clearCapture();
  }
}

void captureReplay(std::string_view phase, std::string_view subflow, std::string_view domain)
{
  std::lock_guard lock(capture_mutex);
  if (ecc::replay::isReplayDisabled()) {
    clearCapture();
    return;
  }
  const auto* path = std::getenv("ECC_REPLAY_CAPTURE_DIR");
  if (!path || !*path) {
    clearCapture();
    return;
  }
  if (directory.empty())
    return;
  try {
    const auto setting = ecc::replay::captureOffsetSetting();
    if (path != directory || setting != offset_setting)
      startCapture(path, setting);
    const auto elapsed = ecc::replay::captureElapsed(started, offset);
    auto& db = FPDM.getDatabase();
    Json objects = Json::object();
    auto put = [&](const std::string& id, const std::string& kind, Json bbox, const std::string& layer = "", const std::string& name = "") {
      if (bbox[2].get<int64_t>() <= bbox[0].get<int64_t>() || bbox[3].get<int64_t>() <= bbox[1].get<int64_t>())
        return;
      objects[id] = {{"kind", kind}, {"bbox", bbox}, {"layer", layer}, {"name", name.empty() ? id : name}};
    };
    put("die", "die", bounds(db.get_die()));
    put("core", "core", bounds(db.get_core()));
    ecc::replay::ShapeKeys keys;
    for (const auto& row : db.get_row_list()) {
      const auto rect = bounds(row);
      put(keys.next("row:", Json{row.get_name(), rect}.dump()), "row", rect, "", row.get_name());
    }
    for (const auto& inst : db.get_instance_list()) {
      if (inst.is_delete_instance())
        continue;
      const auto id = "inst:" + inst.get_name();
      auto rect = bounds(inst.get_bounding_rect());
      // Newly placed physical cells have coordinates and master dimensions;
      // their cached bounding rectangle is populated only during writeback.
      if (inst.is_new_instance()) {
        auto width = inst.get_width(), height = inst.get_height();
        const auto orient = inst.get_orient();
        if (orient == PlacementOrientation::kE || orient == PlacementOrientation::kW || orient == PlacementOrientation::kFE
            || orient == PlacementOrientation::kFW) {
          std::swap(width, height);
        }
        rect = {inst.get_x(), inst.get_y(), inst.get_x() + width, inst.get_y() + height};
      }
      // Full frames must retain unplaced instances so they are not interpreted as deletions.
      if (!inst.get_placed()) {
        rect = {0, 0, 0, 0};
      }
      objects[id]
          = {{"kind", inst.get_macro() ? "macro" : "instance"}, {"bbox", rect}, {"layer", ""}, {"name", inst.get_name()}, {"placed", inst.get_placed()}};
      objects[id]["master"] = inst.get_master_name();
      objects[id]["orient"] = static_cast<int>(inst.get_orient());
      objects[id]["fixed"] = inst.get_fixed();
      if (inst.get_macro() && inst.get_placed()) {
        put("halo:" + inst.get_name(), "halo", bounds(inst.get_placement_halo_rect()), "", inst.get_name());
      }
    }
    // Newly generated ports are relative to their pin/port anchor.
    for (auto& pin : db.get_io_pin_list()) {
      if (!pin.get_placed() && !pin.get_fixed())
        continue;
      size_t port_id = 0;
      if (pin.get_new_port_list().empty()) {
        for (const auto& port : pin.get_port_list())
          put("pin:" + pin.get_name() + ":" + std::to_string(port_id++), "pin", bounds(port), port.get_layer_name(), pin.get_name());
        continue;
      }
      for (auto& port : pin.get_new_port_list()) {
        const auto x = port.get_placed() ? port.get_x() : pin.get_x();
        const auto y = port.get_placed() ? port.get_y() : pin.get_y();
        put("pin:" + pin.get_name() + ":" + std::to_string(port_id++), "pin",
            {port.get_ll_x() + x, port.get_ll_y() + y, port.get_ur_x() + x, port.get_ur_y() + y}, port.get_layer_name(), pin.get_name());
      }
    }
    for (const auto& segment : db.get_pg_segment_list()) {
      // PG via envelopes are explicitly bounds, not individual cut polygons.
      Json rect = bounds(segment);
      std::string layer = segment.get_layer_name();
      if (segment.get_type() == PGSegmentType::kVia) {
        for (const auto* candidate : {&segment.get_cut_layer_name(), &segment.get_bottom_layer_name(), &segment.get_top_layer_name()}) {
          if (!candidate->empty()) {
            layer = *candidate;
            break;
          }
        }
        const int64_t x = segment.get_start_x(), y = segment.get_start_y();
        rect = {x - segment.get_via_width() / 2, y - segment.get_via_height() / 2, x + segment.get_via_width() / 2, y + segment.get_via_height() / 2};
      }
      auto key = keys.next("pg:", Json{segment.get_net_name(), layer, rect}.dump());
      put(key, "pdn", rect, layer, segment.get_net_name());
    }
    const char* step = std::getenv("ECC_REPLAY_STEP");
    const std::string step_name = step ? step : "";
    const bool post_floorplan = step_name == "post_floorplan" || step_name == "postFloorplan";
    const std::string_view stage = post_floorplan && subflow == "init floorplan" ? "create tracks" : subflow;
    Json frame = {{"sequence", sequence},   {"producer", producer}, {"scope", "full"},
                  {"elapsed_ns", elapsed},  {"phase", phase},       {"subflow", stage},
                  {"state_domain", domain}, {"objects", objects},   {"metrics", {{"dbu_per_micron", db.get_micron_dbu()}, {"objects", objects.size()}}}};
    auto path = std::filesystem::path(directory) / (producer + "-" + std::to_string(sequence) + ".json");
    auto temp = path;
    temp += ".tmp";
    try {
      std::ofstream out(temp);
      out.exceptions(std::ios::failbit | std::ios::badbit);
      out << frame.dump();
      out.close();
      std::filesystem::rename(temp, path);
    } catch (...) {
      std::error_code ec;
      std::filesystem::remove(temp, ec);
      throw;
    }
    ++sequence;
  } catch (const std::exception& e) {
    failure(e.what());
  } catch (...) {
    failure("unknown capture failure");
  }
}

void endReplayCapture() noexcept
{
  std::lock_guard lock(capture_mutex);
  clearCapture();
}
}  // namespace ifp

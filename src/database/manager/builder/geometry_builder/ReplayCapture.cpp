#include "ReplayCapture.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>

#include "GeometryBuilder.h"
#include "GeometryStore.h"
#include "IdbDesign.h"
#include "IdbLayout.h"
#include "ReplayRoutingDelta.h"
#include "ReplayShapeKey.h"
#include "ReplayTiming.h"

namespace ecc::replay {
using Json = nlohmann::json;

namespace {
struct CaptureState
{
  std::mutex mutex;
  std::string directory, producer, offset_setting;
  RoutingDelta routing_delta;
  uint64_t sequence = 0;
  uint64_t generation = 0;
  std::chrono::steady_clock::time_point started;
  int64_t offset = 0;

  void clear()
  {
    directory.clear();
    producer.clear();
    offset_setting.clear();
    routing_delta.reset();
    sequence = 0;
    offset = 0;
  }
};

CaptureState& captureState()
{
  static CaptureState state;
  return state;
}
}  // namespace

void reset() noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
    state.clear();
  } catch (...) {
    failure("could not reset capture state");
  }
}

bool enabled() noexcept
{
  if (isReplayDisabled()) {
    reset();
    return false;
  }
  const auto* path = std::getenv("ECC_REPLAY_CAPTURE_DIR");
  if (path && *path)
    return true;
  reset();
  return false;
}

void failure(const char* message) noexcept
{
  try {
    std::cerr << "Replay capture failed: " << message << '\n';
    if (const char* dir_env = std::getenv("ECC_REPLAY_CAPTURE_DIR"); dir_env && *dir_env)
      std::ofstream(std::filesystem::path(dir_env) / "error.json") << "{\"error\":\"native capture failed\"}";
  } catch (...) {
  }
}

Json instance(idb::IdbInstance& inst)
{
  auto* b = inst.get_bounding_box();
  Json pins = Json::object();
  auto* master = inst.get_cell_master();
  if (inst.get_pin_list())
    for (auto* pin : inst.get_pin_list()->get_pin_list()) {
      if (!pin || !pin->get_average_coordinate())
        continue;
      auto* coordinate = pin->get_average_coordinate();
      pins[pin->get_pin_name()] = {{"net", pin->get_net_name()}, {"position", {coordinate->get_x(), coordinate->get_y()}}};
    }
  return {{"kind", master && master->is_block() ? "macro" : "instance"},
          {"name", inst.get_name()},
          {"master", master ? master->get_name() : ""},
          {"bbox", b ? Json{b->get_low_x(), b->get_low_y(), b->get_high_x(), b->get_high_y()} : Json{0, 0, 0, 0}},
          {"orient", static_cast<int>(inst.get_orient())},
          {"fixed", inst.is_fixed()},
          {"placed", inst.is_placed() || inst.is_fixed() || inst.is_cover()},
          {"pins", pins}};
}

Json geometry(idb::IdbDesign& design, idb::IdbLayout& layout)
{
  using namespace ecc::geometry;
  GeometryStore store;
  GeometryBuilder().rebuild_from_design(design, layout, store);
  std::map<std::pair<OwnerType, OwnerId>, std::string> names;
  for (const auto& name : store.name_records()) {
    names[{name.owner_type, name.owner_id}]
        = std::string(reinterpret_cast<const char*>(store.name_payloads().data() + name.name_offset), name.name_size);
  }
  std::map<unsigned, std::string> layers;
  for (const auto& meta : GeometryBuilder().collect_layer_metadata(layout))
    layers[meta.layer_id] = meta.name;
  Json objects = Json::object();
  ecc::replay::ShapeKeys keys;
  for (const auto& shape : store.records()) {
    const auto& owner = store.owners()[shape.owner_index];
    if (owner.type == OwnerType::kInstancePinPortShape || owner.type == OwnerType::kObs || owner.type == OwnerType::kInstanceBBox)
      continue;
    OwnerType via_parent{};
    if (owner.type == OwnerType::kVia) {
      // GeometryBuilder encodes the parent owner type in the high byte.
      via_parent = static_cast<OwnerType>(owner.owner_id >> 56U);
      // Skip PDN (special-net) via arrays to avoid flooding replay frames with millions of power via cuts.
      if (via_parent == OwnerType::kSpecialWireSegment)
        continue;
    }
    const auto name = names[{owner.type, owner.owner_id}];
    auto kind = std::string(owner_type_label(owner.type));
    if (owner.type == OwnerType::kInstanceHalo)
      kind = "halo";
    if (owner.type == OwnerType::kIoPinPortShape || owner.type == OwnerType::kPinPortShape)
      kind = "pin";
    if (owner.type == OwnerType::kNetWireSegment)
      kind = "wire";
    if (owner.type == OwnerType::kSpecialWireSegment)
      kind = "pdn";
    if (owner.type == OwnerType::kVia)
      kind = "via";
    const auto& b = shape.bbox;
    Json object = {{"kind", kind},
                   {"name", name},
                   {"bbox", {b.lx, b.ly, b.hx, b.hy}},
                   {"layer", layers.count(shape.layer_id) ? layers.at(shape.layer_id) : std::to_string(shape.layer_id)}};
    if (owner.type == OwnerType::kVia) {
      object["net_kind"] = via_parent == OwnerType::kNetWireSegment ? "signal" : "pin";
    }
    if (shape.kind == ShapeKind::kLine && shape.payload_size == sizeof(LinePayload)) {
      LinePayload line;
      std::memcpy(&line, store.payloads().data() + shape.payload_offset, sizeof(line));
      object["segment"] = {{"begin", {line.begin.x, line.begin.y}}, {"end", {line.end.x, line.end.y}}, {"width", line.width}};
    }
    // Geometry identity preserves duplicate multiplicity without transient database IDs.
    std::string key;
    if (kind == "die" || kind == "core")
      key = kind;
    else if (kind == "halo")
      key = "halo:" + name;
    else
      key = keys.next("g:" + kind + ":", object.dump());
    objects[key] = std::move(object);
  }
  if (design.get_instance_list())
    for (auto* inst : design.get_instance_list()->get_instance_list())
      if (inst)
        objects["inst:" + inst->get_name()] = instance(*inst);
  return objects;
}

void sample(const std::string& phase, const std::string& subflow, Json objects, const std::string& scope, const std::string& domain,
            Json metrics, bool skip_unchanged_routing) noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
    if (isReplayDisabled()) {
      state.clear();
      return;
    }
    const auto* path_setting = std::getenv("ECC_REPLAY_CAPTURE_DIR");
    if (!path_setting || !*path_setting) {
      state.clear();
      return;
    }
    const std::string directory(path_setting);
    const auto setting = captureOffsetSetting();
    std::filesystem::create_directories(directory);
    if (directory != state.directory || setting != state.offset_setting) {
      state.clear();
      state.offset_setting = setting;
      state.offset = captureOffset(setting);
      state.started = std::chrono::steady_clock::now();
      state.producer = "ecc-tools-" + std::to_string(state.started.time_since_epoch().count()) + "-" + std::to_string(state.generation++);
      state.directory = directory;
    }
    const auto elapsed = captureElapsed(state.started, state.offset);
    Json frame = {{"sequence", state.sequence},   {"producer", state.producer}, {"elapsed_ns", elapsed}, {"phase", phase},
                  {"subflow", subflow},           {"state_domain", domain},     {"scope", scope},        {"objects", std::move(objects)},
                  {"metrics", std::move(metrics)}};
    auto next = state.routing_delta.prepare(frame);
    if (skip_unchanged_routing && frame.contains("remove") && frame.at("remove").empty() && frame.at("objects").empty())
      return;
    auto path = std::filesystem::path(state.directory) / (state.producer + "-" + std::to_string(state.sequence) + ".json");
    auto temp = path;
    temp += ".tmp";
    try {
      std::ofstream stream(temp);
      stream.exceptions(std::ios::failbit | std::ios::badbit);
      stream << frame.dump();
      stream.close();
      std::filesystem::rename(temp, path);
    } catch (...) {
      std::error_code ec;
      std::filesystem::remove(temp, ec);
      throw;
    }
    state.routing_delta.commit(next);
    ++state.sequence;
  } catch (const std::exception& e) {
    failure(e.what());
  } catch (...) {
    failure("unknown replay capture error");
  }
}

void database(idb::IdbDesign& design, idb::IdbLayout& layout, const std::string& phase, const std::string& subflow) noexcept
{
  if (!enabled())
    return;
  try {
    ecc::replay::sample(phase, subflow, geometry(design, layout), "full", "native_committed");
  } catch (const std::exception& error) {
    failure(error.what());
  } catch (...) {
    failure("unknown database capture error");
  }
}
}  // namespace ecc::replay

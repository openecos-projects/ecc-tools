#include "ReplayCapture.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <unordered_map>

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
  std::shared_ptr<void> active_routing_cache;
  std::string active_routing_producer;
  uint64_t routing_epoch = 1;
  uint64_t sequence = 0;
  uint64_t generation = 0;
  std::chrono::steady_clock::time_point started;
  int64_t offset = 0;

  void releaseRoutingCache()
  {
    active_routing_cache.reset();
    active_routing_producer.clear();
    ++routing_epoch;
  }

  void clear()
  {
    releaseRoutingCache();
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

bool ensureActiveSessionLocked(CaptureState& state)
{
  const auto* directory = std::getenv("ECC_REPLAY_CAPTURE_DIR");
  if (!directory || !*directory) {
    state.clear();
    return false;
  }
  const auto setting = captureOffsetSetting();
  if (directory != state.directory || setting != state.offset_setting) {
    state.clear();
    state.offset_setting = setting;
    state.offset = captureOffset(setting);
    state.started = std::chrono::steady_clock::now();
    state.producer = "ecc-tools-" + std::to_string(state.started.time_since_epoch().count()) + "-" + std::to_string(state.generation++);
    state.directory = directory;
  }
  std::filesystem::create_directories(state.directory);
  return true;
}

Json makeFrame(const CaptureState& state, const std::string& phase, const std::string& subflow, Json objects, const std::string& scope,
               const std::string& domain, Json metrics)
{
  Json frame = {{"sequence", state.sequence}, {"producer", state.producer}, {"elapsed_ns", captureElapsed(state.started, state.offset)},
                {"phase", phase}, {"subflow", subflow}, {"state_domain", domain}, {"scope", scope}};
  frame["objects"] = std::move(objects);
  frame["metrics"] = std::move(metrics);
  return frame;
}

void writeFrame(const CaptureState& state, const Json& frame)
{
  const auto path = std::filesystem::path(state.directory) / (state.producer + "-" + std::to_string(state.sequence) + ".json");
  auto temp = path;
  temp += ".tmp";
  try {
    char buffer[64 * 1024];
    std::ofstream stream;
    stream.rdbuf()->pubsetbuf(buffer, sizeof(buffer));
    stream.exceptions(std::ios::failbit | std::ios::badbit);
    stream.open(temp);
    stream << frame;
    stream.close();
    std::filesystem::rename(temp, path);
  } catch (...) {
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    throw;
  }
}
}  // namespace

RoutingSession routingSession(std::string_view producer) noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
    if (ensureActiveSessionLocked(state) && !producer.empty() && state.active_routing_producer == producer)
      return {state.routing_epoch, state.active_routing_cache};
  } catch (...) {
    failure("could not open routing session");
  }
  return {};
}

void invalidateRoutingCache() noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
    state.releaseRoutingCache();
    state.routing_delta.reset();
  } catch (...) {
    failure("could not invalidate routing cache");
  }
}

std::optional<uint64_t> commitRoutingSample(std::string_view producer, uint64_t expected_epoch, const std::string& phase,
                                            const std::string& subflow, Json objects, Json remove, const std::string& scope,
                                            const std::string& domain, Json metrics, bool skip_if_empty, std::shared_ptr<void> new_cache) noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
    if (!ensureActiveSessionLocked(state))
      return std::nullopt;
    if (producer.empty() || (scope != "routing" && scope != "patch")) {
      failure("invalid routing producer or scope");
      return std::nullopt;
    }
    if (scope == "patch") {
      if (!expected_epoch || expected_epoch != state.routing_epoch || state.active_routing_producer != producer) {
        failure("stale routing patch");
        return std::nullopt;
      }
      if (skip_if_empty && objects.empty() && remove.empty())
        return state.routing_epoch;
    }
    // Allocate before publication so switching producers cannot fail after rename.
    std::string tag(producer);
    auto frame = makeFrame(state, phase, subflow, std::move(objects), scope, domain, std::move(metrics));
    if (scope == "patch")
      frame["remove"] = std::move(remove);
    writeFrame(state, frame);
    state.routing_delta.reset();
    if (scope == "routing") {
      ++state.routing_epoch;
      state.active_routing_producer = std::move(tag);
      state.active_routing_cache = std::move(new_cache);
    } else if (new_cache) {
      state.active_routing_cache = std::move(new_cache);
    }
    ++state.sequence;
    return state.routing_epoch;
  } catch (const std::exception& e) {
    failure(e.what());
  } catch (...) {
    failure("unknown routing capture error");
  }
  return std::nullopt;
}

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
  std::unordered_map<OwnerIndexKey, std::string, OwnerIndexKeyHash> names;
  names.reserve(store.name_records().size());
  for (const auto& name : store.name_records()) {
    names[{name.owner_type, name.owner_id}]
        = std::string(reinterpret_cast<const char*>(store.name_payloads().data() + name.name_offset), name.name_size);
  }
  std::unordered_map<unsigned, std::string> layers;
  const auto metadata = GeometryBuilder().collect_layer_metadata(layout);
  layers.reserve(metadata.size());
  for (const auto& meta : metadata)
    layers[meta.layer_id] = meta.name;
  Json objects = Json::object();
  ecc::replay::ShapeKeys keys;
  keys.reserve(store.records().size());
  for (const auto& shape : store.records()) {
    const auto& owner = store.owners()[shape.owner_index];
    if (owner.type == OwnerType::kInstancePinPortShape || owner.type == OwnerType::kObs)
      continue;
    const auto& name = names[{owner.type, owner.owner_id}];
    auto kind = std::string(owner_type_label(owner.type));
    if (owner.type == OwnerType::kInstanceBBox)
      continue;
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
    const auto layer = layers.find(shape.layer_id);
    Json object = {{"kind", kind},
                   {"name", name},
                   {"bbox", {b.lx, b.ly, b.hx, b.hy}},
                   {"layer", layer != layers.end() ? layer->second : std::to_string(shape.layer_id)}};
    if (owner.type == OwnerType::kVia) {
      // GeometryBuilder encodes the parent owner type in the high byte.
      const auto parent = static_cast<OwnerType>(owner.owner_id >> 56U);
      object["net_kind"] = parent == OwnerType::kNetWireSegment ? "signal" : parent == OwnerType::kSpecialWireSegment ? "power" : "pin";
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
    if (!ensureActiveSessionLocked(state))
      return;
    auto frame = makeFrame(state, phase, subflow, std::move(objects), scope, domain, std::move(metrics));
    auto next = state.routing_delta.prepare(frame);
    if (skip_unchanged_routing && frame.contains("remove") && frame.at("remove").empty() && frame.at("objects").empty())
      return;
    writeFrame(state, frame);
    state.routing_delta.commit(next);
    state.releaseRoutingCache();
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

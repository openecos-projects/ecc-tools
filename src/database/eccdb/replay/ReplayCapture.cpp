#include "ReplayCapture.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>

#include "ReplayRoutingDelta.h"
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

void sample(const std::string& phase, const std::string& subflow, Json objects, const std::string& scope, const std::string& domain,
            Json metrics, bool skip_unchanged_routing) noexcept
{
  try {
    auto& state = captureState();
    std::lock_guard lock(state.mutex);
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

void database(const eccdb::PhysicalDesignService& service, const std::string& phase, const std::string& subflow) noexcept
{
  if (!enabled())
    return;
  try {
    ecc::replay::sample(phase, subflow, geometry(service), "full", "native_committed");
  } catch (const std::exception& error) {
    failure(error.what());
  } catch (...) {
    failure("unknown database capture error");
  }
}
}  // namespace ecc::replay

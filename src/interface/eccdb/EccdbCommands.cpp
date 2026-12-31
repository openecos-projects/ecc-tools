// SPDX-License-Identifier: MulanPSL-2.0
// Copyright (c) 2026 Peng Cheng Laboratory

#include "adapters/common/NativeStageMutex.h"
#include "adapters/common/ParallelLibertyLoader.h"
#include "EccdbCommands.h"

#include <algorithm>
#include <array>
#include <any>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cmath>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

#include <json.hpp>

#include "CTSAPI.hh"
#include "ClockTreeData.hpp"
#include "ClockTreePackBuilder.h"
#include "CtsEccdbAdapter.hh"
#include "DRCInterface.hpp"
#include "EMIRSession.hpp"
#include "FPInterface.hpp"
#include "Lib.hh"
#include "LibParserCpp.hh"
#include "LVSInterface.hpp"
#include "MJInterface.hpp"
#include "NetlistData.hpp"
#include "PWInterface.hpp"
#include "RCXInterface.hpp"
#include "RTInterface.hpp"
#include "STAInterface.hpp"
#include "StepReports.h"
#include "SpefParser.hh"
#include "VcdParser.hh"
#include "adapters/idrc/DRCInterfaceEccdb.h"
#include "adapters/iemir/EMIRInterfaceEccdb.h"
#include "adapters/ifp/FPInterfaceEccdb.h"
#include "adapters/ilvs/LVSInterfaceEccdb.h"
#include "adapters/imj/MJInterfaceEccdb.h"
#include "adapters/ipw/PWInterfaceEccdb.h"
#include "adapters/ircx/RCXInterfaceEccdb.h"
#include "adapters/irt/RTInterfaceEccdb.h"
#include "adapters/ista/STAInterfaceEccdb.h"
#include "context/DatabaseContext.h"
#include "database/Database.h"
#include "design/DesignStore.h"
#include "library/LibraryStore.h"
#include "import/verilog/VerilogNetlistImportService.h"
#include "tech/TechStore.h"
#include "utility/logger/NativeOperation.hpp"

namespace ecc::scripting {
namespace {

using Json = nlohmann::json;
using ConfigMap = std::map<std::string, std::any>;

[[nodiscard]] std::string lower(std::string value)
{
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char character) {
    return static_cast<char>(std::tolower(character));
  });
  return value;
}

[[nodiscard]] Json readJsonFile(const std::filesystem::path& path, const std::string_view purpose)
{
  if (path.empty()) {
    return Json::object();
  }
  std::ifstream input(path);
  if (!input) {
    throw ecos::diag::NativeArgumentError("artifact.missing", NativeOperation::nameOr("run_tool"),
                                          std::string{purpose} + " cannot open JSON file: " + path.string());
  }
  try {
    Json value;
    input >> value;
    if (!value.is_object()) {
      throw std::invalid_argument(std::string{purpose} + " must be a JSON object: " + path.string());
    }
    return value;
  } catch (const Json::exception& error) {
    throw ecos::diag::NativeArgumentError("artifact.corrupt_or_stale", NativeOperation::nameOr("run_tool"),
                                          std::string{purpose} + " contains invalid JSON (" + path.string() + "): " + error.what());
  }
}

[[nodiscard]] Json readOptions(const std::string& options_json)
{
  try {
    const Json value = Json::parse(options_json.empty() ? "{}" : options_json);
    if (!value.is_object()) {
      throw std::invalid_argument("EccDB tool options must be a JSON object");
    }
    return value;
  } catch (const Json::exception& error) {
    throw std::invalid_argument(std::string{"EccDB tool options contain invalid JSON: "} + error.what());
  }
}

[[nodiscard]] Json toolSection(const Json& root, const std::string_view tool)
{
  const std::array<std::string, 3> names = {std::string{tool}, lower(std::string{tool}), [&] {
                                                    auto upper = std::string{tool};
                                                    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) {
                                                      return static_cast<char>(std::toupper(c));
                                                    });
                                                    return upper;
                                                  }()};
  for (const auto& name : names) {
    const auto it = root.find(name);
    if (it != root.end()) {
      if (!it->is_object()) {
        throw std::invalid_argument("EccDB tool section '" + name + "' must be a JSON object");
      }
      return *it;
    }
  }
  return root;
}

[[nodiscard]] std::string undashed(std::string_view key)
{
  if (!key.empty() && key.front() == '-') {
    key.remove_prefix(1);
  }
  return std::string{key};
}

[[nodiscard]] bool isFrontendKey(std::string_view key)
{
  const auto plain = undashed(key);
  return plain == "liberty_files" || plain == "reuse_liberty" || plain == "sdc_file" || plain == "spef_file" || plain == "vcd_file"
         || plain == "work_dir" || plain == "simple" || plain == "macro_only" || plain == "operation" || plain == "peak"
         || plain == "average" || plain == "reference_verilog" || plain == "top_module" || plain == "extract_lib" || plain == "step_json"
         || plain == "timing_json" || plain == "capture_clock_tree" || plain == "clock_tree_stage" || plain == "clock_tree_rc_corner"
         || plain == "clock_tree_liberty_corner" || plain == "clock_tree_temperature_c" || plain == "clock_tree_diagnostics";
}

[[nodiscard]] bool isIntegerOption(std::string_view key)
{
  static const std::set<std::string, std::less<>> keys{
      "-thread_number", "-output_inter_result", "-output_timing_reports", "-output_timing_features", "-timing_path_limit",
      "-min_slew_degradation", "-max_paths", "-nworst", "-max_path", "-path_report_number",
      "-output_parasitic_usage", "-output_sdf", "-adjust_driver_resistance", "-check_constant_capacitance", "-ir_solver_max_iterations"};
  return keys.contains(key);
}

[[nodiscard]] bool isDoubleOption(std::string_view key)
{
  static const std::set<std::string, std::less<>> keys{
      "-small_net_limit_ps", "-slack_lesser_than", "-slack_greater_than", "-temperature_c", "-em_violation_threshold_percent", "-ir_solver_tolerance"};
  return keys.contains(key);
}

[[nodiscard]] int32_t parseInt32(const std::string_view text, const std::string_view key)
{
  int32_t value = 0;
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size()) {
    throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be a signed 32-bit integer");
  }
  return value;
}

[[nodiscard]] double parseDouble(const std::string& text, const std::string_view key)
{
  const char* begin = text.c_str();
  char* end = nullptr;
  errno = 0;
  const double value = std::strtod(begin, &end);
  if (end == begin || end != begin + text.size() || (errno == ERANGE && value == 0.) || !std::isfinite(value)) {
    throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be a finite number");
  }
  return value;
}

[[nodiscard]] int32_t jsonInt32(const Json& value, const std::string_view key)
{
  if (value.is_string()) {
    return parseInt32(value.get<std::string>(), key);
  }
  if (value.is_boolean()) {
    return value.get<bool>() ? 1 : 0;
  }
  if (value.is_number_unsigned()) {
    const auto integer = value.get<uint64_t>();
    if (integer > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
      throw std::invalid_argument("EccDB option '" + std::string{key} + "' is outside int32 range");
    }
    return static_cast<int32_t>(integer);
  }
  if (value.is_number_integer()) {
    const auto integer = value.get<int64_t>();
    if (integer < std::numeric_limits<int32_t>::min() || integer > std::numeric_limits<int32_t>::max()) {
      throw std::invalid_argument("EccDB option '" + std::string{key} + "' is outside int32 range");
    }
    return static_cast<int32_t>(integer);
  }
  throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be an integer");
}

[[nodiscard]] double jsonDouble(const Json& value, const std::string_view key)
{
  if (value.is_string()) {
    return parseDouble(value.get<std::string>(), key);
  }
  if (!value.is_number()) {
    throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be a number");
  }
  const double result = value.get<double>();
  if (!std::isfinite(result)) {
    throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be finite");
  }
  return result;
}

[[nodiscard]] int32_t positiveThreadNumber(const Json& value, std::string_view key)
{
  if (value.is_number_integer()) {
    const auto count = jsonInt32(value, key);
    if (count > 0) {
      return count;
    }
  }
  throw std::invalid_argument("EccDB option '" + std::string{key} + "' must be a positive int32");
}

[[nodiscard]] std::string configKey(std::string key)
{
  if (key.empty()) {
    throw std::invalid_argument("EccDB tool configuration has an empty key");
  }
  if (key.front() != '-') {
    key.insert(key.begin(), '-');
  }
  return key;
}

[[nodiscard]] Json canonicalizeToolOptions(const Json& options, const std::string_view source, std::string_view tool = {})
{
  Json result = Json::object();
  for (auto it = options.begin(); it != options.end(); ++it) {
    std::string key = isFrontendKey(it.key()) ? undashed(it.key()) : configKey(it.key());
    if (tool == "emir" && key == "-supply_ground_pins")
      key = "-supply_ground_nets";
    if (tool == "sta" && key == "-include_input_pins")
      key = "-input_pins";
    if (const auto existing = result.find(key);
        existing != result.end()
        && (*existing != it.value() || ((tool == "fp" || tool == "cts") && key == "-thread_number" && existing->type() != it->type()))) {
      throw std::invalid_argument("EccDB " + std::string{source} + " contains conflicting aliases for option '" + key + "'");
    }
    result[key] = it.value();
  }
  return result;
}

[[nodiscard]] Json mergedToolOptions(const std::filesystem::path& config, const std::string_view tool, const std::string& options_json)
{
  const Json config_root = readJsonFile(config, "EccDB tool configuration");
  const Json options_root = readOptions(options_json);
  Json merged = canonicalizeToolOptions(toolSection(config_root, tool), "tool configuration", tool);
  const Json overrides = canonicalizeToolOptions(toolSection(options_root, tool), "tool options", tool);
  for (auto it = overrides.begin(); it != overrides.end(); ++it) {
    merged[it.key()] = it.value();
  }
  return merged;
}

[[nodiscard]] ConfigMap configMapFromJson(const Json& options)
{
  ConfigMap result;
  for (auto it = options.begin(); it != options.end(); ++it) {
    if (isFrontendKey(it.key())) {
      continue;
    }
    const auto key = configKey(it.key());
    const Json& value = it.value();
    if (value.is_null()) {
      continue;
    }
    if (isIntegerOption(key)) {
      result[key] = jsonInt32(value, key);
      continue;
    }
    if (isDoubleOption(key)) {
      if (key == "-small_net_limit_ps" && value.is_string() && value.get_ref<const std::string&>().empty()) {
        continue;
      }
      const double number = jsonDouble(value, key);
      if (key == "-small_net_limit_ps" && number < 0.) {
        throw std::invalid_argument("-small_net_limit_ps must be a finite nonnegative number");
      }
      result[key] = number == 0. ? 0. : number;
      continue;
    }
    if (key == "-supply_ground_nets") {
      if (!value.is_object() || !std::all_of(value.begin(), value.end(), [](const Json& item) { return item.is_string(); })) {
        throw std::invalid_argument("EccDB option '-supply_ground_nets' must map supply nets to ground nets");
      }
      result[key] = value.get<std::map<std::string, std::string>>();
    } else if (key == "-allow_unmapped_pg_pins") {
      if (!value.is_boolean()) {
        throw std::invalid_argument("EccDB option '-allow_unmapped_pg_pins' must be a boolean");
      }
      result[key] = value.get<bool>();
    } else if (key == "-replay_geometry_directory" || value.is_string()) {
      result[key] = value.get<std::string>();
    } else if (value.is_boolean()) {
      result[key] = int32_t{value.get<bool>() ? 1 : 0};
    } else if (value.is_number_integer() || value.is_number_unsigned()) {
      result[key] = jsonInt32(value, key);
    } else if (value.is_number_float()) {
      result[key] = jsonDouble(value, key);
    } else if (value.is_array()) {
      if (value.empty()) {
        result[key] = std::vector<std::string>{};
      } else if (std::all_of(value.begin(), value.end(), [](const Json& item) { return item.is_string(); })) {
        result[key] = value.get<std::vector<std::string>>();
      } else if (std::all_of(value.begin(), value.end(), [](const Json& item) {
                   return item.is_boolean() || item.is_number_integer() || item.is_number_unsigned();
                 })) {
        std::vector<int32_t> values;
        values.reserve(value.size());
        for (const auto& item : value) values.push_back(jsonInt32(item, key));
        result[key] = std::move(values);
      } else if (std::all_of(value.begin(), value.end(), [](const Json& item) { return item.is_number(); })) {
        std::vector<double> values;
        values.reserve(value.size());
        for (const auto& item : value) values.push_back(jsonDouble(item, key));
        result[key] = std::move(values);
      } else {
        throw std::invalid_argument("EccDB option '" + key + "' has an unsupported mixed JSON array");
      }
    } else {
      throw std::invalid_argument("EccDB option '" + key + "' must be a scalar or homogeneous array");
    }
  }
  return result;
}

[[nodiscard]] const Json* findValue(const Json& options, const std::string_view name)
{
  if (const auto it = options.find(std::string{name}); it != options.end()) return &*it;
  const std::string dashed = "-" + std::string{name};
  if (const auto it = options.find(dashed); it != options.end()) return &*it;
  return nullptr;
}

[[nodiscard]] std::optional<std::string> optionalString(const Json& options, const std::string_view name)
{
  const Json* value = findValue(options, name);
  if (value == nullptr || value->is_null()) return std::nullopt;
  if (!value->is_string()) {
    throw std::invalid_argument("EccDB option '" + std::string{name} + "' must be a string");
  }
  return value->get<std::string>();
}

[[nodiscard]] std::string requiredString(const Json& options, const std::string_view name)
{
  const auto value = optionalString(options, name);
  if (!value || value->empty()) {
    throw std::invalid_argument("EccDB native stage requires non-empty option '" + std::string{name} + "'");
  }
  return *value;
}

[[nodiscard]] bool boolOption(const Json& options, const std::string_view name, const bool fallback = false)
{
  const Json* value = findValue(options, name);
  if (value == nullptr || value->is_null()) return fallback;
  if (value->is_boolean()) return value->get<bool>();
  if (value->is_number_integer() || value->is_number_unsigned()) return jsonInt32(*value, name) != 0;
  if (value->is_string()) {
    const auto value_text = lower(value->get<std::string>());
    if (value_text == "1" || value_text == "true" || value_text == "yes") return true;
    if (value_text == "0" || value_text == "false" || value_text == "no") return false;
  }
  throw std::invalid_argument("EccDB option '" + std::string{name} + "' must be a boolean");
}

[[nodiscard]] std::vector<std::string> stringList(const Json& options, const std::string_view name, const bool required = false)
{
  const Json* value = findValue(options, name);
  if (value == nullptr || value->is_null()) {
    if (required) throw std::invalid_argument("EccDB native stage requires option '" + std::string{name} + "'");
    return {};
  }
  if (value->is_string()) {
    const auto path = value->get<std::string>();
    if (path.empty() && required) throw std::invalid_argument("EccDB option '" + std::string{name} + "' must not be empty");
    return path.empty() ? std::vector<std::string>{} : std::vector<std::string>{path};
  }
  if (!value->is_array() || !std::all_of(value->begin(), value->end(), [](const Json& item) { return item.is_string(); })) {
    throw std::invalid_argument("EccDB option '" + std::string{name} + "' must be a string or string array");
  }
  const auto paths = value->get<std::vector<std::string>>();
  if (required && paths.empty()) throw std::invalid_argument("EccDB option '" + std::string{name} + "' must not be empty");
  return paths;
}

[[nodiscard]] std::size_t libertyLoaderWorkers(const ConfigMap& config) noexcept
{
  if (const auto it = config.find("-thread_number"); it != config.end()) {
    if (const auto* threads = std::any_cast<int32_t>(&it->second); threads != nullptr && *threads > 0) {
      return std::clamp<std::size_t>(static_cast<std::size_t>(*threads), 1, 4);
    }
  }
  return 4;
}

class LibertyInputs
{
 public:
  LibertyInputs() = default;

  explicit LibertyInputs(const std::vector<std::string>& paths, std::size_t max_workers = 4)
      : _libraries(eccdb::adapters::loadLibertyLibrariesParallel(paths, max_workers))
  {
    _raw.reserve(_libraries.size());
    for (const auto& library : _libraries) {
      _raw.push_back(library.get());
    }
  }

  [[nodiscard]] const std::vector<eccdb::LibLibrary*>& raw() const noexcept { return _raw; }

  void clear() noexcept
  {
    _raw.clear();
    _libraries.clear();
  }

  [[nodiscard]] eccdb::LibCell* findCell(const std::string& master_name) const noexcept
  {
    // The CTS Liberty index is populated in configured order. Later libraries
    // supersede earlier definitions of the same master.
    for (auto iter = _raw.rbegin(); iter != _raw.rend(); ++iter) {
      auto* library = *iter;
      if (library == nullptr) continue;
      if (auto* cell = library->findCell(master_name.c_str()); cell != nullptr) return cell;
    }
    return nullptr;
  }

 private:
  std::vector<std::unique_ptr<eccdb::LibLibrary>> _libraries;
  std::vector<eccdb::LibLibrary*> _raw;
};

struct LibertyFileKey
{
  std::string path;
  std::uintmax_t device = 0;
  std::uintmax_t inode = 0;
  std::int64_t mtime_ns = 0;
  std::int64_t ctime_ns = 0;
  std::uintmax_t size = 0;

  bool operator==(const LibertyFileKey&) const = default;
};

[[nodiscard]] std::optional<std::vector<LibertyFileKey>> libertySignature(const std::vector<std::string>& paths)
{
  if (paths.empty())
    return std::nullopt;
  std::vector<LibertyFileKey> signature;
  signature.reserve(paths.size());
  for (const auto& path : paths) {
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error);
    if (error)
      return std::nullopt;
    auto& key = signature.emplace_back();
    key.path = absolute.lexically_normal().string();
#ifndef _WIN32
    struct stat info;
    if (::stat(path.c_str(), &info) != 0)
      return std::nullopt;
    key.device = info.st_dev;
    key.inode = info.st_ino;
    key.size = info.st_size;
    const auto nanos = [](const timespec& time) { return time.tv_sec * 1'000'000'000LL + time.tv_nsec; };
#ifdef __APPLE__
    key.mtime_ns = nanos(info.st_mtimespec);
    key.ctime_ns = nanos(info.st_ctimespec);
#else
    key.mtime_ns = nanos(info.st_mtim);
    key.ctime_ns = nanos(info.st_ctim);
#endif
#else
    key.size = std::filesystem::file_size(path, error);
    if (error)
      return std::nullopt;
    const auto modified = std::filesystem::last_write_time(path, error);
    if (error)
      return std::nullopt;
    key.mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(modified.time_since_epoch()).count();
#endif
  }
  return signature;
}

// All access, including the lifetime of borrowed pointers, is serialized by nativeStageMutex().
// STA and PW copy the models they need during initialization and detach before execution.
struct LibertyCache
{
  std::vector<LibertyFileKey> signature;
  LibertyInputs inputs;
  std::uint64_t hits = 0;
  std::uint64_t misses = 0;

  void clear() noexcept
  {
    signature.clear();
    inputs.clear();
  }

  [[nodiscard]] const LibertyInputs& load(const Json& options, LibertyInputs& local, std::size_t max_workers = 4)
  {
    const auto paths = stringList(options, "liberty_files");
    const bool reuse = boolOption(options, "reuse_liberty", false);
    auto key = reuse ? libertySignature(paths) : std::nullopt;
    if (key && *key == signature) {
      ++hits;
      return inputs;
    }
    if (reuse)
      ++misses;
    // Evict before parsing to bound peak memory and leave the slot empty on failure.
    clear();
    if (paths.empty()) {
      throw std::invalid_argument("EccDB native stage requires option 'liberty_files' with at least one path");
    }
    if (!key) {
      local = LibertyInputs(paths, max_workers);
      return local;
    }
    inputs = LibertyInputs(paths, max_workers);
    signature = std::move(*key);
    return inputs;
  }
};

LibertyCache liberty_cache;

[[nodiscard]] std::unique_ptr<spef::SpefReader> loadSpef(const Json& options)
{
  const auto path = optionalString(options, "spef_file");
  if (!path || path->empty()) return {};
  auto reader = std::make_unique<spef::SpefReader>();
  if (!reader->read(*path)) {
    throw std::runtime_error("failed to read SPEF file: " + *path);
  }
  reader->expandName();
  return reader;
}

[[nodiscard]] std::unique_ptr<vcd::VcdReader> loadVcd(const Json& options)
{
  const auto path = optionalString(options, "vcd_file");
  if (!path || path->empty()) return {};
  auto reader = std::make_unique<vcd::VcdReader>();
  if (!reader->read(*path)) {
    throw std::runtime_error("failed to read VCD file: " + *path);
  }
  return reader;
}

template <typename Abort, typename Detach, typename Stage>
void runNativeStage(Abort&& abort, Detach&& detach, Stage&& stage)
{
  try {
    stage();
  } catch (...) {
    try {
      abort();
    } catch (...) {
    }
    try {
      detach();
    } catch (...) {
    }
    throw;
  }
  detach();
}

void runFp(eccdb::DatabaseContext& context, const std::filesystem::path& config, const Json& options)
{
  if (config.empty()) {
    throw std::invalid_argument("fp requires a native iFP JSON configuration path");
  }
  if (!std::filesystem::is_regular_file(config)) {
    throw std::invalid_argument("fp configuration does not exist: " + config.string());
  }
  ConfigMap init_config{{"-config", config.string()}};
  for (auto it = options.begin(); it != options.end(); ++it) {
    if (it.key() == "-thread_number") {
      init_config.emplace("-thread_number", positiveThreadNumber(it.value(), "thread_number"));
    } else if (it.key() != "simple" && it.key() != "macro_only") {
      throw std::invalid_argument("fp configuration overrides are unsupported; update its iFP JSON file instead");
    }
  }
  const bool simple = boolOption(options, "simple");
  const bool macro_only = boolOption(options, "macro_only");
  if (simple && macro_only) {
    throw std::invalid_argument("fp simple and macro_only are mutually exclusive");
  }
  auto& interface = FPI;
  runNativeStage([&] { interface.abortFP(); }, [&] { eccdb::adapters::bindFpSource(interface, nullptr); }, [&] {
    eccdb::adapters::bindFpSource(interface, &context, macro_only);
    interface.initFP(init_config);
    if (macro_only) {
      interface.runMacroPlacement();
    } else if (simple) {
      interface.runSimpleFP();
    } else {
      interface.runFP();
    }
    interface.destroyFP();
  });
}

void runCts(eccdb::DatabaseContext& context, const std::filesystem::path& config, const Json& options,
            std::unique_ptr<eccdb::ClockTreePack>* out_clock_tree)
{
  if (config.empty() || !std::filesystem::is_regular_file(config)) {
    throw std::invalid_argument("cts requires an existing native iCTS JSON configuration path");
  }
  const auto liberty_paths = stringList(options, "liberty_files", true);
  const auto sdc_path = requiredString(options, "sdc_file");
  if (!std::filesystem::is_regular_file(sdc_path)) {
    throw std::invalid_argument("cts sdc_file does not exist: " + sdc_path);
  }
  const bool capture = out_clock_tree && boolOption(options, "capture_clock_tree");
  auto anchor = optionalString(options, "routing_layer_1st");
  const auto* worker_option = findValue(options, "thread_number");
  if (worker_option && !worker_option->is_number_integer()) {
    throw std::invalid_argument("cts thread_number must be a signed 32-bit integer");
  }
  const auto workers = worker_option ? std::max(1, jsonInt32(*worker_option, "thread_number")) : 4;
  liberty_cache.clear();
  LibertyInputs liberty{liberty_paths, std::clamp<std::size_t>(static_cast<std::size_t>(workers), 1, 4)};
  auto source = std::make_shared<eccdb::adapter::icts::CtsEccdbAdapter>(
      context, [&liberty](const std::string& master_name) { return liberty.findCell(master_name); }, sdc_path, liberty.raw(), std::move(anchor), workers);
  auto& api = icts::CTSAPI::getInst();
  const auto work_dir = optionalString(options, "work_dir").value_or(config.parent_path().string());
  runNativeStage(
      [&] { (void) icts::CTSAPI::abortCTS(); },
      [&] {
        api.setDesignSource(nullptr);
      },
      [&] {
        api.setDesignSource(source);
        const auto initialized = icts::CTSAPI::init(config.string(), work_dir);
        if (!initialized.ok()) throw std::runtime_error("CTS initialization failed: " + initialized.message);
        const auto executed = icts::CTSAPI::runCTS();
        if (!executed.ok()) throw std::runtime_error("CTS execution failed: " + executed.message);
        const auto reported = icts::CTSAPI::report(work_dir);
        if (!reported.ok()) throw std::runtime_error("CTS report failed: " + reported.message);
        if (const auto path = optionalString(options, "step_json"); path && !path->empty()) {
          writeCtsStep(*path);
        }
        if (const auto path = optionalString(options, "timing_json"); path && !path->empty()) {
          writeCtsTiming(*path);
        }
        std::unique_ptr<eccdb::ClockTreePack> clock_tree;
        if (capture) {
          auto exported = icts::CTSAPI::outputClockGraph();
          if (!exported.ok()) throw std::runtime_error("CTS graph export failed: " + exported.status.message);
          clock_tree = buildCtsClockTreePack(context, exported.graph);
        }
        const auto destroyed = icts::CTSAPI::destroyCTS();
        if (!destroyed.ok()) throw std::runtime_error("CTS writeback failed: " + destroyed.message);
        if (clock_tree) *out_clock_tree = std::move(clock_tree);
      });
}

void runRt(eccdb::DatabaseContext& context, const Json& options, const ConfigMap& config)
{
  auto& interface = RTI;
  runNativeStage(
      [&] { interface.abortRT(); },
      [&] { eccdb::adapters::bindRtSource(interface, static_cast<eccdb::DatabaseContext*>(nullptr)); },
      [&] {
        eccdb::adapters::bindRtSource(interface, &context);
        interface.initRT(config);
        if (!interface.runRT()) {
          throw std::runtime_error("Routing stopped before completing");
        }
        if (const auto path = optionalString(options, "step_json"); path && !path->empty()) {
          writeRoutingStep(*path, interface.summary());
        }
        interface.destroyRT();
      });
}

void runDrc(eccdb::DatabaseContext& context, const ConfigMap& config)
{
  auto& interface = DRCI;
  runNativeStage([&] { interface.abortDRC(); }, [&] { eccdb::adapters::bindDrcSource(interface, nullptr); }, [&] {
    eccdb::adapters::bindDrcSource(interface, &context);
    interface.initDRC(config, true);
    interface.runDRC();
    interface.destroyDRC();
  });
}

void runRcx(eccdb::DatabaseContext& context, const std::filesystem::path& config, const Json& options)
{
  if (!std::filesystem::is_regular_file(config)) {
    throw std::invalid_argument("RCX is not supported without an existing native iRCX JSON configuration path");
  }
  std::optional<int32_t> thread_number;
  for (auto it = options.begin(); it != options.end(); ++it) {
    const auto key = undashed(it.key());
    if (key != "thread_number" && key != "thread_num") {
      throw std::invalid_argument("rcx configuration overrides are unsupported; update its iRCX JSON file instead");
    }
    const auto requested = positiveThreadNumber(it.value(), key);
    if (thread_number && *thread_number != requested) {
      throw std::invalid_argument("EccDB tool options contain conflicting aliases for option 'thread_number'");
    }
    thread_number = requested;
  }
  ConfigMap init_config{{"-config", config.string()}};
  if (thread_number) {
    init_config.emplace("-thread_number", *thread_number);
  }
  auto& interface = RCXI;
  runNativeStage([&] { interface.abortRCX(); }, [&] { eccdb::adapters::bindRcxSource(interface, nullptr); }, [&] {
    eccdb::adapters::bindRcxSource(interface, &context);
    interface.initRCX(init_config);
    interface.runRCX();
    interface.destroyRCX();
  });
}

void runSta(eccdb::DatabaseContext& context, const Json& options, const ConfigMap& config,
            std::unique_ptr<eccdb::ClockTreePack>* out_clock_tree)
{
  LibertyInputs liberty;
  const auto& inputs = liberty_cache.load(options, liberty, libertyLoaderWorkers(config));
  auto spef = loadSpef(options);
  const bool extract_lib = boolOption(options, "extract_lib");
  std::optional<ClockTreeMetadata> metadata;
  if (out_clock_tree && boolOption(options, "capture_clock_tree")) {
    const auto* temperature = findValue(options, "clock_tree_temperature_c");
    metadata = ClockTreeMetadata{
        .stage = parseClockTreeStage(optionalString(options, "clock_tree_stage").value_or("filler")),
        .source = eccdb::ClockTreeAnalysisSource::kIstaTypical,
        .rc_corner = optionalString(options, "clock_tree_rc_corner").value_or(""),
        .liberty_corner = optionalString(options, "clock_tree_liberty_corner").value_or(""),
        .temperature_c = temperature ? jsonDouble(*temperature, "clock_tree_temperature_c") : 0.0,
        .diagnostics = stringList(options, "clock_tree_diagnostics")};
  }
  auto& interface = STAI;
  runNativeStage(
      [&] { interface.abortSTA(); },
      [&] { eccdb::adapters::bindStaSource(interface, nullptr); },
      [&] {
        eccdb::adapters::bindStaSource(interface, &context,
                                  {.liberty_libraries = inputs.raw(),
                                   .spef_reader = spef.get(),
                                   .sdc_path = optionalString(options, "sdc_file").value_or(""),
                                   .spef_path = optionalString(options, "spef_file").value_or("")});
        if (!interface.initSTA(config)) {
          throw std::runtime_error("STA initialization failed while loading SDC");
        }
        interface.releaseTransientInputs();
        liberty.clear();
        spef.reset();
        if (extract_lib) {
          interface.extractLib();
        } else {
          interface.runSTA();
        }
        auto clock_tree = metadata ? buildStaClockTreePack(context, interface.exportClockTreeGraph(), *metadata) : nullptr;
        interface.destroySTA();
        if (clock_tree) *out_clock_tree = std::move(clock_tree);
      });
}

std::filesystem::path runPw(eccdb::DatabaseContext& context, const Json& options, const ConfigMap& config)
{
  const auto mode_name = optionalString(options, "mode");
  const bool peak = boolOption(options, "peak");
  const bool average = boolOption(options, "average");
  if ((mode_name && (peak || average)) || (peak && average)) {
    throw std::invalid_argument("Specify only one of mode, peak or average");
  }
  const auto mode = ecc::parsePowerMode(mode_name.value_or(peak ? "windowed" : "average"));
  std::optional<double> window_ns;
  if (const auto* window = findValue(options, "window_ns"); window && !window->is_null()) {
    window_ns = jsonDouble(*window, "window_ns");
  }
  const auto vcd_path = optionalString(options, "vcd_file").value_or("");
  if (mode == ecc::PowerMode::kWindowed && !std::filesystem::is_regular_file(vcd_path)) {
    throw std::invalid_argument("Windowed power requires an existing vcd_file");
  }
  std::filesystem::path dataset;
  LibertyInputs liberty;
  const auto& inputs = liberty_cache.load(options, liberty, libertyLoaderWorkers(config));
  auto spef = loadSpef(options);
  // Windowed analysis streams the trace directly from the source path.
  auto vcd = mode == ecc::PowerMode::kAverage ? loadVcd(options) : nullptr;
  auto& interface = PWI;
  runNativeStage(
      [&] { interface.abortPW(); },
      [&] { eccdb::adapters::bindPwSource(interface, nullptr); },
      [&] {
        eccdb::adapters::bindPwSource(interface, &context,
                                 {.liberty_libraries = inputs.raw(),
                                  .spef_reader = spef.get(),
                                  .vcd_reader = vcd.get(),
                                  .sdc_path = optionalString(options, "sdc_file").value_or(""),
                                  .spef_path = optionalString(options, "spef_file").value_or(""),
                                  .vcd_path = vcd_path});
        interface.initPW(config);
        interface.releaseTransientInputs();
        liberty.clear();
        spef.reset();
        vcd.reset();
        // Only the legacy peak flag inferred a window from the SDC clocks.
        // Explicit windowed mode still requires the caller's duration.
        if (peak && !window_ns) window_ns = interface.shortestClockPeriodNs();
        dataset = interface.runPW(mode, window_ns).path;
        interface.destroyPW();
      });
  return dataset;
}

void runEmir(eccdb::DatabaseContext& context, const Json& options)
{
  iemir::Config config;
  config.power = requiredString(options, "power");
  config.technology_file = requiredString(options, "technology_file_path");
  if (auto output = optionalString(options, "temp_directory_path")) config.output_directory = *output;
  if (auto solver = optionalString(options, "ir_solver")) config.solver.method = iemir::parseSolverMethod(*solver);
  if (const auto* value = findValue(options, "ir_solver_tolerance")) config.solver.relative_tolerance = jsonDouble(*value, "ir_solver_tolerance");
  if (const auto* value = findValue(options, "ir_solver_max_iterations")) config.solver.max_iterations = jsonInt32(*value, "ir_solver_max_iterations");
  if (const auto* value = findValue(options, "temperature_c")) config.temperature_c = jsonDouble(*value, "temperature_c");
  if (const auto* value = findValue(options, "thread_number")) config.thread_number = jsonInt32(*value, "thread_number");
  if (const auto* value = findValue(options, "em_violation_threshold_percent")) {
    config.em_violation_threshold_percent = jsonDouble(*value, "em_violation_threshold_percent");
  }
  if (const auto* value = findValue(options, "supply_ground_nets"); value != nullptr && !value->is_null()) {
    config.supply_ground_nets = value->get<std::map<std::string, std::string>>();
  }
  config.allow_unmapped_pg_pins = boolOption(options, "allow_unmapped_pg_pins");
  if (findValue(options, "add_ploc_from_top_def")) {
    throw std::invalid_argument("add_ploc_from_top_def is no longer supported; specify ploc_files");
  }
  const auto paths = stringList(options, "ploc_files", true);
  config.ploc_files.assign(paths.begin(), paths.end());
  iemir::Session session(std::move(config), eccdb::adapters::extractEmirDesign(context));
  session.run();
}


void writeAntennaStep(const std::string& path, const imj::NativeAntennaSummary& summary)
{
  const Json payload{
      {"schema_version", 1},
      {"step", "antenna_check"},
      {"antenna_check", {{"violation_count", summary.violation_count}, {"signal_net_count", summary.net_count},
                         {"checked", summary.checked}, {"coverage_complete", summary.coverage_complete},
                         {"pins_missing_antenna_info", summary.pins_missing_antenna_info},
                         {"pins_with_gate_area", summary.pins_with_gate_area},
                         {"unmodeled_max_area_car_count", summary.unmodeled_max_area_car_count},
                         {"unmodeled_max_side_area_car_count", summary.unmodeled_max_side_area_car_count},
                         {"unmodeled_max_cut_car_count", summary.unmodeled_max_cut_car_count},
                         {"components_without_gate", summary.components_without_gate},
                         {"skipped_segments", summary.skipped_segments},
                         {"conductors_out_of_range", summary.conductors_out_of_range},
                         {"partial_areas_dropped", summary.partial_areas_dropped}}},
      {"coverage_diagnostics", summary.coverage_diagnostics},
      {"violations", summary.violations}};
  std::ofstream output(path);
  output << payload.dump(2) << '\n';
  if (!output) throw std::runtime_error("cannot write antenna step JSON: " + path);
}

void runMj(eccdb::DatabaseContext& context, const Json& options, const ConfigMap& config)
{
  const auto operation = lower(requiredString(options, "operation"));
  auto& interface = MJI;
  runNativeStage([&] { interface.abortMJ(); }, [&] { eccdb::adapters::bindMjSource(interface, nullptr); }, [&] {
    eccdb::adapters::bindMjSource(interface, &context);
    interface.initMJ(config);
    if (operation == "filler") {
      interface.insertFiller(config);
    } else if (operation == "metal") {
      interface.insertMetal(config);
    } else if (operation == "antenna" || operation == "repair_antenna") {
      const auto path = optionalString(options, "step_json").value_or("");
      auto antenna_config = config;
      if (!path.empty()) antenna_config["-step_json"] = path;
      if (operation == "antenna") {
        interface.checkAntenna(std::move(antenna_config));
        if (!path.empty()) writeAntennaStep(path, interface.lastAntennaSummary());
      } else if (!interface.repairAntenna(std::move(antenna_config))) {
        throw std::runtime_error("MJ antenna repair did not complete");
      }
    } else if (operation == "flatten_def") {
      interface.flattenDef(config);
    } else if (operation == "cut_def") {
      interface.cutDEF(config);
    } else if (operation == "analyze_driver") {
      interface.analyzeDriver();
    } else {
      throw std::invalid_argument("mj operation must be one of: filler, metal, antenna, repair_antenna, flatten_def, analyze_driver, cut_def");
    }
    interface.destroyMJ();
  });
}

void runLvs(eccdb::DatabaseContext& context, const Json& options, const ConfigMap& config)
{
  const auto reference_file = requiredString(options, "reference_verilog");
  if (!std::filesystem::is_regular_file(reference_file)) {
    throw std::invalid_argument("lvs reference_verilog does not exist: " + reference_file);
  }

  auto* technology = context.technology();
  auto* library = context.library();
  if (technology == nullptr || library == nullptr) {
    throw std::invalid_argument("lvs requires loaded EccDB technology and library stores");
  }

  // Share the loaded library, but import the independent logical reference
  // into its own DesignStore. Never import it over the physical design, and
  // never construct a reference from that design's current connections.
  ilvs::NetlistData reference;
  {
    eccdb::DesignStore reference_design(technology->techRegistry(), library->libraryRegistry());
    eccdb::DatabaseContext reference_context(*technology, *library, reference_design);
    eccdb::VerilogNetlistImportService importer(reference_context);
    static_cast<void>(importer.import(reference_file, optionalString(options, "top_module").value_or("")));
    reference = eccdb::adapters::wrapLvsNetlist(reference_context);
  }
  const auto& design = context.design();
  if (design.globalStorage().hasInfo() && reference.get_design_name() != design.globalStorage().info().name) {
    throw std::invalid_argument("lvs reference top '" + reference.get_design_name() + "' differs from physical design '"
                                + design.globalStorage().info().name + "'");
  }

  auto& interface = LVSI;
  runNativeStage(
      [&] { interface.abortLVS(); },
      [&] {
        eccdb::adapters::bindLvsSource(interface, nullptr, nullptr);
      },
      [&] {
        eccdb::adapters::bindLvsSource(interface, &context, &reference);
        interface.initLVS(config);
        interface.runLVS();
        interface.destroyLVS();
      });
}

}  // namespace

void clearLibertyCache()
{
  std::scoped_lock lock{eccdb::adapters::nativeStageMutex()};
  liberty_cache.clear();
}

LibertyCacheStats libertyCacheStats()
{
  std::scoped_lock lock{eccdb::adapters::nativeStageMutex()};
  return {!liberty_cache.signature.empty(), liberty_cache.signature.size(), liberty_cache.hits, liberty_cache.misses};
}

std::vector<std::string> supportedTools()
{
  return {"fp", "cts", "rt", "drc", "sta", "pw", "emir", "mj", "lvs", "rcx"};
}

bool staCapturesClockTree(const std::filesystem::path& config, const std::string& options_json)
{
  return boolOption(mergedToolOptions(config, "sta", options_json), "capture_clock_tree");
}

std::string checkGlobalRouteRegions(eccdb::DatabaseContext& context, const std::filesystem::path& config,
                                    const std::string& options_json, const std::vector<std::array<int32_t, 4>>& bboxes,
                                    bool export_overflow_maps)
{
  std::scoped_lock lock{eccdb::adapters::nativeStageMutex()};
  const auto options = configMapFromJson(mergedToolOptions(config, "rt", options_json));
  auto& interface = RTI;
  std::string reports;
  runNativeStage(
      [&] { interface.abortRT(); },
      [&] { eccdb::adapters::bindRtSource(interface, nullptr); },
      [&] {
        eccdb::adapters::bindRtSource(interface, &context);
        interface.initRT(options);
        reports = interface.checkGlobalRouteRegions(bboxes, export_overflow_maps);
      });
  return reports;
}

void runTool(eccdb::DatabaseContext& context, const std::string& requested_tool,
             const std::filesystem::path& config, const std::string& options_json,
             std::unique_ptr<eccdb::ClockTreePack>* out_clock_tree,
             std::filesystem::path* out_power_dataset)
{
  if (out_power_dataset) out_power_dataset->clear();
  if (out_clock_tree) out_clock_tree->reset();
  const auto tool = lower(requested_tool);
  if (tool.empty()) {
    throw std::invalid_argument("EccDB tool name must not be empty");
  }
  const auto tools = supportedTools();
  if (std::find(tools.begin(), tools.end(), tool) == tools.end()) {
    throw std::invalid_argument("unsupported EccDB tool: " + requested_tool);
  }

  std::scoped_lock lock{eccdb::adapters::nativeStageMutex()};
  // iFP and iCTS own richer nested configuration documents. Passing either
  // through the generic map would duplicate its parser. CTS only accepts the
  // explicit frontend inputs below; change native CTS fields in its JSON file.
  const Json raw_options = toolSection(readOptions(options_json), tool);
  if (tool == "rcx") {
    runRcx(context, config, raw_options);
    return;
  }
  if (tool == "fp" || tool == "cts") {
    const Json options = canonicalizeToolOptions(raw_options, "tool options", tool);
    if (tool == "cts") {
      for (auto it = options.begin(); it != options.end(); ++it) {
        if (!isFrontendKey(it.key()) && it.key() != "-routing_layer_1st" && it.key() != "-thread_number") {
          throw std::invalid_argument("cts configuration overrides are unsupported; update its iCTS JSON file instead");
        }
      }
      runCts(context, config, options, out_clock_tree);
    } else {
      runFp(context, config, options);
    }
    return;
  }

  const Json options = mergedToolOptions(config, tool, options_json);
  auto native_options = options;
  if (tool == "sta") {
    // Python timing reports include intermediate inputs by default.
    if (!native_options.contains("-input_pins") || native_options.at("-input_pins").is_null())
      native_options["-input_pins"] = true;
    // ChipCompiler passes the corner-level inputs separately.
    native_options.erase("-liberty");
    native_options.erase("-signoff");
    native_options.erase("-max_parallel_corners");
  }
  if (tool == "pw") {
    native_options.erase("-mode");
    native_options.erase("-window_ns");
  }
  const ConfigMap tool_config = configMapFromJson(native_options);
  if (tool == "rt") {
    runRt(context, options, tool_config);
  } else if (tool == "drc") {
    runDrc(context, tool_config);
  } else if (tool == "sta") {
    runSta(context, options, tool_config, out_clock_tree);
  } else if (tool == "pw") {
    auto dataset = runPw(context, options, tool_config);
    if (out_power_dataset) *out_power_dataset = std::move(dataset);
  } else if (tool == "emir") {
    runEmir(context, options);
  } else if (tool == "mj") {
    runMj(context, options, tool_config);
  } else if (tool == "lvs") {
    runLvs(context, options, tool_config);
  } else {
    throw std::invalid_argument("unsupported EccDB tool: " + requested_tool);
  }
}

void runTool(eccdb::Database& database, const std::string& requested_tool,
             const std::filesystem::path& config, const std::string& options_json)
{
  runTool(database.context(), requested_tool, config, options_json);
}

std::string databaseInfo(const eccdb::Database& database)
{
  const auto& context = database.context();
  const auto& design = context.design();
  const auto& netlist = design.netlistStorage();
  const auto& routing = design.routingStorage();

  Json result{{"backend", "eccdb"},
              {"schema_version", 1},
              {"context_revision", context.revision()},
              {"geometry_epoch", routing.geometryEpoch()},
              {"instances", netlist.instanceCount()},
              {"instance_terms", netlist.instanceTermCount()},
              {"block_terms", netlist.blockTermCount()},
              {"nets", netlist.netCount()},
              {"regular_nets", netlist.regularNets().size()},
              {"special_nets", netlist.specialNets().size()},
              {"wires", routing.wireCount()},
              {"design_vias", routing.viaCount()},
              {"diagnostics", database.diagnostics().size()}};

  if (const auto* library = context.library(); library != nullptr) {
    result["cell_masters"] = library->cellMasterStorage().cellMasterCount();
    result["master_terms"] = library->masterTermStorage().masterTermCount();
  }
  result["has_technology"] = context.technology() != nullptr;
  result["has_library"] = context.library() != nullptr;
  return result.dump();
}

}  // namespace ecc::scripting

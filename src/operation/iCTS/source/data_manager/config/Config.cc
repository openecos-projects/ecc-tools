// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file Config.cc
 * @author Dawn Li (dawnli619215645@gmail.com)
 * @date 2026-01-11
 * @brief Configuration parser for iCTS.
 */
#include "Config.hh"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "Logger.hh"
#include "json.hpp"
#include "wire/RcModelProvider.hh"

namespace icts {

auto Config::rcModelOptions() const -> RcModelOptions
{
  return {.captab_file = _captab_file, .itf_file = _itf_file, .layer_map_file = _layer_map_file, .corner = _rc_corner, .temperature_c = _rc_temperature_c};
}
namespace {

// The externally configurable surface: the values a design owner decides.
// Unrecognized keys are reported as warnings and ignored.
constexpr std::array<std::string_view, 20> kSupportedConfigKeys = {
    "skew_bound",
    "max_buf_tran",
    "root_input_slew",
    "max_sink_tran",
    "max_cap",
    "max_fanout",
    "routing_layer",
    "buffer_type",
    "wire_width",
    "sink_latency_file",
    "enable_clock_gate_resize",
    "captab_file",
    "itf_file",
    "layer_map_file",
    "rc_corner",
    "rc_temperature_c",
    "clock_buffer_types",
    "clock_inverter_types",
    "clock_gate_types",
    "vt_class_order",
};

template <std::size_t N>
auto containsKey(const std::array<std::string_view, N>& keys, std::string_view key) -> bool
{
  return std::ranges::find(keys, key) != keys.end();
}

// Feasible ranges for the exposed values, and the default each falls back to when a
// configured value is outside its range. These are the bounds the flow's own
// preconditions imply, not tuning knobs: a non-positive bound describes nothing, and a
// fanout or step count of zero empties the structure it sizes. A value outside its
// range is reported and replaced rather than rejected, so a typo degrades a result
// visibly instead of stopping the run.
constexpr double kDefaultSkewBoundNs = 0.04;
constexpr double kDefaultMaxBufTranNs = 1.5;
constexpr double kDefaultRootInputSlewNs = 0.0;
constexpr double kDefaultMaxSinkTranNs = 1.5;
constexpr double kDefaultMaxCapPf = 1.5;
constexpr unsigned kDefaultMaxFanout = 32U;

auto buildInvalidConfigKeyWarning(const std::string& key, const std::string& json_file) -> std::string
{
  std::string warning = "invalid config key \"";
  warning.append(key).append("\" in ").append(json_file).append("; ignored.");
  return warning;
}

auto trim_copy(const std::string& value) -> std::string
{
  const auto first = value.find_first_not_of(" \t\n\r");
  if (first == std::string::npos) {
    return "";
  }
  const auto last = value.find_last_not_of(" \t\n\r");
  return value.substr(first, last - first + 1);
}

auto parse_double(const nlohmann::json& value) -> std::optional<double>
{
  if (value.is_number_float() || value.is_number_integer()) {
    return value.get<double>();
  }
  if (value.is_string()) {
    const auto str = trim_copy(value.get<std::string>());
    if (str.empty()) {
      return std::nullopt;
    }
    try {
      std::size_t parsed_length = 0U;
      const auto parsed = std::stod(str, &parsed_length);
      if (parsed_length != str.size()) {
        return std::nullopt;
      }
      return parsed;
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

auto parse_unsigned(const nlohmann::json& value) -> std::optional<unsigned>
{
  constexpr auto unsigned_max = static_cast<unsigned long>(std::numeric_limits<unsigned>::max());

  if (value.is_number_integer()) {
    const auto parsed = value.get<long long>();
    if (parsed < 0) {
      return std::nullopt;
    }
    const auto parsed_unsigned = static_cast<unsigned long long>(parsed);
    if (parsed_unsigned > unsigned_max) {
      return std::nullopt;
    }
    return static_cast<unsigned>(parsed_unsigned);
  }
  if (value.is_number_float()) {
    const auto parsed = value.get<double>();
    if (parsed < 0.0 || parsed > static_cast<double>(std::numeric_limits<unsigned>::max()) || std::floor(parsed) != parsed) {
      return std::nullopt;
    }
    return static_cast<unsigned>(parsed);
  }
  if (value.is_string()) {
    const auto str = trim_copy(value.get<std::string>());
    if (str.empty() || str.front() == '-' || str.front() == '+') {
      return std::nullopt;
    }
    try {
      std::size_t parsed_length = 0U;
      const auto parsed = std::stoul(str, &parsed_length);
      if (parsed_length != str.size()) {
        return std::nullopt;
      }
      if (parsed > unsigned_max) {
        return std::nullopt;
      }
      return static_cast<unsigned>(parsed);
    } catch (const std::exception&) {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

auto parse_bool(const nlohmann::json& value) -> std::optional<bool>
{
  if (value.is_boolean()) {
    return value.get<bool>();
  }
  if (value.is_number_integer()) {
    const auto parsed = value.get<long long>();
    if (parsed == 0 || parsed == 1) {
      return parsed != 0;
    }
    return std::nullopt;
  }
  if (value.is_string()) {
    auto str = trim_copy(value.get<std::string>());
    std::ranges::transform(str, str.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (str == "true" || str == "1" || str == "yes" || str == "on") {
      return true;
    }
    if (str == "false" || str == "0" || str == "no" || str == "off") {
      return false;
    }
  }
  return std::nullopt;
}

auto parse_string(const nlohmann::json& value, const std::string& default_value) -> std::string
{
  if (value.is_string()) {
    return value.get<std::string>();
  }
  if (value.is_number_integer()) {
    return std::to_string(value.get<int>());
  }
  if (value.is_number_float()) {
    return std::to_string(value.get<double>());
  }
  if (value.is_boolean()) {
    return value.get<bool>() ? "true" : "false";
  }
  return default_value;
}

auto parse_unsigned_list(const nlohmann::json& value) -> std::optional<std::vector<unsigned>>
{
  std::vector<unsigned> result;
  if (!value.is_array()) {
    return std::nullopt;
  }
  for (const auto& item : value) {
    const auto parsed = parse_unsigned(item);
    if (!parsed.has_value()) {
      return std::nullopt;
    }
    result.push_back(*parsed);
  }
  return result;
}

auto parse_string_list(const nlohmann::json& value) -> std::vector<std::string>
{
  std::vector<std::string> result;
  if (!value.is_array()) {
    return result;
  }
  for (const auto& item : value) {
    result.push_back(parse_string(item, ""));
  }
  return result;
}

auto setConfigParseError(Config& config, const std::string& json_file, const char* key, const nlohmann::json& value, const std::string& expected_type) -> bool
{
  config.set_last_error("invalid " + expected_type + " value for key \"" + std::string(key) + "\" in " + json_file + ": " + value.dump());
  CTSLOG.warn(Loc::current(), "CTS config parse failed: ", config.get_last_error());
  return false;
}

auto ApplyDoubleIfPresent(const nlohmann::json& json, const char* key, Config& config, void (Config::*setter)(double), const std::string& json_file) -> bool
{
  if (json.contains(key)) {
    const auto parsed = parse_double(json.at(key));
    if (!parsed.has_value()) {
      return setConfigParseError(config, json_file, key, json.at(key), "numeric");
    }
    (config.*setter)(*parsed);
  }
  return true;
}

auto ApplyUnsignedIfPresent(const nlohmann::json& json, const char* key, Config& config, void (Config::*setter)(unsigned), const std::string& json_file) -> bool
{
  if (json.contains(key)) {
    const auto parsed = parse_unsigned(json.at(key));
    if (!parsed.has_value()) {
      return setConfigParseError(config, json_file, key, json.at(key), "unsigned integer");
    }
    (config.*setter)(*parsed);
  }
  return true;
}

auto ApplyBoolIfPresent(const nlohmann::json& json, const char* key, Config& config, void (Config::*setter)(bool), const std::string& json_file) -> bool
{
  if (json.contains(key)) {
    const auto parsed = parse_bool(json.at(key));
    if (!parsed.has_value()) {
      return setConfigParseError(config, json_file, key, json.at(key), "boolean");
    }
    (config.*setter)(*parsed);
  }
  return true;
}

auto ApplyRoutingLayersIfPresent(const nlohmann::json& json, Config& config, const std::string& json_file) -> bool
{
  if (json.contains("routing_layer")) {
    auto routing_layers = parse_unsigned_list(json.at("routing_layer"));
    if (!routing_layers.has_value()) {
      return setConfigParseError(config, json_file, "routing_layer", json.at("routing_layer"), "unsigned integer list");
    }
    if (!routing_layers->empty()) {
      config.set_routing_layers(*routing_layers);
    }
  }
  return true;
}

auto ApplyBufferTypesIfPresent(const nlohmann::json& json, Config& config) -> void
{
  if (json.contains("buffer_type")) {
    const auto types = parse_string_list(json.at("buffer_type"));
    config.set_buffer_types(types);
    config.set_clock_buffer_types(types);
  }
}

auto ApplyClockCellPolicyConfig(const nlohmann::json& json, Config& config) -> void
{
  const auto apply = [&](const char* key, auto setter) -> void {
    if (json.contains(key)) {
      (config.*setter)(parse_string_list(json.at(key)));
    }
  };
  apply("clock_buffer_types", &Config::set_clock_buffer_types);
  apply("clock_inverter_types", &Config::set_clock_inverter_types);
  apply("clock_gate_types", &Config::set_clock_gate_types);
  apply("vt_class_order", &Config::set_vt_class_order);
}

auto ParseRcModelConfig(const nlohmann::json& json, Config& config, const std::string& json_file) -> bool
{
  for (const auto& key : {"captab_file", "itf_file", "layer_map_file"}) {
    if (json.contains(key)) {
      const auto path = parse_string(json.at(key), "");
      if (path.empty()) {
        config.set_last_error(std::string("configured ") + key + " must not be empty");
        return false;
      }
      if (key == std::string("captab_file"))
        config.set_captab_file(path);
      if (key == std::string("itf_file"))
        config.set_itf_file(path);
      if (key == std::string("layer_map_file"))
        config.set_layer_map_file(path);
    }
  }
  if (json.contains("rc_corner"))
    config.set_rc_corner(parse_string(json.at("rc_corner"), "typ"));
  if (json.contains("rc_temperature_c")) {
    const auto temperature = parse_double(json.at("rc_temperature_c"));
    if (!temperature.has_value() || !std::isfinite(*temperature)) {
      config.set_last_error("invalid rc_temperature_c in " + json_file);
      return false;
    }
    config.set_rc_temperature_c(*temperature);
  }
  if (RcModelProvider::hasExternalArtifact(config.rcModelOptions())) {
    try {
      (void) RcModelProvider::create(config.rcModelOptions());
    } catch (const std::exception& error) {
      config.set_last_error("invalid configured RC provider: " + std::string(error.what()));
      CTSLOG.warn(Loc::current(), config.get_last_error());
      return false;
    }
  }
  return true;
}

}  // namespace

auto Config::init(const std::string& config_file) -> bool
{
  reset();
  return parse(config_file);
}

auto Config::parse(const std::string& json_file) -> bool
{
  _last_error.clear();
  _warnings.clear();

  std::ifstream ifs(json_file);
  if (!ifs) {
    set_last_error("failed to open iCTS config file: " + json_file);
    CTSLOG.warn(Loc::current(), get_last_error());
    return false;
  }

  nlohmann::json json;
  try {
    ifs >> json;
  } catch (const nlohmann::json::exception& error) {
    set_last_error("failed to parse iCTS config file " + json_file + ": " + std::string(error.what()));
    CTSLOG.warn(Loc::current(), get_last_error());
    return false;
  }

  if (!json.is_object()) {
    set_last_error("iCTS config root must be a JSON object: " + json_file);
    CTSLOG.warn(Loc::current(), get_last_error());
    return false;
  }

  for (const auto& item : json.items()) {
    const auto& key = item.key();
    if (containsKey(kSupportedConfigKeys, key)) {
      continue;
    }
    if (containsKey(kRetiredConfigKeys, key)) {
      _warnings.push_back("retired config key \"" + key + "\" in " + json_file
                          + " has no effect in this iCTS version; remove the override to acknowledge migration.");
    } else {
      _warnings.push_back(buildInvalidConfigKeyWarning(key, json_file));
    }
    CTSLOG.warn(Loc::current(), "CTS config warning: ", _warnings.back());
  }

  if (!ApplyDoubleIfPresent(json, "skew_bound", *this, &Config::set_skew_bound, json_file)) {
    return false;
  }
  if (!ApplyDoubleIfPresent(json, "max_buf_tran", *this, &Config::set_max_buf_tran, json_file)) {
    return false;
  }
  if (!ApplyDoubleIfPresent(json, "root_input_slew", *this, &Config::set_root_input_slew, json_file)) {
    return false;
  }
  if (!ApplyDoubleIfPresent(json, "max_sink_tran", *this, &Config::set_max_sink_tran, json_file)) {
    return false;
  }
  if (!ApplyDoubleIfPresent(json, "max_cap", *this, &Config::set_max_cap, json_file)) {
    return false;
  }
  if (!ApplyUnsignedIfPresent(json, "max_fanout", *this, &Config::set_max_fanout, json_file)) {
    return false;
  }
  if (!ApplyRoutingLayersIfPresent(json, *this, json_file)) {
    return false;
  }
  ApplyBufferTypesIfPresent(json, *this);
  ApplyClockCellPolicyConfig(json, *this);
  if (!ApplyDoubleIfPresent(json, "wire_width", *this, &Config::set_wire_width, json_file)) {
    return false;
  }
  if (!ParseRcModelConfig(json, *this, json_file))
    return false;
  if (!ApplyBoolIfPresent(json, "enable_clock_gate_resize", *this, &Config::set_enable_clock_gate_resize, json_file)) {
    return false;
  }
  if (json.contains("sink_latency_file")) {
    const std::string latency_file = parse_string(json.at("sink_latency_file"), "");
    if (!latency_file.empty()) {
      set_sink_latency_file(latency_file);
      std::ifstream lfs(latency_file);
      if (!lfs) {
        set_last_error("failed to open sink_latency_file: " + latency_file);
        CTSLOG.warn(Loc::current(), get_last_error());
        return false;
      }
      nlohmann::json ljson;
      try {
        lfs >> ljson;
      } catch (const nlohmann::json::exception& error) {
        set_last_error("failed to parse sink_latency_file " + latency_file + ": " + std::string(error.what()));
        CTSLOG.warn(Loc::current(), get_last_error());
        return false;
      }
      if (!ljson.is_object()) {
        set_last_error("sink_latency_file root must be a JSON object: " + latency_file);
        CTSLOG.warn(Loc::current(), get_last_error());
        return false;
      }
      std::unordered_map<std::string, double> offsets;
      offsets.reserve(ljson.size());
      double min_off = 0.0;
      double max_off = 0.0;
      for (const auto& [pin, val] : ljson.items()) {
        const auto parsed = parse_double(val);
        if (parsed && std::isfinite(*parsed)) {
          offsets.emplace(pin, *parsed);
          min_off = std::min(min_off, *parsed);
          max_off = std::max(max_off, *parsed);
        }
      }
      const std::size_t count = offsets.size();
      set_sink_latency_offsets_ns(std::move(offsets));
      CTSLOG.info(Loc::current(), "Loaded useful-skew sink targets from ", latency_file, ": pins=", count, ", min_offset_ps=", min_off * 1000.0,
                  ", max_offset_ps=", max_off * 1000.0, ", span_ps=", (max_off - min_off) * 1000.0);
    }
  }
  SanitizeExposedValues();
  return true;
}

auto Config::SanitizeExposedValues() -> void
{
  const auto fall_back = [&](const char* key, double configured, double fallback, const char* requirement) -> double {
    _warnings.push_back(std::string(key) + ": configured " + std::to_string(configured) + " is outside " + requirement + "; using " + std::to_string(fallback));
    CTSLOG.warn(Loc::current(), "CTS config warning: ", _warnings.back());
    return fallback;
  };

  if (!std::isfinite(_skew_bound) || _skew_bound <= 0.0) {
    _skew_bound = fall_back("skew_bound", _skew_bound, kDefaultSkewBoundNs, "(0, inf) ns");
  }
  if (!std::isfinite(_max_buf_tran) || _max_buf_tran <= 0.0) {
    // A missing bound is derived from Liberty; an unusable one is not derived, it is
    // replaced, so the two cases stay distinguishable.
    _max_buf_tran = fall_back("max_buf_tran", _max_buf_tran, kDefaultMaxBufTranNs, "(0, inf) ns");
    _has_max_buf_tran = true;
  }
  if (!std::isfinite(_root_input_slew) || _root_input_slew < 0.0) {
    _root_input_slew = fall_back("root_input_slew", _root_input_slew, kDefaultRootInputSlewNs, "[0, inf) ns");
  }
  if (!std::isfinite(_max_sink_tran) || _max_sink_tran < 0.0) {
    _max_sink_tran = fall_back("max_sink_tran", _max_sink_tran, kDefaultMaxSinkTranNs, "[0, inf) ns");
  }
  if (_has_max_cap && (!std::isfinite(_max_cap) || _max_cap <= 0.0)) {
    _max_cap = fall_back("max_cap", _max_cap, kDefaultMaxCapPf, "(0, inf) pF");
  }
  if (_max_fanout < kMinFanout || _max_fanout > kMaxFanout) {
    _warnings.push_back("max_fanout: configured " + std::to_string(_max_fanout) + " is outside [" + std::to_string(kMinFanout) + ", "
                        + std::to_string(kMaxFanout) + "]; using " + std::to_string(kDefaultMaxFanout));
    CTSLOG.warn(Loc::current(), "CTS config warning: ", _warnings.back());
    _max_fanout = kDefaultMaxFanout;
  }
}

}  // namespace icts

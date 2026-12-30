#pragma once

#include <any>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <string_view>

namespace ircx::detail {

inline std::string stripLeadingDashes(std::string_view raw_key)
{
  while (!raw_key.empty() && raw_key.front() == '-') {
    raw_key.remove_prefix(1);
  }
  return std::string(raw_key);
}

inline const std::any* findOptionValue(const std::map<std::string, std::any>& config_map, std::string_view bare_key)
{
  const std::string k1 = "-" + std::string(bare_key);
  if (auto it = config_map.find(k1); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  const std::string k2 = "--" + std::string(bare_key);
  if (auto it = config_map.find(k2); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  const std::string k3(bare_key);
  if (auto it = config_map.find(k3); it != config_map.end() && it->second.has_value()) {
    return &it->second;
  }
  return nullptr;
}

inline bool parseAnyBool(const std::any& val, bool& out)
{
  if (val.type() == typeid(bool)) {
    out = std::any_cast<bool>(val);
    return true;
  }
  if (val.type() == typeid(int)) {
    const int v = std::any_cast<int>(val);
    if (v == 0 || v == 1) {
      out = (v != 0);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    std::string s = std::any_cast<std::string>(val);
    for (char& ch : s) {
      ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    if (s == "1" || s == "true" || s == "on" || s == "yes") {
      out = true;
      return true;
    }
    if (s == "0" || s == "false" || s == "off" || s == "no") {
      out = false;
      return true;
    }
  }
  return false;
}

inline bool parseAnyInt(const std::any& val, int& out)
{
  if (val.type() == typeid(int)) {
    out = std::any_cast<int>(val);
    return true;
  }
  if (val.type() == typeid(std::int64_t)) {
    const auto v = std::any_cast<std::int64_t>(val);
    if (v >= std::numeric_limits<int>::min() && v <= std::numeric_limits<int>::max()) {
      out = static_cast<int>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    try {
      std::size_t idx = 0;
      const long long v = std::stoll(s, &idx);
      if (idx == s.size() && v >= std::numeric_limits<int>::min() && v <= std::numeric_limits<int>::max()) {
        out = static_cast<int>(v);
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

inline bool parseAnyUInt64(const std::any& val, std::uint64_t& out)
{
  if (val.type() == typeid(std::uint64_t)) {
    out = std::any_cast<std::uint64_t>(val);
    return true;
  }
  if (val.type() == typeid(std::size_t)) {
    out = static_cast<std::uint64_t>(std::any_cast<std::size_t>(val));
    return true;
  }
  if (val.type() == typeid(int)) {
    const int v = std::any_cast<int>(val);
    if (v >= 0) {
      out = static_cast<std::uint64_t>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::int64_t)) {
    const auto v = std::any_cast<std::int64_t>(val);
    if (v >= 0) {
      out = static_cast<std::uint64_t>(v);
      return true;
    }
    return false;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    if (s.empty() || s.find('-') != std::string::npos) {
      return false;
    }
    try {
      std::size_t idx = 0;
      const unsigned long long v = std::stoull(s, &idx);
      if (idx == s.size()) {
        out = static_cast<std::uint64_t>(v);
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

inline bool parseAnyDouble(const std::any& val, double& out)
{
  if (val.type() == typeid(double)) {
    out = std::any_cast<double>(val);
    return std::isfinite(out);
  }
  if (val.type() == typeid(int)) {
    out = static_cast<double>(std::any_cast<int>(val));
    return true;
  }
  if (val.type() == typeid(std::int64_t)) {
    out = static_cast<double>(std::any_cast<std::int64_t>(val));
    return true;
  }
  if (val.type() == typeid(std::uint64_t)) {
    out = static_cast<double>(std::any_cast<std::uint64_t>(val));
    return true;
  }
  if (val.type() == typeid(std::string)) {
    const std::string& s = std::any_cast<std::string>(val);
    try {
      std::size_t idx = 0;
      const double v = std::stod(s, &idx);
      if (idx == s.size() && std::isfinite(v)) {
        out = v;
        return true;
      }
    } catch (...) {
      return false;
    }
  }
  return false;
}

inline bool parseAnyString(const std::any& val, std::string& out)
{
  if (val.type() == typeid(std::string)) {
    out = std::any_cast<std::string>(val);
    return true;
  }
  return false;
}

}  // namespace ircx::detail

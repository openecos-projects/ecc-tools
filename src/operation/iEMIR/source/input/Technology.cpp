// SPDX-License-Identifier: MulanPSL-2.0
#include "Technology.hpp"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace iemir {
namespace {

std::string toUpperAscii(std::string_view text)
{
  std::string result;
  result.reserve(text.size());
  for (unsigned char ch : text) {
    result.push_back(static_cast<char>(std::toupper(ch)));
  }
  return result;
}

bool parseFiniteDouble(const std::string& text, double& value)
{
  errno = 0;
  char* end = nullptr;
  value = std::strtod(text.c_str(), &end);
  while (end != nullptr && std::isspace(static_cast<unsigned char>(*end))) {
    ++end;
  }
  return end != text.c_str() && end != nullptr && *end == '\0' && errno != ERANGE && std::isfinite(value);
}

std::vector<std::string> tokenizeTechnologyFile(const std::filesystem::path& file_path)
{
  std::ifstream input(file_path);
  if (!input) {
    throw std::runtime_error("Cannot open technology file: " + file_path.string());
  }
  std::vector<std::string> tokens;
  std::string token;
  std::string line;
  while (std::getline(input, line)) {
    if (const auto comment_pos = line.find('#'); comment_pos != std::string::npos) {
      line.erase(comment_pos);
    }
    for (char ch : line) {
      if (ch == '{' || ch == '}') {
        if (!token.empty()) {
          tokens.push_back(std::move(token));
          token.clear();
        }
        tokens.emplace_back(1, ch);
      } else if (std::isspace(static_cast<unsigned char>(ch))) {
        if (!token.empty()) {
          tokens.push_back(std::move(token));
          token.clear();
        }
      } else {
        token.push_back(ch);
      }
    }
    if (!token.empty()) {
      tokens.push_back(std::move(token));
      token.clear();
    }
  }
  if (input.bad()) {
    throw std::runtime_error("Failed while reading technology file: " + file_path.string());
  }
  return tokens;
}

template <typename KeyValueFn>
std::size_t walkBraceBlock(const std::vector<std::string>& tokens, std::size_t open_brace_idx,
                           const std::string& error_context, KeyValueFn&& on_entry)
{
  std::size_t cursor = open_brace_idx + 1;
  int depth = 1;
  while (cursor < tokens.size() && depth > 0) {
    const std::string& tok = tokens[cursor];
    if (tok == "{") {
      ++depth;
    } else if (tok == "}") {
      --depth;
    } else if (depth == 1 && cursor + 1 < tokens.size()) {
      if (on_entry(toUpperAscii(tok), tokens[cursor + 1])) {
        ++cursor;
      }
    }
    ++cursor;
  }
  if (depth != 0) {
    throw std::runtime_error("Unterminated " + error_context);
  }
  return cursor - 1;
}

MetalRule parseMetalBlock(const std::vector<std::string>& tokens, std::size_t open_brace_idx,
                          const std::string& rule_name, const std::filesystem::path& file_path, std::size_t& close_idx)
{
  MetalRule metal;
  metal.name = rule_name;
  close_idx = walkBraceBlock(tokens, open_brace_idx, "METAL block for " + rule_name + " in " + file_path.string(),
                             [&](const std::string& key, const std::string& raw_val) {
                               double value = 0.0;
                               if (!parseFiniteDouble(raw_val, value)) {
                                 return false;
                               }
                               if (key == "EM") {
                                 metal.has_em_rule = true;
                                 metal.em_limit_ma_per_um = value;
                                 return true;
                               }
                               if (key == "EM_ADJUST") {
                                 metal.em_adjust_um = value;
                                 return true;
                               }
                               if (key == "RESISTANCE") {
                                 metal.resistance_per_square = value;
                                 return true;
                               }
                               if (key == "TNOM") {
                                 metal.tnom_c = value;
                                 return true;
                               }
                               if (key == "COEFF_RT1") {
                                 metal.coeff_rt1 = value;
                                 return true;
                               }
                               if (key == "COEFF_RT2") {
                                 metal.coeff_rt2 = value;
                                 return true;
                               }
                               return false;
                             });
  return metal;
}

ViaRule parseViaBlock(const std::vector<std::string>& tokens, std::size_t open_brace_idx, const std::string& rule_name,
                      const std::filesystem::path& file_path, std::size_t& close_idx)
{
  ViaRule via;
  via.name = rule_name;
  close_idx = walkBraceBlock(tokens, open_brace_idx, "VIA block for " + rule_name + " in " + file_path.string(),
                             [&](const std::string& key, const std::string& raw_val) {
                               if (key == "LOWERLAYER") {
                                 via.lower_layer = raw_val;
                                 return true;
                               }
                               if (key == "UPPERLAYER") {
                                 via.upper_layer = raw_val;
                                 return true;
                               }
                               double value = 0.0;
                               if (!parseFiniteDouble(raw_val, value)) {
                                 return false;
                               }
                               if (key == "EM") {
                                 via.has_em_rule = true;
                                 via.em_limit_ma = value;
                                 return true;
                               }
                               if (key == "RESISTANCE") {
                                 via.resistance_per_cut = value;
                                 return true;
                               }
                               return false;
                             });
  return via;
}

}  // namespace

void Technology::addMetalRule(MetalRule rule)
{
  if (rule.name.empty() || (!rule.has_em_rule && rule.resistance_per_square <= 0.0)) {
    return;
  }
  const std::string key = rule.name;
  auto [it, inserted] = _metal_rules.emplace(key, std::move(rule));
  if (!inserted) {
    throw std::runtime_error("Duplicate technology metal rule: " + it->second.name);
  }
}

void Technology::addViaRule(ViaRule rule)
{
  if (rule.name.empty() || (!rule.has_em_rule && rule.resistance_per_cut <= 0.0)) {
    return;
  }
  const std::string key = rule.name;
  auto [it, inserted] = _via_rules.emplace(key, std::move(rule));
  if (!inserted) {
    throw std::runtime_error("Duplicate technology via rule: " + it->second.name);
  }
}

const MetalRule* Technology::findMetal(std::string_view layer_name) const
{
  const auto it = _metal_rules.find(layer_name);
  return it == _metal_rules.end() ? nullptr : &it->second;
}

const ViaRule* Technology::findVia(std::string_view cut_layer_name) const
{
  const auto it = _via_rules.find(cut_layer_name);
  return it == _via_rules.end() ? nullptr : &it->second;
}

bool Technology::hasAnyEmRule() const
{
  for (const auto& [key, rule] : _metal_rules) {
    if (rule.has_em_rule) {
      return true;
    }
  }
  for (const auto& [key, rule] : _via_rules) {
    if (rule.has_em_rule) {
      return true;
    }
  }
  return false;
}

Technology Technology::parseFile(const std::filesystem::path& file_path)
{
  if (file_path.empty() || !std::filesystem::is_regular_file(file_path)) {
    throw std::runtime_error("Technology file is missing: " + file_path.string());
  }
  Technology tech;
  tech.setSourcePath(file_path);

  const auto tokens = tokenizeTechnologyFile(file_path);
  for (std::size_t idx = 0; idx < tokens.size(); ++idx) {
    const std::string head = toUpperAscii(tokens[idx]);
    if (head == "HALF_NODE_SCALE_FACTOR" && idx + 1 < tokens.size()) {
      double scale = 0.0;
      if (parseFiniteDouble(tokens[idx + 1], scale) && scale > 0.0) {
        tech.setHalfNodeScaleFactor(scale);
      }
      ++idx;
      continue;
    }
    if (head == "METAL" && idx + 2 < tokens.size() && tokens[idx + 2] == "{") {
      std::size_t close_idx = idx + 2;
      tech.addMetalRule(parseMetalBlock(tokens, idx + 2, tokens[idx + 1], file_path, close_idx));
      idx = close_idx;
      continue;
    }
    if (head == "VIA" && idx + 2 < tokens.size() && tokens[idx + 2] == "{") {
      std::size_t close_idx = idx + 2;
      tech.addViaRule(parseViaBlock(tokens, idx + 2, tokens[idx + 1], file_path, close_idx));
      idx = close_idx;
      continue;
    }
    if (tokens[idx] == "{") {
      idx = walkBraceBlock(tokens, idx, "block in technology file: " + file_path.string(),
                           [](const std::string&, const std::string&) { return false; });
    }
  }

  return tech;
}

}  // namespace iemir

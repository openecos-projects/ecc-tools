// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <string_view>

namespace iemir {

struct MetalRule
{
  std::string name;
  double resistance_per_square = 0.0;
  double tnom_c = 25.0;
  double coeff_rt1 = 0.0;
  double coeff_rt2 = 0.0;
  bool has_em_rule = false;
  double em_limit_ma_per_um = 0.0;
  double em_adjust_um = 0.0;

  double resistancePerSquareAt(double temperature_c) const
  {
    const double delta_t = temperature_c - tnom_c;
    return resistance_per_square * (1.0 + coeff_rt1 * delta_t + coeff_rt2 * delta_t * delta_t);
  }
};

struct ViaRule
{
  std::string name;
  double resistance_per_cut = 0.0;
  bool has_em_rule = false;
  double em_limit_ma = 0.0;
  std::string lower_layer;
  std::string upper_layer;
};

class Technology
{
 public:
  static Technology parseFile(const std::filesystem::path& file_path);

  void setSourcePath(std::filesystem::path path) { _source_path = std::move(path); }
  void setHalfNodeScaleFactor(double factor) { _half_node_scale_factor = factor; }
  void addMetalRule(MetalRule rule);
  void addViaRule(ViaRule rule);

  const std::filesystem::path& sourcePath() const { return _source_path; }
  double halfNodeScaleFactor() const { return _half_node_scale_factor; }
  const MetalRule* findMetal(std::string_view layer_name) const;
  const ViaRule* findVia(std::string_view cut_layer_name) const;
  const std::map<std::string, MetalRule, std::less<>>& metalRules() const { return _metal_rules; }
  const std::map<std::string, ViaRule, std::less<>>& viaRules() const { return _via_rules; }
  std::size_t metalRuleCount() const { return _metal_rules.size(); }
  std::size_t viaRuleCount() const { return _via_rules.size(); }
  bool hasAnyEmRule() const;

 private:
  std::filesystem::path _source_path;
  double _half_node_scale_factor = 1.0;
  std::map<std::string, MetalRule, std::less<>> _metal_rules;
  std::map<std::string, ViaRule, std::less<>> _via_rules;
};

}  // namespace iemir

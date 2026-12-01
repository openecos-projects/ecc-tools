// SPDX-License-Identifier: MulanPSL-2.0

#include "AntennaDisplay.h"

#include <cstdio>
#include <filesystem>

#include "ACViolation.hpp"
#include "GeometryDisplayWriter.h"

namespace imj {

void writeAntennaDisplay(const std::map<std::string, std::any>& config, int32_t dbu, std::span<const ACViolation> violations)
try {
  std::filesystem::path path;
  if (const auto step = config.find("-step_json"); step != config.end()) {
    path = std::any_cast<const std::string&>(step->second);
  }
  if (path.empty()) {
    const auto report = config.find("-antenna_report_file");
    if (report == config.end()) return;
    path = std::any_cast<const std::string&>(report->second);
  }
  path.replace_extension(".gdisplay");
  using Writer = ecc::geometry::GeometryDisplayWriter;
  Writer display(path, {{"kind", "antenna"}, {"key", "antenna"}, {"label", "Antenna violations"},
                        {"coordinate_unit", "dbu"}, {"dbu_per_micron", dbu}}, Writer::Encoding::kRecords);
  for (const auto& v : violations) {
    display.record({{"net", v.net_name}, {"layer", v.layer_name}, {"type", GetACViolationTypeName()(v.type)},
                    {"pin", v.pin_name}, {"instance", v.instance_name}, {"ratio", v.ratio}, {"threshold", v.threshold},
                    {"gate_area", v.gate_area}, {"diffusion_area", v.diff_area}, {"metal_area", v.metal_area},
                    {"side_area", v.side_area}, {"cut_area", v.cut_area},
                    {"location", {{"lx", v.bbox_lx}, {"ly", v.bbox_ly}, {"hx", v.bbox_hx}, {"hy", v.bbox_hy}}}});
  }
  display.finish();
} catch (const std::exception& e) {
  std::fprintf(stderr, "Warning: Antenna display export failed: %s\n", e.what());
}

}  // namespace imj

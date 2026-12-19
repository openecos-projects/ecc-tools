#pragma once

#include <vector>

#include "sfs/core/Types.hpp"
#include "sfs/fdm/FDMConfig.hpp"

namespace sfs::fdm {

std::vector<double> deduplicate_anchors(std::vector<double> anchors, double eps = 1e-6);

void subdivide_interval_uniform(double a,
                                double b,
                                double max_step,
                                std::vector<double>& out_coords);

void subdivide_interval(double a,
                        double b,
                        double h_min,
                        double stretch_ratio,
                        double h_max,
                        std::vector<double>& out_coords);

std::vector<double> build_axis_1d(const std::vector<double>& raw_anchors,
                                  const GridConfig& grid_cfg = GridConfig{});

double lookup_eps_at_z(const std::vector<DielectricLayer>& diel_layers,
                       double z_mid,
                       double background_er = 1.0);

}  // namespace sfs::fdm

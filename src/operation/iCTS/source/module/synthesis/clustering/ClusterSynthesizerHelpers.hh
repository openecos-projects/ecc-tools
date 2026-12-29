// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
// ***************************************************************************************
#pragma once

#include <string>

#include "ClusterSynthesizer.hh"

namespace icts::clustering {

auto SynthPositive(double value) -> bool;
auto SynthNonnegative(double value) -> bool;
auto SynthValidPoint(const Point<int>& point) -> bool;
auto SynthValidInput(const ClusterSynthInput& input) -> bool;
auto SynthFailure(std::string reason) -> ClockBuildResult;

}  // namespace icts::clustering

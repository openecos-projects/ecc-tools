#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "ircx/itf/Table.hpp"

namespace ircx::itf {

struct LayerRef
{
  enum class Kind
  {
    kConductor,
    kDielectric,
    kVia,
    kTsv
  };
  Kind kind;
  std::size_t index;
};

// Each index addresses the corresponding vector in Technology. An attached
// coating spans its host's local envelope. Neither coatings nor damage
// introduce extra planar slabs.
struct Elevation
{
  std::size_t index;
  double z0;
  double z1;
};

struct ViaElevation : Elevation
{
  std::string lower_layer;
  std::string upper_layer;
};

struct NominalStack
{
  // Stable bottom-to-top order, including coincident layers and zero-height spacers.
  std::vector<Elevation> dielectrics;
  // Indices into dielectrics in deposition order. Overlapping films can start
  // below their predecessors, so this order also defines tie breaking.
  std::vector<std::size_t> dielectric_deposition_order;
  std::vector<Elevation> conductors;
  std::vector<ViaElevation> vias;
  std::vector<EvaluationIssue> evaluation_issues;
};

}  // namespace ircx::itf

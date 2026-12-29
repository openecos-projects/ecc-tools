#pragma once

#include <optional>

#include "FieldLayer.hpp"
#include "FieldStack.hpp"
#include "sfs/core/Scene.hpp"

namespace ircx::field_solver {

struct CaptabSceneRequest
{
  const FieldLayer* master = nullptr;
  const FieldReferencePlane* lower_plane = nullptr;
  const FieldReferencePlane* upper_plane = nullptr;
  double master_width_si_um = 0.0;
  double left_gap_si_um = -1.0;   // < 0 denotes absent left neighbor
  double right_gap_si_um = -1.0;  // < 0 denotes absent right neighbor
  double plane_width_si_um = 100.0;
  // Place lower/upper planes in scene.conductors (0V) rather than scene.ground_shields
  // so FDM2D reports exact separate c_below, c_above, and c_ground components.
  bool separate_vertical_conductors = false;
  // Apply master->side_tangent trapezoid slicing when non-zero (false uses rectangular wires).
  bool apply_side_tangent = true;
  // Optional fixed symmetric domain with zl=Grounded and xl/xr/zr=Neumann.
  std::optional<sfs::Box2D> explicit_domain;
};

struct BuiltCaptabScene2D
{
  sfs::Scene2D scene;
  int left_cond_id = -1;
  int right_cond_id = -1;
  int below_cond_id = -1;
  int above_cond_id = -1;
};

class CaptabSceneFactory
{
 public:
  // Build a 2D cross-section Scene2D in post-shrink silicon micrometers.
  static BuiltCaptabScene2D build(const FieldStack& stack, const CaptabSceneRequest& req);
};

}  // namespace ircx::field_solver

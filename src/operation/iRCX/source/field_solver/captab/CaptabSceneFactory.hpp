#pragma once

#include "FieldLayer.hpp"
#include "FieldStack.hpp"
#include "sfs/core/Scene.hpp"

namespace ircx::field_solver {

struct BuiltCaptabScene2D
{
  sfs::Scene2D scene;
  int left_cond_id = -1;
  int right_cond_id = -1;
};

class CaptabSceneFactory
{
 public:
  // Build 2D cross-section scene in post-shrink silicon micrometers.
  // Master and active left/right same-layer neighbors are placed in scene.conductors;
  // optional lower/upper orthogonal planes are placed in scene.ground_shields (0V).
  static BuiltCaptabScene2D build(const FieldStack& stack,
                                  const FieldLayer& master,
                                  const FieldLayer* lower_plane,
                                  const FieldLayer* upper_plane,
                                  double master_width_si_um,
                                  double left_gap_si_um,
                                  double right_gap_si_um,
                                  double plane_width_si_um);
};

}  // namespace ircx::field_solver

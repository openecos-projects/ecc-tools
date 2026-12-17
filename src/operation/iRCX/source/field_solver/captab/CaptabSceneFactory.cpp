#include "CaptabSceneFactory.hpp"

#include <cmath>

#include "sfs/core/SceneBuilder.hpp"

namespace ircx::field_solver {

BuiltCaptabScene2D CaptabSceneFactory::build(const FieldStack& stack,
                                             const FieldLayer& master,
                                             const FieldLayer* lower_plane,
                                             const FieldLayer* upper_plane,
                                             double master_width_si_um,
                                             double left_gap_si_um,
                                             double right_gap_si_um,
                                             double plane_width_si_um)
{
  BuiltCaptabScene2D out;
  sfs::SceneBuilder2D builder(/*unit_to_um=*/1.0);
  builder.set_background_er(stack.background_er);
  builder.set_boundary(sfs::DomainBoundary2D::chip_default());

  for (const auto& dl : stack.dielectric_layers) {
    builder.add_dielectric_layer(dl.z0, dl.z1, dl.er);
  }

  auto add_wire = [&](const std::string& name, double center_x) -> int {
    const int cid = builder.add_conductor(name);
    if (std::abs(master.side_tangent) > 1e-7) {
      builder.add_trapezoid_box(
          cid, center_x, master_width_si_um, master.z0, master.z1, master.side_tangent, /*num_slices=*/3);
    } else {
      const double half_w = 0.5 * master_width_si_um;
      builder.add_box(cid, center_x - half_w, master.z0, center_x + half_w, master.z1);
    }
    return cid;
  };

  // Conductor 0: master
  (void)add_wire(master.design_name, 0.0);

  // Optional left same-layer neighbor
  if (left_gap_si_um >= 0.0) {
    const double left_center = -(master_width_si_um + left_gap_si_um);
    out.left_cond_id = add_wire("left", left_center);
  }

  // Optional right same-layer neighbor
  if (right_gap_si_um >= 0.0) {
    const double right_center = +(master_width_si_um + right_gap_si_um);
    out.right_cond_id = add_wire("right", right_center);
  }

  // Optional lower/upper orthogonal metal planes (0V reference ground shields)
  const double half_plane = 0.5 * plane_width_si_um;
  if (lower_plane != nullptr) {
    builder.add_ground_box(-half_plane, lower_plane->z0, +half_plane, lower_plane->z1);
  }
  if (upper_plane != nullptr) {
    builder.add_ground_box(-half_plane, upper_plane->z0, +half_plane, upper_plane->z1);
  }

  out.scene = std::move(builder).build();
  return out;
}

}  // namespace ircx::field_solver

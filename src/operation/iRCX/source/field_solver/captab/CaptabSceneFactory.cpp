#include "CaptabSceneFactory.hpp"

#include <cmath>
#include <stdexcept>

#include "sfs/core/SceneBuilder.hpp"

namespace ircx::field_solver {

BuiltCaptabScene2D CaptabSceneFactory::build(const FieldStack& stack, const CaptabSceneRequest& req)
{
  if (req.master == nullptr || !(req.master_width_si_um > 0.0) || !(req.plane_width_si_um > 0.0)) {
    throw std::invalid_argument("CaptabSceneFactory::build: invalid master layer, width, or plane width");
  }
  const FieldLayer& master = *req.master;

  BuiltCaptabScene2D out;
  sfs::SceneBuilder2D builder(/*unit_to_um=*/1.0);
  builder.set_background_er(stack.background_er);
  if (req.explicit_domain.has_value()) {
    sfs::DomainBoundary2D bnd;
    bnd.xl = sfs::BoundaryMode::Neumann;
    bnd.xr = sfs::BoundaryMode::Neumann;
    bnd.zl = sfs::BoundaryMode::Grounded;
    bnd.zr = sfs::BoundaryMode::Neumann;
    bnd.explicit_domain = *req.explicit_domain;
    builder.set_boundary(bnd);
  } else {
    builder.set_boundary(sfs::DomainBoundary2D::chip_default());
  }

  for (const auto& dl : stack.dielectric_layers) {
    builder.add_dielectric_layer(dl.z0, dl.z1, dl.er);
  }

  auto add_wire = [&](const std::string& name, double center_x) -> int {
    const int cid = builder.add_conductor(name);
    if (req.apply_side_tangent && std::abs(master.side_tangent) > 1e-7) {
      builder.add_trapezoid_box(
          cid, center_x, req.master_width_si_um, master.z0, master.z1, master.side_tangent, /*num_slices=*/3);
    } else {
      const double half_w = 0.5 * req.master_width_si_um;
      builder.add_box(cid, center_x - half_w, master.z0, center_x + half_w, master.z1);
    }
    return cid;
  };

  // Conductor 0: master
  (void)add_wire(master.design_name, 0.0);

  if (req.left_gap_si_um >= 0.0) {
    out.left_cond_id = add_wire("left", -(req.master_width_si_um + req.left_gap_si_um));
  }
  if (req.right_gap_si_um >= 0.0) {
    out.right_cond_id = add_wire("right", +(req.master_width_si_um + req.right_gap_si_um));
  }

  const double half_plane = 0.5 * req.plane_width_si_um;
  if (req.lower_plane != nullptr) {
    if (req.separate_vertical_conductors) {
      out.below_cond_id = builder.add_conductor("below");
      builder.add_box(out.below_cond_id, -half_plane, req.lower_plane->z0, +half_plane, req.lower_plane->z1);
    } else {
      builder.add_ground_box(-half_plane, req.lower_plane->z0, +half_plane, req.lower_plane->z1);
    }
  }
  if (req.upper_plane != nullptr) {
    if (req.separate_vertical_conductors) {
      out.above_cond_id = builder.add_conductor("above");
      builder.add_box(out.above_cond_id, -half_plane, req.upper_plane->z0, +half_plane, req.upper_plane->z1);
    } else {
      builder.add_ground_box(-half_plane, req.upper_plane->z0, +half_plane, req.upper_plane->z1);
    }
  }

  out.scene = std::move(builder).build();
  return out;
}

}  // namespace ircx::field_solver

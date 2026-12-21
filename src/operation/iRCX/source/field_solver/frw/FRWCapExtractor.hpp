#pragma once

namespace ircx::field_solver {

class FRWCapExtractor
{
 public:
  // Execute 3D Floating Random Walk capacitance extraction across all configured corners
  // and populate Database::get_rc_data() with edge ground capacitances and reciprocally
  // merged edge-to-edge coupling capacitances.
  static void extract();
};

}  // namespace ircx::field_solver

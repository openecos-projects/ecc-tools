#include "PlaceDBGeometry.h"

#include <algorithm>

#include "IdbNet.h"

namespace python_interface {

using namespace idb;

double intersectDistance(Box const& i1, Box const& i2, bool is_x)
{
  coordinate_type l;
  coordinate_type h;
  if (is_x) {
    l = std::max(i1.xl, i2.xl);
    h = std::min(i1.xh, i2.xh);
  } else {
    l = std::max(i1.yl, i2.yl);
    h = std::min(i1.yh, i2.yh);
  }
  return (l < h) ? (double) h - l : 0;
}

double intersectArea(Box const& b1, Box const& b2)
{
  double dist[2] = {intersectDistance(b1, b2, true), intersectDistance(b1, b2, false)};
  return dist[0] * dist[1];
}

bool isInvailidNet(IdbNet* net, bool with_sta)
{
  if (net == nullptr || net->is_ground() || net->is_power() || net->is_pdn()) {
    return true;
  }
  if (net->get_instance_pin_list() != nullptr && !net->get_instance_pin_list()->get_pin_list().empty()) {
    return false;
  }
  // Keep IO-to-IO feedthrough nets (e.g. `assign aux_o = aux_i;`) when STA
  // is active so constrained endpoints stay in placement pin maps.
  const auto io_pin_count = net->get_io_pins() != nullptr ? net->get_io_pins()->get_pin_list().size() : 0;
  return !(with_sta && io_pin_count >= 2);
}

std::string IdbOrientToString(IdbOrient orient)
{
  switch (orient) {
    case IdbOrient::kNone:
      return "None";
    case IdbOrient::kN_R0:
      return "N_R0";
    case IdbOrient::kW_R90:
      return "W_R90";
    case IdbOrient::kS_R180:
      return "S_R180";
    case IdbOrient::kE_R270:
      return "E_R270";
    case IdbOrient::kFN_MY:
      return "FN_MY";
    case IdbOrient::kFE_MY90:
      return "FE_MY90";
    case IdbOrient::kFS_MX:
      return "FS_MX";
    case IdbOrient::kFW_MX90:
      return "FW_MX90";
    case IdbOrient::kMax:
      return "Max";
    default:
      return "Unknown";
  }
}

std::string IdbDirectionToString(IdbConnectDirection direction)
{
  switch (direction) {
    case IdbConnectDirection::kInput:
      return "INPUT";
    case IdbConnectDirection::kOutput:
      return "OUTPUT";
    case IdbConnectDirection::kOutputTriState:
      return "OUTPUT_TRISTATE";
    case IdbConnectDirection::kInOut:
      return "INOUT";
    case IdbConnectDirection::kFeedThru:
      return "FEEDTHRU";
    default:
      return "UNKNOWN";
  }
}

}  // namespace python_interface

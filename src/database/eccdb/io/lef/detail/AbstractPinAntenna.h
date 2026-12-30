// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <iosfwd>

namespace eccdb {
class PhysicalDesignService;
struct DesignBlockTerm;

namespace lef_export_detail {
void writeAbstractPinAntenna(std::ostream& output, const PhysicalDesignService& physical, const DesignBlockTerm& pin);
}
}  // namespace eccdb

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ifp {

class Database;
class InstancePinShape;
class PGSegment;

// Projects an external design database into iFP's existing work model and
// publishes the completed result. The source and its backing database must
// outlive an active iFP session.
class FPDesignSource
{
 public:
  virtual ~FPDesignSource() = default;
  virtual void wrapDatabase(Database& database, bool use_macro_placement) = 0;
  virtual void output(Database& database) = 0;
  virtual std::vector<InstancePinShape> pgViaShapes(const PGSegment& segment) = 0;
  virtual std::pair<int32_t, int32_t> pgViaMinSize(const std::string& bottom, const std::string& top) = 0;
};

}  // namespace ifp

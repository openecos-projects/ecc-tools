// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace ifp {

class Database;
class Instance;
struct RetainedObstacle;
class InstancePinShape;
class PGSegment;
struct PGDesignCutObstacle;
struct PGCutSpacingRule;

// Projects an external design database into iFP's existing work model and
// publishes the completed result. The source and its backing database must
// outlive an active iFP session.
class FPDesignSource
{
 public:
  virtual ~FPDesignSource() = default;
  virtual bool loadMacroPinShapes(Instance& instance) = 0;
  virtual bool hasExistingPGRouting(const std::string& name) = 0;
  virtual std::vector<RetainedObstacle> retainedRoutingObstacles(const std::set<std::string>& replaced_special_nets) = 0;
  virtual std::pair<int32_t, int32_t> pgViaCutPitch(const std::string& name) = 0;
  virtual void clearCaches() = 0;
  virtual std::vector<PGDesignCutObstacle> designCutObstacles(const std::set<std::string>& replaced_special_nets) = 0;
  virtual PGCutSpacingRule cutLayerSpacingRule(const std::string& cut_layer) = 0;
  virtual std::vector<std::string> pgViaCutLayerNames(const std::string& bottom, const std::string& top) = 0;
  virtual std::vector<InstancePinShape> pgViaCutShapes(const PGSegment& segment) = 0;
  virtual size_t pgViaCutCount(const PGSegment& segment) = 0;
  virtual void wrapDatabase(Database& database, bool use_macro_placement) = 0;
  virtual void output(Database& database) = 0;
  virtual int32_t routingLayerSpacing(const std::string& layer, int32_t width, int32_t parallel_length) = 0;
  virtual std::vector<InstancePinShape> pgViaShapes(const PGSegment& segment) = 0;
  virtual std::pair<int32_t, int32_t> pgViaMinSize(const std::string& bottom, const std::string& top) = 0;
};

}  // namespace ifp

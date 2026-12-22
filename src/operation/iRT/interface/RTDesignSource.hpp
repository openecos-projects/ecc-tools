// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <string>
#include <unordered_set>

namespace irt {

class Config;
class Database;
class DataManager;

// A source projects into the router's existing work model and publishes its
// results. Its database must outlive the attached routing session. Attach or
// detach only outside init/run/destroy (including abort) of that session.
class RTDesignSource
{
 public:
  virtual ~RTDesignSource() = default;
  virtual void wrapDatabase(Database& database, const Config& config, const std::unordered_set<std::string>* eco_dirty_nets) = 0;
  virtual void outputTrackGrid(Database& database) = 0;
  virtual void outputGCellGrid(Database& database) = 0;
  virtual void outputNetList(DataManager& results, const std::unordered_set<std::string>* eco_dirty_nets) = 0;
};

}  // namespace irt

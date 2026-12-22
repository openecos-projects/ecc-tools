// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

namespace ircx {

class Database;

class RCXDesignSource
{
 public:
  virtual ~RCXDesignSource() = default;
  virtual void wrapDatabase(Database& database) = 0;
};

}  // namespace ircx

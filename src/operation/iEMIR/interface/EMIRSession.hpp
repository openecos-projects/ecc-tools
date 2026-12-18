// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <memory>

#include "EMIRConfig.hpp"

namespace iemir {

class Session
{
 public:
  explicit Session(Config config);
  ~Session();

  Session(const Session&) = delete;
  Session& operator=(const Session&) = delete;

  void run();
  const Config& config() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> _impl;
};

}  // namespace iemir

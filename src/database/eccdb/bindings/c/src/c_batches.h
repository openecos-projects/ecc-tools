// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include "c_internal.h"
#include "eccdb_batch.h"

namespace eccdb::c_api {

struct Placement
{
  std::vector<uint64_t> ids;
  std::vector<int32_t> x, y, width, height;
  std::vector<uint8_t> orient, status;
  uint64_t cookie, revision;

  eccdb_placement_arrays_view_t view() const;
};

struct Instances
{
  Placement placement;
  std::vector<uint64_t> master;
  std::vector<int32_t> offsets{0};
  std::string names;
};

}  // namespace eccdb::c_api

struct eccdb_placement_batch
{
  std::shared_ptr<eccdb::c_api::Placement> data;
};

struct eccdb_instance_view_batch
{
  std::shared_ptr<eccdb::c_api::Instances> data;
};

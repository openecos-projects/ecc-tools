// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <eccdb_c/eccdb_types.h>

#include <compare>
#include <cstdint>

namespace eccdb::sdk {

namespace detail {

// The cookie scopes the token to one open database. A valid token can still
// refer to an object that has since been deleted.
template <class AbiId>
class Id
{
 public:
  constexpr Id() noexcept = default;
  explicit constexpr Id(AbiId id) noexcept : _id(id) {}

  [[nodiscard]] constexpr bool valid() const noexcept { return _id.db_cookie != 0; }
  [[nodiscard]] constexpr std::uint64_t raw() const noexcept { return _id.raw; }
  [[nodiscard]] constexpr AbiId abi() const noexcept { return _id; }

  constexpr bool operator==(const Id& other) const noexcept { return _id.db_cookie == other._id.db_cookie && _id.raw == other._id.raw; }

  constexpr std::strong_ordering operator<=>(const Id& other) const noexcept
  {
    if (const auto scope = _id.db_cookie <=> other._id.db_cookie; scope != 0) {
      return scope;
    }
    return _id.raw <=> other._id.raw;
  }

 private:
  AbiId _id{};
};

}  // namespace detail

using InstanceId = detail::Id<eccdb_instance_id_t>;
using NetId = detail::Id<eccdb_net_id_t>;
using ShapeId = detail::Id<eccdb_shape_id_t>;
using LayerId = detail::Id<eccdb_layer_id_t>;
using MasterId = detail::Id<eccdb_master_id_t>;
using ViaId = detail::Id<eccdb_via_id_t>;

}  // namespace eccdb::sdk

// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "spef/SpefParser.hh"

namespace ista {
class Network;

struct SpefElement
{
  std::string node1;
  std::string node2;
  double res_or_cap = 0.;
  bool remote = false;
};

// One D_NET section. No changes reach the timing database until its electrical
// endpoints and connectivity have been checked against the linked network.
struct SpefBinding
{
  enum class Status
  {
    kAccepted,
    kInvalid,
    kConflict
  };

  struct Connection
  {
    std::string name;
    bool internal = false;
  };
  std::vector<Connection> conns;
  std::vector<SpefElement> caps;
  std::vector<SpefElement> ress;
};

struct SpefNetMatch
{
  // In priority order. A port or segment alias is verified by the linked design.
  enum class Rank
  {
    kExact,
    kAlias,
    kFallback
  };
  const std::string* target;
  const spef::Net* source;
  Rank rank;
};

struct SpefNameSyntax
{
  char divider = '/';
  char pin = ':';
  std::string bus = "[]";
  std::span<const std::string> literal_prefixes;
  std::unordered_set<std::string_view> declared_nets;

  bool read(const spef::Exchange& file);
  std::string couplingName(const std::string& name, spef::NameOrigin origin) const;
  SpefNetMatch findNet(const Network& network, const spef::Net& source) const;
  SpefBinding::Status bind(const Network& network, const spef::Net& source, const std::string& target, const std::unordered_set<std::string>* previous,
                           SpefBinding& result) const;
};
}  // namespace ista

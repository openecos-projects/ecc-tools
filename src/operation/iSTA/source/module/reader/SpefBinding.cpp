// SPDX-License-Identifier: MulanPSL-2.0
#include "SpefBinding.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "Logger.hpp"
#include "network/Network.hpp"

namespace ista {

bool SpefNameSyntax::read(const spef::Exchange& file)
{
  literal_prefixes = file.literal_prefixes;
  for (const auto& entry : file.header) {
    if (entry.key != "*DIVIDER" && entry.key != "*DELIMITER" && entry.key != "*BUS_DELIMITER")
      continue;
    std::string value = entry.value;
    std::erase_if(value, [](unsigned char ch) { return std::isspace(ch); });
    if (entry.key == "*BUS_DELIMITER") {
      if (value == "[]" || value == "<>" || value == "{}" || value == "()" || value == ":" || value == ".") {
        bus = value;
        continue;
      }
    } else if (value.size() == 1 && std::string_view("/.:|").find(value.front()) != std::string_view::npos) {
      (entry.key == "*DIVIDER" ? divider : pin) = value.front();
      continue;
    }
    STALOG.warn(Loc::current(), "Ignoring SPEF with invalid ", entry.key, " ", entry.value);
    return false;
  }
  return true;
}

namespace {
bool digits(std::string_view text)
{
  return !text.empty() && std::all_of(text.begin(), text.end(), [](char ch) { return ch >= '0' && ch <= '9'; });
}

// A final quoted numeric (or empty) index in a mapped identifier can
// designate a scalar. Inspect the original digits before map unescaping.
size_t quotedIndexLength(std::string_view prefix)
{
  if (!prefix.ends_with(R"(\])"))
    return 0;
  const auto open = prefix.rfind(R"(\[)");
  if (open == prefix.npos)
    return 0;
  const auto index = prefix.substr(open + 2, prefix.size() - open - 4);
  if (!index.empty() && !digits(index))
    return 0;
  size_t start = open;
  while (start && prefix[start - 1] == '\\')
    --start;
  return (open - start) % 2 == 0 ? prefix.size() - open : 0;
}

struct Name
{
  std::string exact;
  std::string decoded;
  std::vector<size_t> hierarchy_boundaries;
  bool has_pin = false;
  bool numbered = false;
  bool quoted_bracket = false;

  bool isWireOf(std::string_view net) const { return numbered && std::string_view(exact).substr(0, exact.rfind(':')) == net; }
};

// Locate the boundary while escapes and the mapped prefix are still visible.
// The first spelling can identify a literal scalar even when a bus bit with
// the decoded spelling also exists. Only try the second if the first is absent.
Name translate(const SpefNameSyntax& syntax, std::string_view source, spef::NameOrigin origin, bool net, bool instance_path = false)
{
  Name result;
  if (origin.mapped_prefix_length == spef::NameOrigin::kUnresolved || origin.mapped_prefix_length > source.size()
      || origin.literal_prefix_id > syntax.literal_prefixes.size())
    return result;
  size_t separator = source.npos;
  for (size_t i = origin.mapped_prefix_length; i < source.size(); ++i) {
    if (source[i] == '\\') {
      ++i;
    } else if (source[i] == syntax.pin) {
      if (net && syntax.pin != syntax.divider)
        return {};
      if (!net) {
        separator = i;
        if (syntax.pin != syntax.divider || origin.mapped_prefix_length)
          break;
      }
    }
  }
  result.has_pin = separator != source.npos;
  result.numbered = result.has_pin && digits(source.substr(separator + 1));
  const auto prefix = source.substr(0, origin.mapped_prefix_length);
  const std::string_view original = origin.literal_prefix_id ? std::string_view(syntax.literal_prefixes[origin.literal_prefix_id - 1]) : prefix;
  const auto quoted = quotedIndexLength(original);
  result.exact.reserve(source.size());
  result.decoded.reserve(source.size());
  for (size_t i = 0; i < source.size(); ++i) {
    char ch = source[i];
    if (ch == '\\' && i + 1 < source.size()) {
      ch = source[++i];
      if (ch == '[')
        result.quoted_bracket = true;
      if (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_') {
        result.exact += '\\';
        result.decoded += '\\';
      } else if (i < prefix.size() && prefix.size() - i <= quoted && (ch == '[' || ch == ']')) {
        result.exact += '\\';
        // Restoring the literal form is a single alternative for the whole
        // prefix. Do not mix it with independently decoded brackets.
        if (origin.literal_prefix_id)
          result.decoded += '\\';
      }
      if (instance_path && !result.has_pin && ch == '/')
        result.hierarchy_boundaries.push_back(result.decoded.size());
      if (ch == syntax.divider && i >= origin.mapped_prefix_length)
        ch = '/';
    } else if (i == separator) {
      ch = ':';
    } else if (ch == syntax.divider) {
      if (!net && !result.has_pin)
        result.hierarchy_boundaries.push_back(result.decoded.size());
      if (i < prefix.size()) {
        result.exact += ch;
        result.decoded += '/';
        continue;
      }
      ch = '/';
    } else if (syntax.bus.size() == 2 && ch == syntax.bus[0] && ch != '[') {
      const auto end = source.find(syntax.bus[1], i + 1);
      if (end != source.npos && digits(source.substr(i + 1, end - i - 1))) {
        const auto begin = result.decoded.size();
        result.decoded += '[';
        result.decoded += source.substr(i + 1, end - i - 1);
        result.decoded += ']';
        result.exact += i < prefix.size() ? source.substr(i, end - i + 1) : std::string_view(result.decoded).substr(begin);
        i = end;
        continue;
      }
    }
    result.exact += ch;
    result.decoded += ch;
  }
  return result;
}

// Only the prefix came from NAME_MAP. Keep the suffix and its separator
// intact, even when the literal prefix is longer than the expanded one.
Name literalName(const SpefNameSyntax& syntax, std::string_view token, spef::NameOrigin origin, bool net)
{
  const auto& prefix = syntax.literal_prefixes[origin.literal_prefix_id - 1];
  const auto suffix = token.substr(origin.mapped_prefix_length);
  origin.mapped_prefix_length = prefix.size();
  origin.literal_prefix_id = 0;
  return translate(syntax, std::string(prefix).append(suffix), origin, net);
}

}  // namespace

std::string SpefNameSyntax::couplingName(const std::string& name, spef::NameOrigin origin) const
{
  return translate(*this, name, origin, false).decoded;
}

SpefNetMatch SpefNameSyntax::findNet(const Network& network, const spef::Net& source) const
{
  using Rank = SpefNetMatch::Rank;
  const auto lookup = [&](const std::string& key, Rank rank) -> SpefNetMatch {
    const auto& nets = network.nets();
    auto it = nets.find(key);
    if (it != nets.end())
      return {&it->first, &source, rank};
    const auto alias = network.netSegments().find(key);
    if (alias != network.netSegments().end() && alias->second.error.empty())
      it = nets.find(alias->second.physical_net);
    if (it == nets.end()) {
      // An assign can leave the extracted port and linked wire with different names.
      const auto port = network.pins().find(key);
      if (port != network.pins().end() && port->second.get_is_port())
        it = nets.find(port->second.get_net_name(network.strings()));
    }
    return {it == nets.end() ? nullptr : &it->first, &source, rank == Rank::kExact ? Rank::kAlias : rank};
  };
  const auto match = [&](const Name& name, Rank rank) {
    auto result = lookup(name.exact, rank);
    return result.target || name.exact == name.decoded ? result : lookup(name.decoded, Rank::kFallback);
  };
  const auto name = translate(*this, source.name, source.origin, true);
  if (name.exact.empty())
    return {nullptr, &source, Rank::kFallback};
  // A quoted index can belong to a literal scalar anywhere in a path.
  // Check the physical spelling before decoding brackets or resolving aliases.
  // NAME_MAP expansion has already retained all structural escapes.
  const bool mapped = source.origin.mapped_prefix_length != 0;
  if (name.quoted_bracket) {
    if ((mapped || divider == '/') && network.nets().contains(source.name))
      return lookup(source.name, Rank::kExact);
    if (divider != '/') {
      auto physical = source.name;
      for (size_t i = 0; i < physical.size(); ++i) {
        if (physical[i] == '\\')
          ++i;
        else if (physical[i] == divider)
          physical[i] = '/';
      }
      if (network.nets().contains(physical))
        return lookup(physical, Rank::kExact);
    }
  }
  auto result = match(name, name.quoted_bracket && !mapped ? Rank::kFallback : Rank::kExact);
  if (!result.target && source.origin.literal_prefix_id)
    return match(literalName(*this, source.name, source.origin, true), Rank::kFallback);
  return result;
}

namespace {
// Union only RES endpoints. A coordinate in CONN or a shared capacitor does
// not establish a conducting path between a driver and a load.
class Connectivity
{
 public:
  void connect(const std::string& a, const std::string& b)
  {
    const auto first = root(index(a));
    const auto second = root(index(b));
    if (first != second) {
      _parent[second] = first;
      --_components;
    }
  }

  bool covers(const std::vector<std::string>& pins) const
  {
    return _components == 1 && std::all_of(pins.begin(), pins.end(), [&](const auto& pin) { return _index.contains(pin); });
  }

 private:
  size_t index(const std::string& name)
  {
    const auto [it, added] = _index.emplace(name, _parent.size());
    if (added) {
      _parent.push_back(it->second);
      ++_components;
    }
    return it->second;
  }

  size_t root(size_t i)
  {
    while (i != _parent[i]) {
      _parent[i] = _parent[_parent[i]];
      i = _parent[i];
    }
    return i;
  }

  std::unordered_map<std::string, size_t> _index;
  std::vector<size_t> _parent;
  size_t _components = 0;
};
}  // namespace

SpefBinding::Status SpefNameSyntax::bind(const Network& network, const spef::Net& source, const std::string& target,
                                         const std::unordered_set<std::string>* previous, SpefBinding& result) const
{
  using Status = SpefBinding::Status;
  const auto& pins = network.nets().at(target).get_pin_name_list();
  const std::unordered_set<std::string_view> local(pins.begin(), pins.end());
  std::unordered_map<std::string, std::string> internal;
  std::unordered_set<std::string_view> instance_paths;
  std::unordered_set<std::string> terminals;
  bool has_terminal = false;
  const auto reject = [&](const char* reason, const std::string& name) {
    STALOG.warn(Loc::current(), "Ignoring stale SPEF net ", source.name, ": ", reason, " ", name);
    return Status::kInvalid;
  };

  // Resolve against the entire design before falling back to a decoded name.
  // A known pin on another net must never turn into a numbered wire node.
  enum class Kind
  {
    kLocal,
    kForeign,
    kUnknown
  };
  const auto classify = [&](const std::string& key) {
    if (local.contains(key))
      return Kind::kLocal;
    if (network.pins().contains(key))
      return Kind::kForeign;
    auto boundary = network.hierarchyPins().find(key);
    if (boundary == network.hierarchyPins().end())
      return Kind::kUnknown;
    return boundary->second.error.empty() && boundary->second.net == target ? Kind::kLocal : Kind::kForeign;
  };
  enum class Use
  {
    kTerminal,
    kInternal,
    kLocal,
    kCoupling
  };
  const auto resolve = [&](const std::string& token, spef::NameOrigin origin, Use use) -> std::string {
    auto name = translate(*this, token, origin, false, !instance_paths.empty() && instance_paths.contains(token));
    if (name.exact.empty())
      return {};
    const auto lookup = [&](Name& candidate) {
      auto kind = classify(candidate.exact);
      if (kind == Kind::kUnknown && candidate.exact != candidate.decoded) {
        candidate.exact = std::move(candidate.decoded);
        kind = classify(candidate.exact);
      }
      return kind;
    };
    auto kind = lookup(name);
    if (kind == Kind::kUnknown && origin.literal_prefix_id) {
      auto literal = literalName(*this, token, origin, false);
      const auto alternate = lookup(literal);
      if (alternate != Kind::kUnknown || literal.isWireOf(target)) {
        name = std::move(literal);
        kind = alternate;
      }
    }
    std::string key = std::move(name.exact);
    if (kind == Kind::kUnknown && !name.hierarchy_boundaries.empty()) {
      // Some producers write the complete hierarchical pin path. Require
      // exactly one linked split and leave all other hierarchy levels intact.
      std::string candidate;
      for (const size_t pos : name.hierarchy_boundaries) {
        key[pos] = ':';
        if (classify(key) == Kind::kLocal) {
          if (!candidate.empty())
            return {};
          candidate = key;
        }
        key[pos] = '/';
      }
      if (!candidate.empty()) {
        key = std::move(candidate);
        name.has_pin = true;
        kind = Kind::kLocal;
      }
    }
    if (kind == Kind::kForeign)
      return {};
    if (kind == Kind::kLocal) {
      const auto found = network.pins().find(key);
      const bool is_port = !name.has_pin;
      if (found != network.pins().end() && found->second.get_is_port() != is_port)
        return {};
      if (use == Use::kInternal)
        return {};
      has_terminal = true;
      if (previous)
        terminals.insert(key);
      return key;
    }
    if (use == Use::kTerminal)
      return {};
    if (auto it = internal.find(key); it != internal.end())
      return it->second;
    if (use == Use::kCoupling) {
      // A lumped section may mention a local wire only in a coupling CAP.
      // A numeric suffix alone is insufficient to claim the other net's wire.
      if (!source.ress.empty() || !name.numbered || std::string_view(key).substr(0, key.rfind(':')) != target)
        return {};
    } else if (use != Use::kInternal && !name.numbered && key != target) {
      return {};
    }

    // Internal node numbers have D_NET scope. Repeated sections share their
    // real terminals, but can independently number their own wires from 1.
    std::string unique = key;
    if (previous) {
      size_t suffix = 0;
      while (previous->contains(unique) || local.contains(unique))
        unique = key + "#" + std::to_string(++suffix);
    }
    internal.emplace(key, unique);
    return unique;
  };

  result.conns.reserve(source.conns.size());
  bool stale = false;
  for (const auto& conn : source.conns) {
    const bool wire = conn.conn_direction == spef::ConnectionDirection::kInternal;
    // Only a matching *I record can confirm a quoted instance path. A slash
    // in an arbitrary CAP or RES endpoint cannot establish a pin boundary.
    if (!wire && conn.conn_type == spef::ConnectionType::kInternal && conn.pin_port_name.find(R"(\/)") != std::string::npos)
      instance_paths.insert(conn.pin_port_name);
    auto name = resolve(conn.pin_port_name, conn.origin, wire ? Use::kInternal : Use::kTerminal);
    if (name.empty()) {
      if (wire)
        return reject("invalid internal node", conn.pin_port_name);
      stale = true;
      continue;
    }
    result.conns.push_back({std::move(name), wire});
  }

  Connectivity paths;
  result.ress.reserve(source.ress.size());
  for (const auto& res : source.ress) {
    auto a = resolve(res.node1, res.node1_origin, Use::kLocal);
    auto b = resolve(res.node2, res.node2_origin, Use::kLocal);
    if (a.empty() || b.empty())
      return reject("invalid RES endpoint", a.empty() ? res.node1 : res.node2);
    // A connected resistor tree can corroborate stale CONN metadata. With
    // valid names the timing engine checks reachability on the merged net.
    if (stale)
      paths.connect(a, b);
    result.ress.push_back({std::move(a), std::move(b), res.res_or_cap});
  }
  if (stale) {
    if (pins.size() < 2 || !paths.covers(pins))
      return reject("unconfirmed CONN terminals for", target);
    STALOG.warn(Loc::current(), "Ignoring inconsistent CONN metadata on connected SPEF net ", source.name);
  }

  // Classify ground capacitors first, so the local end of a coupling can be
  // recognized even if the producer wrote the foreign end first.
  result.caps.resize(source.caps.size());
  for (size_t i = 0; i < source.caps.size(); ++i) {
    const auto& cap = source.caps[i];
    if (!cap.node2.empty())
      continue;
    auto name = resolve(cap.node1, cap.node1_origin, Use::kLocal);
    if (name.empty())
      return reject("invalid ground CAP endpoint", cap.node1);
    result.caps[i] = {std::move(name), {}, cap.res_or_cap};
  }
  for (size_t i = 0; i < source.caps.size(); ++i) {
    const auto& cap = source.caps[i];
    if (cap.node2.empty())
      continue;
    auto a = resolve(cap.node1, cap.node1_origin, Use::kCoupling);
    auto b = resolve(cap.node2, cap.node2_origin, Use::kCoupling);
    if (a.empty() && b.empty()) {
      STALOG.warn(Loc::current(), "Ignoring coupling without a local endpoint on ", source.name, " ", cap.node1, " ", cap.node2);
      continue;
    }
    if (a.empty())
      result.caps[i] = {std::move(b), couplingName(cap.node1, cap.node1_origin), cap.res_or_cap, true};
    else if (b.empty())
      result.caps[i] = {std::move(a), couplingName(cap.node2, cap.node2_origin), cap.res_or_cap, true};
    else
      result.caps[i] = {std::move(a), std::move(b), cap.res_or_cap};
  }
  // An external SPEF can use the original name of a pinless stripe even
  // after iDB renamed it to avoid a port collision. A port alias needs
  // at least one local terminal in CONN, RES or CAP to confirm the match.
  if (!has_terminal && source.name != target) {
    const auto port = network.pins().find(source.name);
    if (port != network.pins().end() && port->second.get_is_port() && port->second.get_net_name(network.strings()) == target)
      return Status::kInvalid;
  }
  if (previous) {
    if (terminals.empty())
      return reject("unconfirmed duplicate for", target);
    for (const auto& name : pins) {
      if (previous->contains(name) != terminals.contains(name)) {
        STALOG.warn(Loc::current(), "Conflicting SPEF sections for ", target, " at terminal ", name);
        return Status::kConflict;
      }
    }
    STALOG.warn(Loc::current(), "Accumulating repeated SPEF section for ", target);
  }
  return Status::kAccepted;
}
}  // namespace ista

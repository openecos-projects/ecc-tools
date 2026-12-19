// SPDX-License-Identifier: MulanPSL-2.0
#include "ReadParasitics.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Logger.hpp"
#include "SpefBinding.hpp"
#include "idm.h"
#include "network/Network.hpp"
#include "parasitics/Parasitics.hpp"
#include "spef/SpefParser.hh"

namespace ista {
namespace {
double unitScale(const std::string& declaration, std::string_view target)
{
  if (declaration.empty())
    return 1.;
  std::istringstream input(declaration);
  double value;
  std::string unit;
  if (!(input >> value >> unit) || !std::isfinite(value))
    throw std::invalid_argument("Invalid SPEF unit: " + declaration);
  std::transform(unit.begin(), unit.end(), unit.begin(), [](unsigned char c) { return std::toupper(c); });
  if (unit == target)
    return value;
  if (target == "PF" && unit == "FF")
    return value * 1e-3;
  if (target == "PF" && unit == "F")
    return value * 1e12;
  if (target == "OHM" && unit == "KOHM")
    return value * 1e3;
  throw std::invalid_argument("Unsupported SPEF unit: " + declaration);
}

struct Endpoint
{
  StringId net;
  RcNodeId node = kRcGround;
  bool referenced = false;
};

class SpefImport
{
 public:
  SpefImport(Parasitics& output, const Network& network) : _output(output), _network(network) {}

  void read(const spef::Exchange& file)
  {
    if (!_syntax.read(file))
      return;
    _cap_scale = unitScale(spef::getSpefCapUnit(file), "PF");
    _res_scale = unitScale(spef::getSpefResUnit(file), "OHM");
    _output.set_capacitive_unit("1 PF");
    _output.set_resistance_unit("1 OHM");

    // Matches borrow the expanded input only for the duration of this import.
    std::vector<SpefNetMatch> sections;
    sections.reserve(file.nets.size());
    auto* design = dmInst->get_idb_design();
    std::size_t absent = 0;
    for (const auto& source : file.nets) {
      for (const auto& cap : source.caps) {
        if (cap.node2.empty())
          continue;
        // Either side of a coupling may be written first.
        _coupling.try_emplace(_syntax.couplingName(cap.node1, cap.node1_origin));
        _coupling.try_emplace(_syntax.couplingName(cap.node2, cap.node2_origin));
      }
      if (source.conns.empty() && design) {
        auto* net = design->get_net_list()->find_net(source.name);
        if (net && net->is_pinless_special_net())
          continue;
      }
      auto match = _syntax.findNet(_network, source);
      if (match.target)
        sections.push_back(match);
      else
        ++absent;
    }
    // Preserve file locality for ordinary single-section nets. Only groups
    // with repeated targets need ordering by rank and original file position.
    std::unordered_map<const std::string*, std::vector<SpefNetMatch>> repeated;
    {
      std::unordered_map<const std::string*, std::size_t> first;
      first.reserve(sections.size());
      for (std::size_t i = 0; i < sections.size(); ++i) {
        const auto* target = sections[i].target;
        auto [entry, added] = first.try_emplace(target, i);
        if (!added) {
          auto& group = repeated[target];
          if (group.empty())
            group.push_back(sections[entry->second]);
          group.push_back(sections[i]);
          sections[i].target = nullptr;
        }
      }
    }
    for (const auto& section : sections) {
      if (!section.target)
        continue;
      auto group = repeated.find(section.target);
      if (group == repeated.end()) {
        importSections({&section, 1});
      } else {
        auto& items = group->second;
        std::stable_sort(items.begin(), items.end(), [](const auto& a, const auto& b) { return a.rank < b.rank; });
        importSections(items);
      }
    }
    resolveCoupling();
    if (absent)
      STALOG.warn(Loc::current(), "Ignored ", absent, " SPEF sections absent from the timing network");
  }

 private:
  void importSections(std::span<const SpefNetMatch> sections)
  {
    const auto& target = *sections.front().target;
    auto best = sections.front().rank;
    std::unordered_set<std::string> names;
    std::vector<SpefBinding> accepted;
    double lumped = 0.;
    for (const auto& section : sections) {
      const auto& source = *section.source;
      SpefBinding binding;
      auto status = _syntax.bind(_network, source, target, accepted.empty() ? nullptr : &names, binding);
      if (status == SpefBinding::Status::kConflict && section.rank == best)
        return;
      if (status != SpefBinding::Status::kAccepted)
        continue;
      if (accepted.empty())
        best = section.rank;
      lumped += source.lcap * _cap_scale;
      if (!std::isfinite(lumped))
        throw std::invalid_argument("Invalid SPEF lumped capacitance on " + target);
      for (const auto& res : binding.ress) {
        names.insert(res.node1);
        names.insert(res.node2);
      }
      for (const auto& cap : binding.caps) {
        if (cap.node1.empty())
          continue;
        names.insert(cap.node1);
        if (!cap.remote && !cap.node2.empty())
          names.insert(cap.node2);
      }
      // A coordinate-only *N is not an electrical node.
      for (const auto& conn : binding.conns)
        if (!conn.internal)
          names.insert(conn.name);
      accepted.push_back(std::move(binding));
    }
    if (accepted.empty())
      return;

    // Assign IDs once, after all accepted sections share their terminals.
    // Lexical order keeps numeric reductions deterministic.
    auto& net = _output.nets()[target];
    net.setNameStorage(_network.stringStorage());
    net.set_net_name(target);
    const auto target_id = net.internNet(target);
    net.set_lumped_capacitance(lumped);
    std::vector<std::string_view> ordered(names.begin(), names.end());
    std::sort(ordered.begin(), ordered.end());
    std::unordered_map<std::string_view, RcNodeId> ids;
    ids.reserve(ordered.size());
    for (auto name : ordered)
      ids.emplace(name, net.addNode());
    for (const auto& pin : _network.nets().at(target).get_pin_name_list()) {
      auto id = ids.find(pin);
      if (id != ids.end())
        net.bindPin(id->second, pin);
    }
    for (const auto& name : names) {
      if (_network.hierarchyPins().contains(name))
        net.bindPin(ids.at(name), name);
      if (auto ref = _coupling.find(name); ref != _coupling.end())
        ref->second = {target_id, ids.at(name), ref->second.referenced};
    }
    std::unordered_map<std::string_view, RcNodeId> foreign;
    for (const auto& binding : accepted) {
      for (const auto& res : binding.ress) {
        const double resistance = res.res_or_cap * _res_scale;
        if (!std::isfinite(resistance) || resistance < 0.)
          throw std::invalid_argument("Invalid SPEF resistance on " + target);
        net.resistors().push_back({ids.at(res.node1), ids.at(res.node2), resistance});
      }
      for (const auto& cap : binding.caps) {
        if (cap.node1.empty())
          continue;
        RcNodeId other = kRcGround;
        if (cap.remote) {
          auto [it, added] = foreign.try_emplace(cap.node2, static_cast<RcNodeId>(foreign.size()));
          if (added) {
            if (cap.node2.empty())
              throw std::runtime_error("Unresolved SPEF coupling endpoint on " + target);
            net.externalNodes().push_back({});
            auto& endpoint = _coupling.at(cap.node2);
            endpoint.referenced = true;
            _pending.push_back({&net, it->second, &endpoint});
          }
          other = kRcExternal | it->second;
        } else if (!cap.node2.empty()) {
          other = ids.at(cap.node2);
        }
        const double capacitance = cap.res_or_cap * _cap_scale;
        if (!std::isfinite(capacitance))
          throw std::invalid_argument("Invalid SPEF capacitance on " + target);
        net.capacitors().push_back({ids.at(cap.node1), other, capacitance});
      }
    }
    net.compact();
  }

  void resolveCoupling()
  {
    // Unmodeled nets retain a distinct identity. They never become ground or
    // a local node, even when the other net was omitted from the SPEF.
    std::unordered_map<std::string, RcNodeId> next;
    for (auto& [name, endpoint] : _coupling) {
      if (endpoint.node != kRcGround || !endpoint.referenced)
        continue;
      const auto owner = name.substr(0, name.rfind(':'));
      auto [it, added] = next.try_emplace(owner, 0);
      if (added && _output.nets().contains(owner))
        it->second = _output.nets().at(owner).node_count();
      endpoint.net = _network.stringStorage()->intern(owner);
      endpoint.node = it->second++;
    }
    for (const auto& ref : _pending)
      ref.net->externalNodes().at(ref.index) = {ref.target->net, ref.target->node};
  }

  struct Pending
  {
    ParasiticNet* net;
    RcNodeId index;
    Endpoint* target;
  };
  Parasitics& _output;
  const Network& _network;
  SpefNameSyntax _syntax;
  std::unordered_map<std::string, Endpoint> _coupling;
  std::vector<Pending> _pending;
  double _cap_scale = 1.;
  double _res_scale = 1.;
};
}  // namespace

void ReadParasitics::read()
{
  Parasitics candidate;
  const auto* reader = dmInst->get_spef_reader();
  if (reader) {
    const auto* file = reader->getSpefFile();
    if (!file)
      throw std::runtime_error("Cannot import SPEF after a failed platform read");
    candidate.set_spef_file_path(file->file_name);
    SpefImport(candidate, _network).read(*file);
  }
  _parasitics = std::move(candidate);
}
}  // namespace ista

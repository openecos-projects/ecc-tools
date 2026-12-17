// SPDX-License-Identifier: MulanPSL-2.0
// Adapted from iSTA; Copyright (c) 2023-2025 Peng Cheng Laboratory,
// Institute of Computing Technology, Chinese Academy of Sciences, and
// Beijing Institute of Open Source Chip. See snapshot sources for full notice.
// Test-only RC tree fixture from experiments/sta_arnoldi_parallel/tree_reduce.hpp.
#pragma once
#include "ParasiticArnoldiModel.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <string>
#include <vector>

namespace ista_test {

struct Tree {
  std::vector<int> parent;
  std::vector<double> resistance, capacitance;
  std::vector<std::size_t> terminal;
};

inline Tree makeTree(int nodes, int terms, int seed, bool chain = false) {
  Tree t;
  t.parent.resize(nodes); t.resistance.resize(nodes); t.capacitance.resize(nodes);
  for (int i = 0; i < nodes; ++i) {
    t.parent[i] = i == 0 ? 0 : chain ? i - 1 : (i - 1) / 3;
    t.resistance[i] = .001 * (5. + (i * 17 + seed * 13) % 100);
    t.capacitance[i] = .0005 * (1. + (i * 7 + seed * 3) % 13);
  }
  terms = std::min(terms, nodes);
  t.terminal.push_back(0);
  for (int i = 1; i < terms; ++i) t.terminal.push_back(nodes - terms + i);
  return t;
}

inline ista::ParasiticArnoldiModel reduceTree(const Tree& t) {
  const int n = t.capacitance.size(), order = std::min(n, 5);
  const auto& cap = t.capacitance;
  const double total = std::accumulate(cap.begin(), cap.end(), 0.);
  std::vector<double> current(n, 1. / std::sqrt(total)), previous(n, 0.);
  std::vector<std::vector<double>> basis, projection, observation;
  std::vector<double> diag, off;
  for (int k = 0; k < order; ++k) {
    basis.push_back(current);
    projection.emplace_back();
    for (auto j : t.terminal) projection.back().push_back(current[j]);
    std::vector<double> load(n, 0.), response(n, 0.);
    // These two sweeps have dependencies and MUST remain ordered.
    for (int i = n - 1; i > 0; --i) {
      load[i] += cap[i] * current[i];
      load[t.parent[i]] += load[i];
    }
    load[0] += cap[0] * current[0];
    for (int i = 1; i < n; ++i)
      response[i] = response[t.parent[i]] + t.resistance[i] * load[i];
    observation.emplace_back();
    for (auto j : t.terminal) observation.back().push_back(response[j]);
    double alpha = 0., norm = 0.;
    for (int i = 1; i < n; ++i) {
      alpha += current[i] * cap[i] * response[i];
      norm += cap[i] * response[i] * response[i];
    }
    diag.push_back(alpha);
    if (k + 1 == order) break;
    for (int i = 0; i < n; ++i) {
      response[i] -= alpha * current[i];
      if (k > 0) response[i] -= off[k - 1] * previous[i];
    }
    for (int pass = 0; pass < 2; ++pass) {
      for (const auto& b : basis) {
        double p = 0.;
        for (int i = 0; i < n; ++i) p += b[i] * cap[i] * response[i];
        for (int i = 0; i < n; ++i) response[i] -= p * b[i];
      }
    }
    double beta = 0.;
    for (int i = 0; i < n; ++i) beta += cap[i] * response[i] * response[i];
    beta = std::sqrt(beta);
    if (!(beta > std::numeric_limits<double>::epsilon() * n * std::sqrt(norm))) break;
    off.push_back(beta);
    previous = current;
    for (int i = 0; i < n; ++i) current[i] = response[i] / beta;
  }
  ista::ParasiticArnoldiModel m;
  m.set_is_valid(true); m.set_order(diag.size());
  m.set_total_capacitance(total); m.set_sqrt_total_capacitance(std::sqrt(total));
  m.set_diagonal_list(diag); m.set_off_diagonal_list(off);
  m.set_projection_list(projection); m.setResponseProjection(observation);
  std::vector<std::string> names;
  for (auto i : t.terminal) names.push_back(std::to_string(i));
  m.set_term_node_list(names);
  return m;
}

}  // namespace ista_test

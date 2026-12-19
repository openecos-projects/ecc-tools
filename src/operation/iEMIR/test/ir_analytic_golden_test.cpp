// SPDX-License-Identifier: MulanPSL-2.0
//
// Golden reference cases for the IR solver: series resistive chains whose
// node voltages are known in closed form, without running any solver.

#include <Eigen/Sparse>
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "IRLinearSolver.hpp"

using iemir::IRLinearSolver;
using iemir::IRSolverOptions;
using iemir::SolverMethod;

namespace {
void require(bool condition, const std::string& message)
{
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct Chain
{
  Eigen::SparseMatrix<double> matrix;
  Eigen::VectorXd loads;
};

Chain chain(int segments, double ohm, double contact, const Eigen::VectorXd& currents, double ideal)
{
  const int nodes = segments + 1;
  const double conductance = 1.0 / ohm;
  std::vector<Eigen::Triplet<double>> entries;
  auto edge = [&](int a, int b) {
    entries.emplace_back(a, a, conductance);
    entries.emplace_back(b, b, conductance);
    entries.emplace_back(a, b, -conductance);
    entries.emplace_back(b, a, -conductance);
  };
  entries.emplace_back(0, 0, contact);
  for (int k = 0; k < segments; ++k) {
    edge(k, k + 1);
  }
  Eigen::SparseMatrix<double> matrix(nodes, nodes);
  matrix.setFromTriplets(entries.begin(), entries.end());
  Eigen::VectorXd loads(nodes);
  for (int k = 0; k < nodes; ++k) {
    loads[k] = (k == 0 ? contact * ideal : 0.0) - currents[k];
  }
  return {matrix, loads};
}

Eigen::VectorXd analytic(int segments, double ohm, double contact, const Eigen::VectorXd& currents, double ideal)
{
  const int nodes = segments + 1;
  double total = 0.0;
  for (int k = 1; k < nodes; ++k) {
    total += currents[k];
  }
  Eigen::VectorXd voltage(nodes);
  voltage[0] = ideal - total / contact;
  double through = total;
  for (int k = 1; k < nodes; ++k) {
    through -= currents[k - 1];
    voltage[k] = voltage[k - 1] - through * ohm;
  }
  return voltage;
}

void checkOne(int segments, double ohm, double contact, double end_current, double ideal)
{
  Eigen::VectorXd currents = Eigen::VectorXd::Zero(segments + 1);
  currents[segments] = end_current;
  Chain problem = chain(segments, ohm, contact, currents, ideal);
  const Eigen::VectorXd expected = analytic(segments, ohm, contact, currents, ideal);

  std::vector<std::array<double, 2>> points;
  for (int k = 0; k <= segments; ++k) {
    points.push_back({double(k), 0.0});
  }

  for (const SolverMethod method : {SolverMethod::kHierarchical, SolverMethod::kIccg}) {
    IRSolverOptions options;
    options.method = method;
    options.leaf_size = 32;
    IRLinearSolver solver;
    solver.prepare(problem.matrix, points, options);
    const Eigen::VectorXd got = solver.solve(problem.loads);
    require((got - expected).lpNorm<Eigen::Infinity>() < 1.e-9,
            "end-loaded chain of " + std::to_string(segments) + " segments: "
                + std::string(iemir::solverMethodName(method)) + " differs from the closed form");
    Eigen::Index worst = 0;
    (Eigen::VectorXd::Constant(segments + 1, ideal) - got).maxCoeff(&worst);
    require(worst == segments, "worst drop is not at the load end");
    require(std::abs(got[segments] - (ideal - end_current * (1.0 / contact + segments * ohm))) < 1.e-9,
            "end voltage differs from V_ideal - I*(1/G0 + N*R)");
  }
}

void checkDistributed()
{
  const int segments = 12;
  const double ohm = 2.0;
  const double contact = 4.0;
  const double ideal = 1.1;
  Eigen::VectorXd currents = Eigen::VectorXd::Zero(segments + 1);
  for (int k = 1; k <= segments; ++k) {
    currents[k] = 1.e-3 * double(k);
  }
  Chain problem = chain(segments, ohm, contact, currents, ideal);
  const Eigen::VectorXd expected = analytic(segments, ohm, contact, currents, ideal);

  std::vector<std::array<double, 2>> points;
  for (int k = 0; k <= segments; ++k) {
    points.push_back({double(k), 0.0});
  }

  IRSolverOptions options;
  options.method = SolverMethod::kHierarchical;
  options.leaf_size = 32;
  IRLinearSolver solver;
  solver.prepare(problem.matrix, points, options);
  const Eigen::VectorXd got = solver.solve(problem.loads);
  require((got - expected).lpNorm<Eigen::Infinity>() < 1.e-9, "distributed-load chain differs from the closed form");
}
}  // namespace

int main()
{
  try {
    checkOne(3, 10.0, 0.05, 3.e-3, 1.0);
    checkOne(50, 0.05, 8.0, 1.e-3, 1.0);
    checkOne(200, 0.01, 20.0, 5.e-4, 1.0);
    checkDistributed();
    std::cout << "ir_analytic_golden_test passed" << std::endl;
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "ir_analytic_golden_test failed: " << error.what() << std::endl;
    return 1;
  }
}

// SPDX-License-Identifier: MulanPSL-2.0
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <vector>

#include <omp.h>

#include "ArnoldiDelayCalculator.hpp"
#include "ArnoldiParallelFixture.hpp"
#include "ArnoldiWaveformSolver.hpp"

namespace {
using namespace ista;
using Clock = std::chrono::steady_clock;
void require(bool condition, const char* message)
{
  if (!condition)
    throw std::runtime_error(message);
}
TimingArc makeArc()
{
  TimingArc arc;
  for (auto edge : {TransType::kRise, TransType::kFall}) {
    auto& delay = arc.get_delay_table_map()[edge];
    delay.set_variable_type1(TimingTableVariableType::kInputTransition);
    delay.set_variable_type2(TimingTableVariableType::kOutputCapacitance);
    delay.set_axis_list({{0., .5}, {0., 100.}});
    delay.set_value_list({.2, 300.2, .3, 300.3});
    auto& slew = arc.get_slew_table_map()[edge];
    slew.set_variable_type1(TimingTableVariableType::kInputTransition);
    slew.set_variable_type2(TimingTableVariableType::kOutputCapacitance);
    slew.set_axis_list({{0., .5}, {0., 100.}});
    slew.set_value_list({.1, 400.1, .2, 400.2});
  }
  return arc;
}
void same(double a, double b)
{
  require(std::bit_cast<std::uint64_t>(a) == std::bit_cast<std::uint64_t>(b), "parallel result differs in bits");
}
void same(const std::vector<double>& a, const std::vector<double>& b)
{
  require(a.size() == b.size(), "parallel output dimension changed");
  for (std::size_t index = 0; index < a.size(); ++index)
    same(a[index], b[index]);
}
void same(const std::optional<ArnoldiDelayResult>& a, const std::optional<ArnoldiDelayResult>& b)
{
  require(bool(a) == bool(b), "parallel failure status changed");
  if (!a)
    return;
  same(a->effective_capacitance, b->effective_capacitance);
  same(a->drive_resistance, b->drive_resistance);
  same(a->driver_ramp, b->driver_ramp);
  same(a->delays, b->delays);
  same(a->slews, b->slews);
  require(a->waveform.get_is_valid() == b->waveform.get_is_valid() && a->waveform.get_order() == b->waveform.get_order(), "waveform status changed");
  same(a->waveform.get_pole_list(), b->waveform.get_pole_list());
  const auto& x = a->waveform.get_residue_list();
  const auto& y = b->waveform.get_residue_list();
  require(x.size() == y.size(), "terminal waveform count changed");
  for (std::size_t index = 0; index < x.size(); ++index)
    same(x[index], y[index]);
}
void regression()
{
  ArnoldiDelayCalculator solver;
  auto arc = makeArc();
  auto model = ista_test::reduceTree(ista_test::makeTree(128, 128, 3));
  auto invalid = model;
  invalid.set_is_valid(false);
  std::vector<ArnoldiDelayCalculator::Request> requests;
  for (int index = 0; index < 17; ++index)
    requests.push_back({&arc, index % 2 ? TransType::kRise : TransType::kFall, .03 + (index % 5) * .01, &model});
  requests.push_back({&arc, TransType::kRise, .1, &invalid});
  requests.push_back({&arc, TransType::kRise, std::numeric_limits<double>::quiet_NaN(), &model});
  const auto serial = solver.calculateBatch(requests, 1);
  const auto parallel = solver.calculateBatch(requests, 4);
  require(serial.front().has_value(), "valid fixture failed to solve");
  require(!serial[17] && !serial[18], "invalid inputs did not fail");
  for (std::size_t index = 0; index < requests.size(); ++index) {
    const auto& request = requests[index];
    auto private_arc = *request.timing_arc;
    const auto direct = solver.calculate(private_arc, request.edge, request.input_slew, *request.model);
    same(direct, serial[index]);
    same(serial[index], parallel[index]);
    same(direct, solver.calculate(private_arc, request.edge, request.input_slew, *request.model, 4));
  }
  require(solver.calculateBatch({}, 4).empty(), "empty batch produced results");
  bool rejected = false;
  try {
    auto bad = requests;
    bad[1].model = nullptr;
    solver.calculateBatch(bad, 4);
  } catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "null input accepted");
  rejected = false;
  try { solver.calculateBatch(requests, 0); }
  catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "invalid thread count accepted");
  rejected = false;
  try {
    auto oversized = std::vector<ArnoldiDelayCalculator::Request>(solver.kMaxBatchSize + 1, requests[0]);
    solver.calculateBatch(oversized, 2);
  } catch (const std::invalid_argument&) { rejected = true; }
  require(rejected, "oversized batch accepted");
  // A missing delay lane is an ordinary nullopt, including mixed batches.
  auto malformed = arc;
  malformed.get_delay_table_map().clear();
  auto mixed = requests;
  mixed[1].timing_arc = &malformed;
  const auto failed = solver.calculateBatch(mixed, 4);
  require(!failed[1] && failed[0], "mixed batch lost independent success/failure");
  const auto waveform = ArnoldiWaveformSolver::poleResidue(model, 3.);
  const WaveformThresholds thresholds{.5, .3, .7, 1.};
  auto reference = ArnoldiWaveformSolver::terminalResponse(.1, .2, waveform, thresholds, 1);
  auto concurrent = ArnoldiWaveformSolver::terminalResponse(.1, .2, waveform, thresholds, 4);
  require(reference && concurrent, "valid terminal fixture failed");
  same(reference->delays, concurrent->delays);
  same(reference->slews, concurrent->slews);
  for (std::size_t term = 0; term < waveform.get_residue_list().size(); ++term) {
    double early, middle, late;
    ArnoldiWaveformSolver::crossingTime(.1, waveform, term, .7, early, .5, middle, .3, late);
    same(reference->delays[term], middle + .2);
    same(reference->slews[term], late - early);
  }
  auto bad_waveform = waveform;
  bad_waveform.get_residue_list().back().clear();
  require(!ArnoldiWaveformSolver::terminalResponse(.1, .2, bad_waveform, thresholds, 4), "bad terminal was published");
  // Calls within an outer team serialize their own work rather than nesting.
  std::vector<std::optional<InputPortDelayResult>> nested(2);
#pragma omp parallel for num_threads(2)
  for (int index = 0; index < 2; ++index)
    nested[index] = ArnoldiWaveformSolver::terminalResponse(.1, .2, waveform, thresholds, 4);
  for (const auto& output : nested) {
    require(bool(output), "nested solve failed");
    same(reference->delays, output->delays);
    same(reference->slews, output->slews);
  }
  std::vector<std::vector<std::optional<ArnoldiDelayResult>>> nested_batches(2);
#pragma omp parallel for num_threads(2)
  for (int index = 0; index < 2; ++index)
    nested_batches[index] = solver.calculateBatch(requests, 4);
  for (const auto& batch : nested_batches)
    for (std::size_t index = 0; index < requests.size(); ++index)
      same(serial[index], batch[index]);
}
void benchmark(int jobs, int nodes, int terminals, int max_threads, int repeats)
{
  require(jobs > 0 && jobs <= 4096 && nodes >= 2 && nodes <= 4096 && terminals >= 1 && terminals <= nodes
          && max_threads >= 1 && max_threads <= 32 && repeats >= 1 && repeats <= 3, "benchmark exceeds bounds");
  auto arc = makeArc();
  std::vector<ParasiticArnoldiModel> models;
  for (int index = 0; index < std::min(jobs, 256); ++index)
    models.push_back(ista_test::reduceTree(ista_test::makeTree(nodes, terminals, index, index % 4 == 0)));
  std::vector<ArnoldiDelayCalculator::Request> requests;
  for (int index = 0; index < jobs; ++index)
    requests.push_back({&arc, index % 2 ? TransType::kRise : TransType::kFall, .03 + (index % 13) * .01, &models[index % models.size()]});
  ArnoldiDelayCalculator solver;
  // Independent old single-request API is the oracle, outside timed regions.
  std::vector<std::optional<ArnoldiDelayResult>> reference;
  for (const auto& request : requests) {
    reference.push_back(solver.calculate(arc, request.edge, request.input_slew, *request.model));
    require(bool(reference.back()), "benchmark reference solve failed");
  }
  std::cout << "jobs,nodes,terminals,threads,median_s,min_s,max_s,different_bits\n";
  for (int threads = 1; threads <= max_threads; threads *= 2) {
    auto warmup = solver.calculateBatch(requests, threads);
    for (int index = 0; index < jobs; ++index)
      same(reference[index], warmup[index]);
    std::vector<double> seconds;
    for (int repeat = 0; repeat < repeats; ++repeat) {
      const auto start = Clock::now();
      auto output = solver.calculateBatch(requests, threads);
      seconds.push_back(std::chrono::duration<double>(Clock::now() - start).count());
      for (int index = 0; index < jobs; ++index)
        same(reference[index], output[index]);
    }
    std::sort(seconds.begin(), seconds.end());
    std::cout << jobs << ',' << nodes << ',' << terminals << ',' << threads << ',' << seconds[seconds.size() / 2]
              << ',' << seconds.front() << ',' << seconds.back() << ",0\n" << std::flush;
  }
}
void crossingBenchmark(int terminals, int batches, int repeats)
{
  require(terminals >= 128 && terminals <= 4096 && batches >= 1 && batches <= 256 && repeats >= 1 && repeats <= 3,
          "crossing benchmark exceeds bounds");
  const auto model = ista_test::reduceTree(ista_test::makeTree(4096, terminals, 31));
  const auto waveform = ArnoldiWaveformSolver::poleResidue(model, 3.);
  const WaveformThresholds thresholds{.5, .3, .7, 1.};
  std::vector<InputPortDelayResult> reference;
  for (int index = 0; index < batches; ++index) {
    auto value = ArnoldiWaveformSolver::terminalResponse(.1 + (index % 7) * .01, .2, waveform, thresholds, 1);
    require(bool(value), "crossing benchmark reference failed");
    reference.push_back(std::move(*value));
  }
  std::cout << "terminals,batches,threads,median_s,min_s,max_s,different_bits\n";
  for (int threads : {1, 2, 4, 8, 16, 32}) {
    std::vector<double> seconds;
    for (int repeat = -1; repeat < repeats; ++repeat) {
      std::vector<std::optional<InputPortDelayResult>> output(batches);
      const auto start = Clock::now();
      for (int index = 0; index < batches; ++index)
        output[index] = ArnoldiWaveformSolver::terminalResponse(.1 + (index % 7) * .01, .2, waveform, thresholds, threads);
      const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
      if (repeat >= 0)
        seconds.push_back(elapsed);
      for (int index = 0; index < batches; ++index) {
        require(bool(output[index]), "parallel crossing benchmark failed");
        same(reference[index].delays, output[index]->delays);
        same(reference[index].slews, output[index]->slews);
      }
    }
    std::sort(seconds.begin(), seconds.end());
    std::cout << terminals << ',' << batches << ',' << threads << ',' << seconds[seconds.size() / 2]
              << ',' << seconds.front() << ',' << seconds.back() << ",0\n" << std::flush;
  }
}
}  // namespace
int main(int argc, char** argv) try
{
  if (argc == 7 && std::string(argv[1]) == "--benchmark")
    benchmark(std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]), std::stoi(argv[5]), std::stoi(argv[6]));
  else if (argc == 5 && std::string(argv[1]) == "--crossings")
    crossingBenchmark(std::stoi(argv[2]), std::stoi(argv[3]), std::stoi(argv[4]));
  else if (argc == 1)
    regression();
  else
    throw std::invalid_argument("usage: test [--benchmark jobs nodes terminals max_threads repeats | --crossings terminals batches repeats]");
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}

// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// WHETHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

namespace ista {
class Database;
class DelayCalculator;

// Orders one full analysis. Inputs and calculator caches belong to the caller.
// Keep the calculator valid for this database; clear its caches after input changes.
class TimingAnalyzer
{
 public:
  TimingAnalyzer(Database& database, DelayCalculator& delay, bool check_constant_capacitance = false, int threads = 1)
      : _database(database), _delay(delay), _check_constant_capacitance(check_constant_capacitance), _threads(threads)
  {
  }
  void prepareStructure();
  // Standalone clients may read/export scalar arc minima immediately.
  void analyze(bool reuse_structure = false);
  bool isStructureCurrent() const;

 private:
  Database& _database;
  DelayCalculator& _delay;
  bool _check_constant_capacitance;
  int _threads;
};
}  // namespace ista

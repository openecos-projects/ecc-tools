#pragma once

#include <pybind11/pybind11.h>

#include <cstdint>
#include <string>
#include <vector>

#include "idm.h"

namespace python_interface {

// A plan borrows live IDB pins. It must not survive an edit to the design.
struct BufferInsertCandidate
{
  idb::IdbNet* source_net;
  idb::IdbPin* driver_pin;
  std::vector<idb::IdbPin*> loads;
  std::string master_name;
  std::string input_pin_name;
  std::string output_pin_name;
  int32_t x;
  int32_t y;
  int32_t tree_depth;
  int32_t parent_id;
  int32_t child_id;
  double split_ratio;
};

std::vector<BufferInsertCandidate> planBufferInserts(idm::DataManager& db, const pybind11::list& actions, pybind11::dict& summary);
pybind11::dict validateBufferInsert(const pybind11::dict& action, const std::string& instance_name, const std::string& input_net,
                                    const std::string& output_net);

}  // namespace python_interface

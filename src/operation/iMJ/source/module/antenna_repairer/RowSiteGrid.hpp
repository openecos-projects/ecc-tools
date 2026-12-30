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
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "ARInternalTypes.hpp"
#include "IdbDesign.h"
#include "IdbInstance.h"
#include "IdbRow.h"

namespace imj {

bool macroSupportsRowOrient(idb::IdbCellMaster* master, idb::IdbOrient orient);
bool isEvictableFillerInstance(idb::IdbInstance* inst);

struct FillerSiteSpan
{
  size_t row_idx = 0;
  int32_t begin_site = 0;
  int32_t end_site = 0;  // inclusive
};

class RowSiteGrid
{
 public:
  struct RowOccupancy
  {
    idb::IdbRow* row = nullptr;
    std::string site_name;
    int32_t x0 = 0;
    int32_t y0 = 0;
    int32_t step_x = 0;
    int32_t site_width = 0;
    int32_t height = 0;
    int32_t num_sites = 0;
    idb::IdbOrient orient = idb::IdbOrient::kN_R0;
    std::vector<bool> occupied;
    std::vector<idb::IdbInstance*> filler_at_site;

    void blockRect(const idb::IdbRect& r);
    bool siteRangeForRect(const idb::IdbRect& r, int32_t& first_site, int32_t& last_site) const;
  };

  void init(idb::IdbDesign* design);

  std::vector<SiteCandidate> findCandidates(const DiodeCandidateMaster& dm, int32_t anchor_x, int32_t anchor_y,
                                            int32_t radius_dbu, size_t max_candidates = 24) const;

  bool hasAnyFreeSiteForDiodes(const std::vector<DiodeCandidateMaster>& diodes) const;

  void markOccupied(size_t row_idx, int32_t site_idx, int32_t sites_needed);
  void unmarkOccupied(size_t row_idx, int32_t site_idx, int32_t sites_needed);

  std::vector<idb::IdbInstance*> collectOverlappingFillers(const SiteCandidate& cand) const;
  std::vector<FillerSiteSpan> getFillerSpans(idb::IdbInstance* inst) const;
  void registerEvictableFiller(idb::IdbInstance* inst, const idb::IdbRect& bbox);
  void unregisterEvictableFiller(idb::IdbInstance* inst);

  const RowOccupancy* rowAt(size_t row_idx) const { return row_idx < _rows.size() ? &_rows[row_idx] : nullptr; }
  bool isSiteFreeForRefill(size_t row_idx, int32_t site_idx) const;

 private:
  struct RowYBand
  {
    int32_t y0 = 0;
    int32_t max_y1 = 0;
    size_t begin_idx = 0;
    size_t end_idx = 0;
  };

  void blockRectAcrossRows(const idb::IdbRect& r);
  void setOccupiedRange(size_t row_idx, int32_t site_idx, int32_t sites_needed, bool value);

  std::vector<RowOccupancy> _rows;
  std::vector<size_t> _sorted_row_indices;
  std::vector<RowYBand> _y_bands;
  int32_t _max_row_height = 0;
  std::unordered_map<idb::IdbInstance*, std::vector<FillerSiteSpan>> _filler_spans;
};

}  // namespace imj

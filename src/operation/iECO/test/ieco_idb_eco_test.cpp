// SPDX-License-Identifier: MulanPSL-2.0
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

#include "IdbDesign.h"
#include "IdbEnum.h"
#include "IdbLayout.h"
#include "db_design/IdbBlockages.h"
#include "db_design/IdbInstance.h"
#include "db_design/IdbNet.h"
#include "db_design/IdbPins.h"
#include "db_design/IdbSpecialNet.h"
#include "db_layout/IdbCellMaster.h"
#include "db_layout/IdbDie.h"
#include "db_layout/IdbRow.h"
#include "db_layout/IdbSite.h"
#include "db_layout/IdbTerm.h"
#include "db_layout/IdbUnits.h"
#include "ieco/eco_session.hpp"
#include "ieco/routing_view.hpp"

namespace {

void check(bool cond, const std::string& msg) {
  if (!cond) {
    throw std::runtime_error("ieco_idb_eco_test failed: " + msg);
  }
}

idb::IdbCellMaster* addMaster(idb::IdbCellMasterList* list, idb::IdbSite* site,
                              const std::string& name, uint32_t w, uint32_t h,
                              idb::CellMasterType type,
                              const std::vector<std::tuple<std::string, idb::IdbConnectDirection,
                                                           idb::IdbConnectType, int32_t, int32_t>>& terms) {
  auto* m = list->set_cell_master(name);
  m->set_type(type);
  m->set_site(site);
  m->set_width(w);
  m->set_height(h);
  for (const auto& [tname, dir, ctype, ox, oy] : terms) {
    auto* t = m->add_term(tname);
    t->set_direction(dir);
    t->set_type(ctype);
    t->set_average_position(ox, oy);
  }
  return m;
}

struct TestDesignFixture {
  std::unique_ptr<idb::IdbLayout> layout;
  std::unique_ptr<idb::IdbDesign> design;

  TestDesignFixture() {
    layout = std::make_unique<idb::IdbLayout>();
    auto* lunits = new idb::IdbUnits();
    lunits->set_microns_dbu(1000);
    layout->set_units(lunits);
    layout->initDie(0, 0, 20000, 10000);

    auto* site = layout->get_sites()->add_site_list("core");
    site->set_width(200);
    site->set_height(1000);
    site->set_type_core();
    layout->get_sites()->set_core_site(site);

    for (int r = 0; r < 6; ++r) {
      layout->createRow("ROW_" + std::to_string(r), "core", 1000, 1000 + r * 1000,
                        (r % 2 == 0) ? idb::IdbOrient::kN_R0 : idb::IdbOrient::kFS_MX,
                        80, 1, 200, 0);
    }

    auto* mlist = layout->get_cell_master_list();
    addMaster(mlist, site, "BUFX1", 400, 1000, idb::CellMasterType::kCore,
              {{"A", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 100, 500},
               {"Y", idb::IdbConnectDirection::kOutput, idb::IdbConnectType::kSignal, 300, 500},
               {"VDD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kPower, 200, 1000},
               {"VSS", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kGround, 200, 0}});
    addMaster(mlist, site, "BUFX2", 800, 1000, idb::CellMasterType::kCore,
              {{"A", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 150, 500},
               {"Y", idb::IdbConnectDirection::kOutput, idb::IdbConnectType::kSignal, 650, 500},
               {"VDD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kPower, 400, 1000},
               {"VSS", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kGround, 400, 0}});
    addMaster(mlist, site, "INVX1", 400, 1000, idb::CellMasterType::kCore,
              {{"A", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 100, 500},
               {"Y", idb::IdbConnectDirection::kOutput, idb::IdbConnectType::kSignal, 300, 500},
               {"VDD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kPower, 200, 1000},
               {"VSS", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kGround, 200, 0}});
    addMaster(mlist, site, "NAND2X1", 600, 1000, idb::CellMasterType::kCore,
              {{"A", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 100, 400},
               {"B", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 200, 600},
               {"Y", idb::IdbConnectDirection::kOutput, idb::IdbConnectType::kSignal, 500, 500},
               {"VDD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kPower, 300, 1000},
               {"VSS", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kGround, 300, 0}});
    addMaster(mlist, site, "PADX1", 1000, 1000, idb::CellMasterType::kPad,
              {{"PAD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kSignal, 500, 500}});

    design = std::make_unique<idb::IdbDesign>(layout.get());
    design->set_design_name("ieco_test_top");
    auto* dunits = new idb::IdbUnits();
    dunits->set_microns_dbu(1000);
    design->set_units(dunits);

    // SpecialNets with wildcard PG rules
    auto* vdd = design->createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower);
    vdd->add_wildcard_instance_pin("VDD");
    auto* vss = design->createOrFindSpecialNet("VSS", idb::IdbConnectType::kGround);
    vss->add_wildcard_instance_pin("VSS");

    // IO pins
    auto makeIo = [&](const std::string& name, idb::IdbConnectDirection dir, int32_t x, int32_t y) {
      auto* p = design->createOrFindIoPin(name);
      auto* term = p->set_term();
      term->set_name(name);
      term->set_direction(dir);
      term->set_type(idb::IdbConnectType::kSignal);
      p->set_location(x, y);
      p->set_average_coordinate(x, y);
      return p;
    };
    makeIo("in0", idb::IdbConnectDirection::kInput, 0, 2000);
    makeIo("in1", idb::IdbConnectDirection::kInput, 0, 4000);
    makeIo("out0", idb::IdbConnectDirection::kOutput, 20000, 3000);
    makeIo("pad_io", idb::IdbConnectDirection::kInOut, 20000, 5000);

    // Instances
    design->createInstance("u_drv", "BUFX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 2000, 1000);
    design->createInstance("u_g1", "NAND2X1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 4000, 1000);
    design->createInstance("u_g2", "INVX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kFS_MX, 6000, 2000);
    design->createInstance("u_g3", "BUFX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 8000, 1000);
    design->createInstance("u_g4", "BUFX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 10000, 1000);
    design->createInstance("u_out_buf", "BUFX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kPlaced, idb::IdbOrient::kN_R0, 12000, 1000);
    design->createInstance("u_pad", "PADX1", idb::IdbInstanceType::kNetlist,
                           idb::IdbPlacementStatus::kFixed, idb::IdbOrient::kN_R0, 18000, 5000);

    // Nets
    design->createOrFindNet("n_in0", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_in1", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_mid", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_cone1", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_cone2", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_out", idb::IdbConnectType::kSignal);
    design->createOrFindNet("n_pad", idb::IdbConnectType::kSignal);

    design->connectIoPinToNet("in0", "n_in0");
    design->connectInstancePinToNet("u_drv", "A", "n_in0");

    design->connectIoPinToNet("in1", "n_in1");
    design->connectInstancePinToNet("u_g1", "B", "n_in1");

    design->connectInstancePinToNet("u_drv", "Y", "n_mid");
    design->connectInstancePinToNet("u_g1", "A", "n_mid");
    design->connectInstancePinToNet("u_g3", "A", "n_mid");
    design->connectInstancePinToNet("u_g4", "A", "n_mid");

    design->connectInstancePinToNet("u_g1", "Y", "n_cone1");
    design->connectInstancePinToNet("u_g2", "A", "n_cone1");

    design->connectInstancePinToNet("u_g2", "Y", "n_cone2");
    design->connectInstancePinToNet("u_out_buf", "A", "n_cone2");

    design->connectInstancePinToNet("u_out_buf", "Y", "n_out");
    design->connectIoPinToNet("out0", "n_out");

    design->connectIoPinToNet("pad_io", "n_pad");
    design->connectInstancePinToNet("u_pad", "PAD", "n_pad");

    design->materializeAllSpecialNetWildcardPins();
  }
};

struct OrientTrackingListener final : ieco::DesignEventListener {
  struct MoveEvent {
    ieco::InstId inst;
    ieco::PointDbu old_loc;
    ieco::Orient old_orient;
    ieco::PointDbu new_loc;
    ieco::Orient new_orient;
  };
  std::vector<MoveEvent> moves;
  void onInstMoved(ieco::InstId inst, ieco::PointDbu ol, ieco::Orient oo,
                   ieco::PointDbu nl, ieco::Orient no) override {
    moves.push_back({inst, ol, oo, nl, no});
  }
};

}  // namespace

int main() {
  TestDesignFixture fx;
  ieco::EcoSession session;
  auto& dv = session.design();
  check(dv.attach(fx.design.get(), fx.layout.get()), "attach failed");
  check(dv.aliveInstCount() == 7 && dv.aliveNetCount() == 7, "initial counts mismatch");
  check(dv.rows().size() == 6 && dv.siteWidthDbu() == 200 && dv.rowHeightDbu() == 1000,
        "row metadata mismatch");

  // 1. Pad-only / INOUT dont_touch auto-marking
  const uint32_t pad_marked = dv.markExternalPadOnlyNetsDontTouch();
  check(pad_marked == 1 && dv.isDontTouchNet(dv.findNet("n_pad")),
        "n_pad should be auto-marked dont_touch");
  check(!dv.isDontTouchNet(dv.findNet("n_mid")), "signal net must not be marked pad-only");

  // 2. Orientation undo notification test
  {
    OrientTrackingListener listener;
    session.eventBus().subscribe(&listener);
    const ieco::InstId u_drv = dv.findInst("u_drv");
    {
      ieco::EcoTransaction tx(dv);
      check(dv.moveInst(u_drv, {2400, 2000}, ieco::Orient::kFS), "moveInst forward failed");
      tx.rollback();
    }
    session.eventBus().unsubscribe(&listener);
    check(listener.moves.size() == 2, "expected forward + rollback move events");
    check(listener.moves[0].old_orient == ieco::Orient::kN &&
              listener.moves[0].new_orient == ieco::Orient::kFS,
          "forward orient event mismatch");
    check(listener.moves[1].old_orient == ieco::Orient::kFS &&
              listener.moves[1].new_orient == ieco::Orient::kN,
          "rollback orient event must notify orient change");
  }

  // 3. 10,000 randomized mixed ECO + nested transaction rollbacks verifying exact
  //    structure hash & pin-order invariance!
  const uint64_t baseline_hash = dv.computeStructureHash();
  const uint32_t baseline_insts = dv.aliveInstCount();
  const uint32_t baseline_nets = dv.aliveNetCount();
  const uint32_t baseline_inst_slots = dv.numInstSlots();
  const uint32_t baseline_net_slots = dv.numNetSlots();
  const uint32_t baseline_pin_slots = dv.numPinSlots();
  const uint64_t baseline_epoch = dv.idbWriteEpoch();
  const ieco::NetId n_mid = dv.findNet("n_mid");
  const std::vector<ieco::PinId> baseline_mid_pins = dv.netPins(n_mid);

  const ieco::MasterId m_buf1 = dv.findMaster("BUFX1");
  const ieco::MasterId m_buf2 = dv.findMaster("BUFX2");
  const ieco::MasterId m_inv1 = dv.findMaster("INVX1");
  const ieco::InstId u_drv = dv.findInst("u_drv");
  const ieco::InstId u_g1 = dv.findInst("u_g1");
  const ieco::InstId u_g2 = dv.findInst("u_g2");
  const ieco::InstId u_out_buf = dv.findInst("u_out_buf");
  const ieco::NetId n_in1 = dv.findNet("n_in1");
  const ieco::NetId n_cone2 = dv.findNet("n_cone2");

  std::mt19937 rng(20261208);
  constexpr int kFuzzTrials = 10000;
  for (int iter = 0; iter < kFuzzTrials; ++iter) {
    ieco::EcoTransaction outer(dv);
    outer.preserveNetPinOrder(n_mid);
    const int op = static_cast<int>(rng() % 7);
    if (op == 0) {
      // Nested move + master swap
      ieco::EcoTransaction inner(dv);
      dv.moveInst(u_drv, {1000 + static_cast<int32_t>(rng() % 50) * 200,
                          1000 + static_cast<int32_t>(rng() % 4) * 1000},
                  (rng() % 2) ? ieco::Orient::kN : ieco::Orient::kFS);
      dv.replaceMaster(u_drv, m_buf2);
      if (rng() % 2) inner.commit();
      else inner.rollback();
    } else if (op == 1) {
      // Insert buffer on subset of n_mid loads, then optionally resize & remove it
      auto pins = dv.netPins(n_mid);
      const ieco::PinId drv = dv.netDriverPin(n_mid);
      std::vector<ieco::PinId> loads;
      for (auto p : pins) {
        if (p != drv && (loads.empty() || (rng() % 2))) loads.push_back(p);
      }
      ieco::BufferInsertionOptions opts;
      opts.location = ieco::PointDbu{5000, 2000};
      opts.buffer_name_prefix = "fuzz_b";
      opts.net_name_prefix = "fuzz_n";
      auto res = dv.insertBuffer(n_mid, loads, m_buf1, opts);
      check(res.ok(), "fuzz insertBuffer failed at iter " + std::to_string(iter));
      if (rng() % 2) {
        check(dv.replaceMaster(res.buffer, m_buf2), "fuzz resize inserted buf failed");
      }
      if (rng() % 2) {
        check(dv.removeBuffer(res.buffer), "fuzz removeBuffer failed");
      }
    } else if (op == 2) {
      // Swap equivalent input pins on NAND2X1
      const ieco::PinId pa = dv.findInstPin(u_g1, "A");
      const ieco::PinId pb = dv.findInstPin(u_g1, "B");
      check(dv.swapEquivalentPins(u_g1, pa, pb), "fuzz swapEquivalentPins failed");
    } else if (op == 3) {
      // Clone u_drv for one load
      const ieco::PinId load = dv.findInstPin(dv.findInst("u_g3"), "A");
      const ieco::InstId cl = dv.cloneInst(u_drv, std::span<const ieco::PinId>(&load, 1),
                                           {3000, 2000}, "fuzz_cl");
      check(cl != ieco::kInvalidId, "fuzz cloneInst failed");
    } else if (op == 4) {
      // Buffer tree of depth 2 on n_mid
      const ieco::PinId l1 = dv.findInstPin(dv.findInst("u_g3"), "A");
      const ieco::PinId l2 = dv.findInstPin(dv.findInst("u_g4"), "A");
      ieco::BufferTreePlan plan;
      plan.net = n_mid;
      plan.driver_replacement = m_buf2;
      plan.nodes.push_back({m_buf1, {4000, 2000}, {l1}, {1}});
      plan.nodes.push_back({m_buf2, {7000, 2000}, {l2}, {}});
      auto edits = dv.applyBufferTree(plan);
      check(edits.ok && edits.driver_replaced && edits.insertions.size() == 2,
            "fuzz applyBufferTree failed");
    } else if (op == 5) {
      // Remove IO-port buffer u_out_buf (out0 net must survive!)
      check(dv.removeBuffer(u_out_buf), "fuzz removeBuffer IO survivor failed");
      check(dv.isNetAlive(dv.findNet("n_out")), "IO port net n_out must survive");
    } else {
      // Replace 2-gate cone (u_g1 + u_g2) with 1-gate INVX1 cone
      ieco::MappedCone mc;
      mc.input_nets = {n_mid, n_in1};
      mc.output_nets = {n_cone2};
      mc.output_driver_signals = {2};
      ieco::MappedConeNode node;
      node.master = m_inv1;
      node.location = {5000, 1000};
      node.input_connections = {{"A", 0}};
      node.output_port_name = "Y";
      mc.nodes.push_back(node);
      std::vector<ieco::InstId> old_cone = {u_g1, u_g2};
      auto ce = dv.replaceCone(old_cone, mc);
      check(ce.ok && ce.created_insts.size() == 1 && ce.removed_insts.size() == 2,
            "fuzz replaceCone failed: " + ce.message);
    }
    outer.rollback();

    if (dv.computeStructureHash() != baseline_hash || dv.aliveInstCount() != baseline_insts ||
        dv.aliveNetCount() != baseline_nets || dv.netPins(n_mid) != baseline_mid_pins) {
      throw std::runtime_error("hash/pin-order mismatch after rollback at iter " +
                               std::to_string(iter) + " op=" + std::to_string(op));
    }
  }
  check(dv.numInstSlots() == baseline_inst_slots && dv.numNetSlots() == baseline_net_slots &&
            dv.numPinSlots() == baseline_pin_slots,
        "LIFO tombstone truncation failed: slot tables grew after 10,000 rolled-back trials");
  {
    std::vector<std::string> noop_nets;
    bool any_idb_mut = true;
    check(dv.flushDirtyToIdb(&noop_nets, &any_idb_mut), "post-fuzz flushDirtyToIdb failed");
    check(!any_idb_mut && noop_nets.empty() && dv.idbWriteEpoch() == baseline_epoch,
          "10,000 rolled-back trials must produce zero iDB mutations");
  }
  std::cout << "10,000 randomized ECO + nested rollback trials PASSED (exact hash, pin-order, "
               "zero tombstone bloat, zero spurious iDB writes)\n";

  // 4. Commit a rich sequence of ECOs, flushAndDetach, verify iDB connectivity + SpecialNet
  //    VDD/VSS supply connections + re-attach roundtrip hash equality!
  uint64_t committed_hash = 0;
  std::string real_buf_name;
  std::string real_net_name;
  {
    ieco::EcoTransaction tx(dv);
    check(dv.replaceMaster(u_drv, m_buf2), "commit replaceMaster failed");
    check(dv.moveInst(u_drv, {2600, 2000}, ieco::Orient::kFS), "commit moveInst failed");
    const ieco::PinId l3 = dv.findInstPin(dv.findInst("u_g3"), "A");
    ieco::BufferInsertionOptions opts;
    opts.location = ieco::PointDbu{5200, 1000};
    opts.buffer_name_prefix = "real_buf";
    opts.net_name_prefix = "real_net";
    auto bi = dv.insertBuffer(n_mid, std::span<const ieco::PinId>(&l3, 1), m_buf1, opts);
    check(bi.ok(), "commit insertBuffer failed");
    real_buf_name = std::string(dv.instName(bi.buffer));
    real_net_name = std::string(dv.netName(bi.output_net));
    check(dv.removeBuffer(u_out_buf), "commit removeBuffer IO survivor failed");
    tx.commit();
    committed_hash = dv.computeStructureHash();
  }

  // Test GPU CSR export & coordinate writeback
  auto csr = dv.exportPlacementCsr();
  check(csr.num_movable_nodes == 6 && csr.num_terminal_nodes == 1 && csr.num_terminal_nis == 4,
        "CSR node partition counts mismatch");

  // Verify pinShapes() transforms LEF pin geometry into die coordinates (including FS orientation)
  const auto drv_y_shapes = dv.pinShapes(dv.findInstPin(u_drv, "Y"));
  const auto drv_bb = dv.instBBox(u_drv);
  for (const auto& [lidx, sbox] : drv_y_shapes) {
    check(lidx >= 0 && sbox.xl >= drv_bb.xl && sbox.xh <= drv_bb.xh &&
              sbox.yl >= drv_bb.yl && sbox.yh <= drv_bb.yh,
          "pinShapes must transform pin rects inside instance bounding box");
  }

  // Test incremental O(|dirty|) flushDirtyToIdb() returns exact touched net names
  std::vector<std::string> flushed_nets;
  check(dv.flushDirtyToIdb(&flushed_nets), "flushDirtyToIdb failed");
  check(!flushed_nets.empty(), "flushDirtyToIdb must report synced net names");
  const bool has_real_net =
      std::find(flushed_nets.begin(), flushed_nets.end(), real_net_name) != flushed_nets.end();
  const bool has_n_mid =
      std::find(flushed_nets.begin(), flushed_nets.end(), "n_mid") != flushed_nets.end();
  check(has_real_net && has_n_mid, "flushDirtyToIdb missing expected dirty net names");
  // Second immediate incremental flush must be a clean no-op (zero dirty nets)
  std::vector<std::string> second_flush_nets;
  check(dv.flushDirtyToIdb(&second_flush_nets), "second flushDirtyToIdb failed");
  check(second_flush_nets.empty(), "second flushDirtyToIdb should report 0 dirty nets");

  // Flush and detach (Exclusive Writer Protocol)
  session.flushAllAndDetach();
  check(!dv.isAttached(), "must be detached after flushAllAndDetach");

  auto conn = fx.design->validateConnectivity(/*check_floating=*/false);
  check(conn.ok, "iDB validateConnectivity failed after flushToIdb");
  check(fx.design->get_instance_list()->find_instance("u_out_buf") == nullptr,
        "removed buffer still in iDB after flush");
  check(fx.design->get_net_list()->find_net("n_out") != nullptr,
        "IO-port survivor net n_out missing in iDB after flush");
  auto* new_buf_raw = fx.design->get_instance_list()->find_instance(real_buf_name);
  check(new_buf_raw != nullptr, "inserted buffer missing in iDB after flush");
  auto* vdd_pin = new_buf_raw->get_pin_by_term("VDD");
  auto* vss_pin = new_buf_raw->get_pin_by_term("VSS");
  check(vdd_pin && vdd_pin->get_special_net() != nullptr &&
            vdd_pin->get_special_net()->get_net_name() == "VDD",
        "newly inserted buffer VDD not auto-connected to SpecialNet");
  check(vss_pin && vss_pin->get_special_net() != nullptr &&
            vss_pin->get_special_net()->get_net_name() == "VSS",
        "newly inserted buffer VSS not auto-connected to SpecialNet");

  // Re-attach fresh EcoSession and verify hash matches pre-flush committed_hash!
  ieco::EcoSession session2;
  check(session2.design().attach(fx.design.get(), fx.layout.get()), "re-attach failed");
  session2.design().markExternalPadOnlyNetsDontTouch();
  const uint64_t reattached_hash = session2.design().computeStructureHash();
  check(reattached_hash == committed_hash,
        "re-attached structure hash differs from pre-flush committed hash");

  // Regression test: cloneInst must refuse dont_touch or clock input nets cleanly.
  {
    auto& dv2 = session2.design();
    const uint64_t pre_clone_hash = dv2.computeStructureHash();
    const ieco::InstId g_drv = dv2.findInst("u_drv");
    const ieco::PinId drv_in = (g_drv != ieco::kInvalidId) ? dv2.findInstPin(g_drv, "A") : ieco::kInvalidId;
    const ieco::NetId n_in = (drv_in != ieco::kInvalidId) ? dv2.pinNet(drv_in) : ieco::kInvalidId;
    const ieco::NetId n_mid2 = dv2.findNet("n_mid");
    check(g_drv != ieco::kInvalidId && n_in != ieco::kInvalidId && n_mid2 != ieco::kInvalidId,
          "cloneInst guard setup lookup failed");
    ieco::PinId one_load = ieco::kInvalidId;
    for (ieco::PinId p : dv2.netPins(n_mid2)) {
      if (p != dv2.netDriverPin(n_mid2) && dv2.isPinAlive(p)) {
        one_load = p;
        break;
      }
    }
    check(one_load != ieco::kInvalidId, "cloneInst guard missing load pin");
    // Mark input net dont_touch -> cloneInst must fail and leave design untouched.
    dv2.setDontTouchNet(n_in, true);
    const uint64_t dt_hash = dv2.computeStructureHash();
    const ieco::InstId blocked_dt =
        dv2.cloneInst(g_drv, std::span<const ieco::PinId>(&one_load, 1), {3000, 2000}, "dt_cl");
    check(blocked_dt == ieco::kInvalidId, "cloneInst must reject dont_touch input net");
    check(dv2.computeStructureHash() == dt_hash,
          "rejected cloneInst mutated design structure hash");
    dv2.setDontTouchNet(n_in, false);
    check(dv2.computeStructureHash() == pre_clone_hash,
          "restored dont_touch flag should restore pre-clone hash");
  }

  // Regression test: NetRcExtractor co-located pins must attach via zero-length stubs
  // to their true nearest tree node (no phantom jump to distant unoccupied nodes, order-invariant C).
  {
    auto& dv2 = session2.design();
    const ieco::NetId n_mid2 = dv2.findNet("n_mid");
    const ieco::InstId g1 = dv2.findInst("u_g1");
    const ieco::InstId g2 = dv2.findInst("u_g2");
    check(n_mid2 != ieco::kInvalidId && g1 != ieco::kInvalidId && g2 != ieco::kInvalidId,
          "NetRcExtractor test lookup failed");
    // Move u_g1 and u_g2 to exact same coordinates so their A pins on n_mid are co-located!
    ieco::EcoTransaction rc_tx(dv2);
    check(dv2.moveInst(g1, {4000, 1000}, ieco::Orient::kN), "move g1 failed");
    check(dv2.moveInst(g2, {4000, 1000}, ieco::Orient::kN), "move g2 failed");
    const ieco::PinId drv_p = dv2.netDriverPin(n_mid2);
    const ieco::PointDbu dp = dv2.pinLocation(drv_p);
    const ieco::PointDbu sp = dv2.pinLocation(dv2.findInstPin(g1, "A"));
    // Build a 3D route tree with driver node, shared sink node (at sp), AND a distant 100um tail node.
    // Under the old bug, the 2nd co-located pin skipped sp (already occupied!) and jumped 100um to tail!
    ieco::RouteTree3D rtree;
    rtree.net = n_mid2;
    rtree.segments.push_back({dp.x, dp.y, 1, sp.x, sp.y, 1});
    rtree.segments.push_back({sp.x, sp.y, 1, sp.x + 100000, sp.y, 1});  // 100um distant tail
    const std::vector<ieco::LayerRcEntry> rc_tbl = {
        {1.0e6, 2.0e-10, 2.0},
        {1.0e6, 2.0e-10, 2.0},
    };
    const ieco::NetRcTree rc = ieco::extractNetRcFromSegments(dv2, rtree, rc_tbl);
    double total_c = 0.0;
    for (double c : rc.node_cap_f) total_c += c;
    for (const auto& s : rc.segments) total_c += s.capacitance_f;
    // Expected wire cap: exact route segments + exact stubs for any other pins on n_mid (e.g. real_buf),
    // WITHOUT any 100um phantom stub (which would add +20 fF!).
    const double dbu_m = static_cast<double>(dv2.dbuPerMicron()) * 1e6;
    double tree_c = 0.0;
    for (const auto& seg : rtree.segments) {
      const double len_dbu = static_cast<double>(std::abs(seg.x2 - seg.x1)) +
                             static_cast<double>(std::abs(seg.y2 - seg.y1));
      tree_c += (len_dbu / dbu_m) * 2.0e-10;
    }
    // Check that EVERY alive pin on n_mid appears in rc.node_pins and total_c has no 100um jump.
    uint32_t anchored_pins = 0;
    for (ieco::PinId np : rc.node_pins) {
      if (np != ieco::kInvalidId) ++anchored_pins;
    }
    uint32_t expected_pins = 0;
    for (ieco::PinId p : dv2.netPins(n_mid2)) {
      if (dv2.isPinAlive(p)) ++expected_pins;
    }
    check(anchored_pins == expected_pins,
          "NetRcExtractor must anchor all alive pins including co-located pins");
    // Max possible legitimate stub cap for real_buf (at 5200,1000 -> ~1.2um from sp=4000,1000) is < 2fF,
    // whereas jumping to sp+100000 would add >= 20fF!
    check(total_c < tree_c + 5.0e-15,
          "NetRcExtractor fabricated phantom distant-node stub cap for co-located pins");
    rc_tx.rollback();
  }

  // Regression test: ScopedTrialNaming must isolate speculative/shadow names so
  // persistent uniqueNameCounter() is bit-identical before and after rolled-back trials!
  {
    const uint64_t ctr_before = dv.uniqueNameCounter();
    std::string tr_inst_1, tr_net_1, tr_inst_2;
    {
      ieco::DesignView::ScopedTrialNaming trial_guard(dv, "hfn");
      check(dv.inTrialNamingDomain(), "inTrialNamingDomain must be true inside scope");
      tr_inst_1 = dv.makeUniqueInstName("buf");
      tr_net_1 = dv.makeUniqueNetName("net");
      check(tr_inst_1.find("_tr") != std::string::npos && tr_inst_1.find("_hfn_") != std::string::npos,
            "trial instance name must include trial domain tag");
      check(dv.uniqueNameCounter() == ctr_before,
            "trial naming must NOT advance persistent uniqueNameCounter");
    }
    check(!dv.inTrialNamingDomain(), "inTrialNamingDomain must be false after scope");
    check(dv.uniqueNameCounter() == ctr_before,
          "persistent uniqueNameCounter must remain bit-identical after trial scope");
    {
      ieco::DesignView::ScopedTrialNaming trial_guard2(dv, "hfn");
      tr_inst_2 = dv.makeUniqueInstName("buf");
      check(tr_inst_2 != tr_inst_1, "subsequent trial domain must never alias previous trial name");
    }
    const std::string persist_name = dv.makeUniqueInstName("buf");
    check(persist_name == "buf_" + std::to_string(ctr_before),
          "next persistent name must match exact pre-shadow counter");
  }

  // Regression test: nested preserveNetPinOrder after outer membership mutation
  // must never corrupt net<->pin incidence on outer rollback.
  {
    auto& dv2 = session2.design();
    const ieco::NetId n_mid2 = dv2.findNet("n_mid");
    const ieco::InstId g1 = dv2.findInst("u_g1");
    const std::vector<ieco::PinId> orig_mid_pins = dv2.netPins(n_mid2);
    const ieco::PinId p_g1_a = dv2.findInstPin(g1, "A");
    const ieco::PinId p_g1_b = dv2.findInstPin(g1, "B");
    check(p_g1_a != ieco::kInvalidId && p_g1_b != ieco::kInvalidId, "nested pin-order test pins missing");
    check(dv2.pinNet(p_g1_a) == n_mid2 && dv2.pinNet(p_g1_b) != n_mid2,
          "nested pin-order test precondition failed");
    const ieco::NetId orig_g1_b_net = dv2.pinNet(p_g1_b);
    {
      ieco::EcoTransaction outer(dv2);
      // Outer mutates n_mid membership while keeping pin count identical: remove p_g1_a, add p_g1_b.
      check(dv2.disconnectPin(p_g1_a), "nested pin-order outer disconnect failed");
      check(dv2.connectPin(p_g1_b, n_mid2), "nested pin-order outer connect failed");
      check(dv2.netPins(n_mid2).size() == orig_mid_pins.size(), "nested pin-order size invariant failed");
      {
        ieco::EcoTransaction inner(dv2);
        inner.preserveNetPinOrder(n_mid2);
        inner.commit();
      }
      outer.rollback();
    }
    const std::vector<ieco::PinId> after_mid_pins = dv2.netPins(n_mid2);
    check(after_mid_pins == orig_mid_pins,
          "outer rollback must restore exact original n_mid pins, not inner post-mutation snapshot");
    check(dv2.pinNet(p_g1_a) == n_mid2, "p_g1_a must remain connected to n_mid after rollback");
    check(dv2.pinNet(p_g1_b) == orig_g1_b_net, "p_g1_b must be restored to its original net");
    for (ieco::PinId p : after_mid_pins) {
      check(dv2.pinNet(p) == n_mid2, "incidence invariant violated: pin in netPins(n_mid) has wrong pinNet");
    }
  }

  // Performance & parity test: O(N) SpecialNet wildcard materialization & O(|targets|) supply reconnect.
  // 10,000 instances x 2 wildcard special nets (VDD, VSS), 20x repeated materialization + ECO create/flush,
  // asserting 100% exact pin connectivity (zero duplicates) AND total wall time < 200 ms.
  {
    auto big_layout = std::make_unique<idb::IdbLayout>();
    auto* lunits = new idb::IdbUnits();
    lunits->set_microns_dbu(1000);
    big_layout->set_units(lunits);
    big_layout->initDie(0, 0, 2000000, 1000000);

    auto* site = big_layout->get_sites()->add_site_list("core");
    site->set_width(200);
    site->set_height(1000);
    site->set_type_core();
    big_layout->get_sites()->set_core_site(site);
    big_layout->createRow("ROW_0", "core", 0, 0, idb::IdbOrient::kN_R0, 10000, 1, 200, 0);

    auto* mlist = big_layout->get_cell_master_list();
    addMaster(mlist, site, "BUFX1", 400, 1000, idb::CellMasterType::kCore,
              {{"A", idb::IdbConnectDirection::kInput, idb::IdbConnectType::kSignal, 100, 500},
               {"Y", idb::IdbConnectDirection::kOutput, idb::IdbConnectType::kSignal, 300, 500},
               {"VDD", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kPower, 200, 1000},
               {"VSS", idb::IdbConnectDirection::kInOut, idb::IdbConnectType::kGround, 200, 0}});

    auto big_design = std::make_unique<idb::IdbDesign>(big_layout.get());
    big_design->set_design_name("ieco_specialnet_perf");
    auto* dunits = new idb::IdbUnits();
    dunits->set_microns_dbu(1000);
    big_design->set_units(dunits);

    auto* vdd = big_design->createOrFindSpecialNet("VDD", idb::IdbConnectType::kPower);
    vdd->add_wildcard_instance_pin("VDD");
    auto* vss = big_design->createOrFindSpecialNet("VSS", idb::IdbConnectType::kGround);
    vss->add_wildcard_instance_pin("VSS");

    constexpr int kNumInsts = 10000;
    constexpr int kNumRepeats = 20;
    big_design->get_instance_list()->init(kNumInsts + kNumRepeats);
    for (int i = 0; i < kNumInsts; ++i) {
      big_design->createInstance("u_cell_" + std::to_string(i), "BUFX1",
                                 idb::IdbInstanceType::kNetlist,
                                 idb::IdbPlacementStatus::kPlaced,
                                 idb::IdbOrient::kN_R0, (i % 5000) * 400, (i / 5000) * 1000);
    }

    ieco::EcoSession perf_session;
    auto& pdv = perf_session.design();
    check(pdv.attach(big_design.get(), big_layout.get()), "perf attach failed");
    const ieco::MasterId perf_buf = pdv.findMaster("BUFX1");
    check(perf_buf != ieco::kInvalidId, "perf BUFX1 master missing");

    const auto t0 = std::chrono::steady_clock::now();
    const int32_t first_mat = big_design->materializeAllSpecialNetWildcardPins();
    check(first_mat == 2 * kNumInsts,
          "initial materializeAllSpecialNetWildcardPins must connect all 20,000 VDD/VSS pins");
    for (int r = 0; r < kNumRepeats; ++r) {
      check(big_design->materializeAllSpecialNetWildcardPins() == 0,
            "repeat materializeAllSpecialNetWildcardPins must connect 0 duplicate pins");
      check(big_design->materializeSpecialNetWildcardPins(vdd) == 0,
            "repeat materializeSpecialNetWildcardPins(vdd) must connect 0 duplicate pins");
      check(big_design->materializeSpecialNetWildcardPins(vss) == 0,
            "repeat materializeSpecialNetWildcardPins(vss) must connect 0 duplicate pins");
      check(pdv.reconnectSupplies() == 0,
            "repeat reconnectSupplies must connect 0 duplicate pins");

      const ieco::InstId new_inst =
          pdv.createInst("u_eco_buf_" + std::to_string(r), perf_buf, {r * 400, 4000}, ieco::Orient::kN);
      check(new_inst != ieco::kInvalidId, "perf createInst failed");
      check(pdv.flushDirtyToIdb(), "perf flushDirtyToIdb failed");
    }
    const auto t1 = std::chrono::steady_clock::now();
    const double elapsed_ms =
        std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;

    const size_t expected_total = static_cast<size_t>(kNumInsts + kNumRepeats);
    check(vdd->get_instance_pin_list()->get_pin_num() == expected_total,
          "VDD pin count mismatch after 10k x 20 repeats");
    check(vss->get_instance_pin_list()->get_pin_num() == expected_total,
          "VSS pin count mismatch after 10k x 20 repeats");
    check(vdd->get_instance_list()->get_instance_list().size() == expected_total,
          "VDD instance count mismatch after 10k x 20 repeats");
    check(vss->get_instance_list()->get_instance_list().size() == expected_total,
          "VSS instance count mismatch after 10k x 20 repeats");
    for (auto* inst : big_design->get_instance_list()->get_instance_list()) {
      auto* p_vdd = inst->get_pin_by_term("VDD");
      auto* p_vss = inst->get_pin_by_term("VSS");
      check(p_vdd != nullptr && p_vdd->get_special_net() == vdd && vdd->has_instance_pin(p_vdd),
            "VDD pin connectivity parity failed");
      check(p_vss != nullptr && p_vss->get_special_net() == vss && vss->has_instance_pin(p_vss),
            "VSS pin connectivity parity failed");
    }
    std::cout << "specialnet_wildcard_10k_x20_ms=" << elapsed_ms << "\n";
    check(elapsed_ms < 200.0,
          "SpecialNet 10k x 20 wildcard materialization + supply reconnect exceeded 200 ms budget (" +
              std::to_string(elapsed_ms) + " ms)");
  }

  std::cout << "ieco_idb_eco_test PASSED\n";
  return 0;
}

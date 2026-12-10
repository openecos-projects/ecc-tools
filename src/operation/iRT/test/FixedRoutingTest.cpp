#include <cassert>
#include <set>

#include "FixedRouting.h"
#include "IdbViaMaster.h"

int main()
{
  using namespace idb;
  IdbLayerRouting bottom, top;
  IdbLayerCut cut;
  bottom.set_type(IdbLayerType::kLayerRouting);
  top.set_type(IdbLayerType::kLayerRouting);
  cut.set_type(IdbLayerType::kLayerCut);
  bottom.set_order(1);
  cut.set_order(2);
  top.set_order(3);
  bottom.set_width(10);
  IdbNet net;
  auto pin = [&](IdbLayer* layer, int x) {
    auto* p = net.get_io_pins()->add_pin_list(std::to_string(x));
    auto* port = new IdbLayerShape;
    port->set_layer(layer);
    port->add_rect(x - 1, -1, x + 1, 1);
    p->get_port_box_list().push_back(port);
  };
  pin(&bottom, 0);
  pin(&top, 100);
  auto* wires = net.get_wire_list();
  auto* fixed = wires->add_wire();
  fixed->set_wire_state(IdbWiringStatement::kFixed);
  auto* body = fixed->add_segment();
  body->set_layer(&bottom);
  body->add_point(0, 0);
  body->add_flush_point(100, 0, 0);
  auto* via_wire = wires->add_wire();
  via_wire->set_wire_state(IdbWiringStatement::kRouted);
  auto* via = new IdbVia;
  auto* master = new IdbViaMaster;
  master->get_bottom_layer_shape()->set_layer(&bottom);
  master->get_bottom_layer_shape()->add_rect(-5, -5, 5, 5);
  master->get_top_layer_shape()->set_layer(&top);
  master->get_top_layer_shape()->add_rect(-5, -5, 5, 5);
  master->get_cut_layer_shape()->set_layer(&cut);
  master->get_cut_layer_shape()->add_rect(-4, -1, -2, 1);
  master->get_cut_layer_shape()->add_rect(2, -1, 4, 1);
  via->set_instance(master);
  via->set_coordinate(100, 0);
  auto* vias = via_wire->add_segment();
  vias->set_via(via);
  vias->set_is_via(true);
  assert(!irt::fixedGeometryConnectsPins(net));
  via_wire->set_wire_state(IdbWiringStatement::kCover);
  assert(irt::fixedGeometryConnectsPins(net));
  wires->add_wire()->set_wire_state(IdbWiringStatement::kRouted);
  irt::clearRoutedWires(*wires);
  assert(wires->get_num() == 2);
  assert(wires->find_wire(0) == fixed && wires->find_wire(1) == via_wire);
  std::multiset<std::pair<int, int>> extents;
  irt::visitFixedGeometry(net, [&](IdbLayer* layer, const IdbRect& r, size_t) { extents.emplace(layer->get_order(), r.get_low_x()); });
  assert((extents == std::multiset<std::pair<int, int>>{{1, -5}, {1, 95}, {2, 96}, {2, 102}, {3, 95}}));
  net.get_io_pins()->reset();
}

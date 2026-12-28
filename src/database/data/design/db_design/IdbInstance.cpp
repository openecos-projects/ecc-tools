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
/**
 * @project		iDB
 * @file		IdbInstance.h
 * @date		25/05/2021
 * @version		0.1
 * @description


        Describe Component information.
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
#include "IdbInstance.h"

#include <algorithm>
#include <unordered_set>

#include "IdbArea.h"

using namespace std;
namespace idb {
namespace {

bool is_pg_term(IdbTerm* term)
{
  return term->is_power() || term->is_ground() || term->is_pdn();
}

}  // namespace

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

IdbInstance::IdbInstance()
{
  //_property_map = IdbEnum::GetInstance()->get_instance_property();
  _name = "";
  //   _master_name = "";
  _cell_master = nullptr;

  //   _type = IdbInstanceType::kNetlist;
  _type = IdbInstanceType::kNone;
  _status = IdbPlacementStatus::kNone;
  _orient = IdbOrient::kNone;

  _weight = -1;

  _halo = nullptr;
  _route_halo = nullptr;
  _region = nullptr;
}

IdbInstance::~IdbInstance()
{
  _pin_list.reset();

  if (_halo) {
    delete _halo;
    _halo = nullptr;
  }

  if (_route_halo) {
    delete _route_halo;
    _route_halo = nullptr;
  }

  set_obs_box_list();
}

void IdbInstance::set_type(string type)
{
  _type = IdbEnum::GetInstance()->get_instance_property()->get_type(type);
}

bool IdbInstance::is_flip_flop()
{
  if (_flip_flop_flag != -1) {
    return _flip_flop_flag == 1 ? true : false;
  } else {
    for (IdbPin* pin : _pin_list.get_pin_list()) {
      IdbTerm* term = pin->get_term();
      if (term->get_type() == IdbConnectType::kClock) {
        return true;
      }
    }
  }

  return false;
}

int IdbInstance::get_logic_pin_num()
{
  return _pin_list.get_net_pin_num();
}

uint IdbInstance::get_connected_pin_num()
{
  return _pin_list.get_connected_pin_num();
}

void IdbInstance::set_orient(IdbOrient orient, bool b_update)
{
  invalidate_geometry();
  _orient = orient;
  if (b_update) {
    //   set_pin_list();
    set_bounding_box();
    set_pin_list_coodinate();
    set_halo_coodinate();
    set_obs_box_list();
  }
}

void IdbInstance::set_orient_by_enum(int32_t lef_orient)
{
  set_orient(IdbEnum::GetInstance()->get_site_property()->get_orient_idb_value(lef_orient), false);
}

void IdbInstance::set_status_by_def_enum(int32_t status)
{
  set_status(IdbEnum::GetInstance()->get_instance_property()->get_status(status));
}
// initialize pin list while setting cell master
void IdbInstance::set_cell_master(IdbCellMaster* cell_master)
{
  invalidate_geometry();
  _cell_master = cell_master;
  set_pin_list();

  //   set_bounding_box();
}

void IdbInstance::set_pin_list()
{
  _pg_pins_pending = false;
  if (_cell_master == nullptr) {
    return;
  }
  const auto terms = _cell_master->get_term_list();
  _pin_list.init(terms.size());
  for (auto* term : terms) {
    if (is_pg_term(term)) {
      _pg_pins_pending = true;
    } else {
      add_term_pin(term);
    }
  }
}

IdbPin* IdbInstance::add_term_pin(IdbTerm* term)
{
  auto* pin = _pin_list.add_pin_list();
  pin->set_term(term);
  pin->set_instance(this);
  if (_pin_geometry_initialized) {
    update_pin_geometry(pin);
  }
  return pin;
}

IdbPin* IdbInstance::find_existing_pin(std::string_view pin_name)
{
  for (auto* pin : _pin_list.get_pin_list()) {
    if (pin != nullptr && pin->get_pin_name() == pin_name) {
      return pin;
    }
  }
  return nullptr;
}

IdbPins* IdbInstance::get_pin_list()
{
  ensure_pg_pins();
  return &_pin_list;
}

void IdbInstance::ensure_pg_pins()
{
  if (!_pg_pins_pending) {
    return;
  }

  // Restore the master term order expected by callers enumerating all pins.
  const auto terms = _cell_master->get_term_list();
  auto& pins = _pin_list.get_pin_list();
  size_t position = 0;
  for (auto* term : terms) {
    auto found = std::find_if(pins.begin() + position, pins.end(), [term](IdbPin* pin) { return pin->get_term() == term; });
    if (found != pins.end()) {
      std::rotate(pins.begin() + position, found, found + 1);
      ++position;
    } else if (is_pg_term(term)) {
      add_term_pin(term);
      std::rotate(pins.begin() + position, pins.end() - 1, pins.end());
      ++position;
    }
  }
  _pg_pins_pending = false;
}

IdbPin* IdbInstance::addPin(string name)
{
  IdbPin* pin = new IdbPin();
  pin->set_pin_name(name);
  pin->set_instance(this);
  _pin_list.add_pin_list(pin);

  return pin;
}

IdbPin* IdbInstance::get_pin(string pin_name)
{
  if (auto* pin = find_existing_pin(pin_name); pin != nullptr) {
    return pin;
  }
  return get_pin_by_term(std::move(pin_name));
}

IdbPin* IdbInstance::get_pin_by_term(string term_name)
{
  if (auto* pin = _pin_list.find_pin_by_term(term_name); pin != nullptr) {
    return pin;
  }
  if (_pg_pins_pending) {
    auto* term = _cell_master->findTerm(term_name);
    if (term != nullptr && is_pg_term(term)) {
      return add_term_pin(term);
    }
  }
  return nullptr;
}

int IdbInstance::get_connected_pin_number()
{
  int number = 0;
  for (auto pin : _pin_list.get_pin_list()) {
    if (pin->get_net() != nullptr) {
      ++number;
    }
  }

  return number;
}

IdbHalo* IdbInstance::set_halo(IdbHalo* halo)
{
  if (_halo != halo) {
    delete _halo;
    _halo = halo;
  }
  if (_halo == nullptr) {
    _halo = new IdbHalo();
  }
  return _halo;
}

IdbRouteHalo* IdbInstance::set_route_halo(IdbRouteHalo* route_halo)
{
  if (_route_halo != route_halo) {
    delete _route_halo;
    _route_halo = route_halo;
  }
  if (_route_halo == nullptr) {
    _route_halo = new IdbRouteHalo();
  }
  return _route_halo;
}

void IdbInstance::set_coodinate(int32_t x, int32_t y, bool b_update)
{
  invalidate_geometry();
  _coordinate.set_xy(x, y);
  if (b_update) {
    set_bounding_box();
    set_pin_list_coodinate();
    set_halo_coodinate();
    set_obs_box_list();

    //   get_origin_coordinate();
  }
}

void IdbInstance::set_coodinate(IdbCoordinate<int32_t> coord, bool b_update)
{
  return set_coodinate(coord.get_x(), coord.get_y(), b_update);
}

void IdbInstance::set_pin_list_coodinate()
{
  if (_cell_master == nullptr) {
    return;
  }
  _pin_geometry_initialized = true;
  for (auto* pin : _pin_list.get_pin_list()) {
    update_pin_geometry(pin);
  }
}

void IdbInstance::update_pin_geometry(IdbPin* pin)
{
  auto* term = pin->get_term();
  if (term == nullptr || term->get_port_number() == 0) {
    return;
  }
  pin->set_average_coordinate(_coordinate.get_x() + term->get_average_position().get_x(),
                              _coordinate.get_y() + term->get_average_position().get_y());
  pin->set_bounding_box();
  pin->set_grid_coordinate();
}

void IdbInstance::set_halo_coodinate()
{
  if (_cell_master->is_block()) {
    IdbHalo* halo = get_halo();
    if (halo != nullptr) {
      halo->set_bounding_box(get_bounding_box());
    }
  }
}

bool IdbInstance::set_bounding_box()
{
  IdbOrientTransform db_transform(_orient, &_coordinate, _cell_master->get_width(), _cell_master->get_height());

  IdbRect* rect_instance = get_bounding_box();

  int32_t ll_x = _coordinate.get_x();
  int32_t ll_y = _coordinate.get_y();
  int32_t ur_x = _coordinate.get_x() + _cell_master->get_width();
  int32_t ur_y = _coordinate.get_y() + _cell_master->get_height();
  rect_instance->set_rect(ll_x, ll_y, ur_x, ur_y);
  return db_transform.transformRect(rect_instance);
}

IdbCoordinate<int32_t> IdbInstance::get_origin_coordinate()
{
  IdbOrientTransform db_transform(_orient, &_coordinate, _cell_master->get_width(), _cell_master->get_height());

  int32_t x = _cell_master->get_origin_x() + _coordinate.get_x();
  int32_t y = _cell_master->get_origin_y() + _coordinate.get_y();
  IdbCoordinate<int32_t> orgin(x, y);
  db_transform.transformCoordinate(&orgin);

  return orgin;
}
/**
 * @brief
 *
 * @param coord_x coordinate x in cell master
 * @param coord_y coordinate y in cell master
 * @return IdbCoordinate<int32_t>
 */
void IdbInstance::transformCoordinate(int32_t& coord_x, int32_t& coord_y)
{
  IdbOrientTransform db_transform(_orient, &_coordinate, _cell_master->get_width(), _cell_master->get_height());

  int32_t x = coord_x + _coordinate.get_x();
  int32_t y = coord_y + _coordinate.get_y();
  IdbCoordinate<int32_t> trans_coord(x, y);
  db_transform.transformCoordinate(&trans_coord);

  coord_x = trans_coord.get_x();
  coord_y = trans_coord.get_y();
}

set<IdbInstance*> IdbInstance::findNetAdjacentInstanceList()
{
  set<IdbInstance*> adjacent_instance_list;
  for (IdbPin* pin : _pin_list.get_pin_list()) {
    if (pin == nullptr || !pin->is_net_pin()) {
      continue;
    }

    for (IdbInstance* instance : pin->get_net()->get_instance_list()->get_instance_list()) {
      if (instance->get_cell_master()->is_core()) {
        adjacent_instance_list.insert(instance);
      }
    }
  }

  return adjacent_instance_list;
}

bool IdbInstance::is_io_instance()
{
  for (IdbPin* pin : _pin_list.get_pin_list()) {
    IdbNet* net = pin->get_net();
    if (net == nullptr) {
      continue;
    }
    if (net->has_io_pins()) {
      return true;
    }
  }
  return false;
}

bool IdbInstance::is_clock_instance()
{
  for (IdbPin* pin : _pin_list.get_pin_list()) {
    IdbNet* net = pin->get_net();
    if (net == nullptr) {
      continue;
    }
    if (net->is_clock()) {
      return true;
    }
  }
  return false;
}

void IdbInstance::invalidate_geometry()
{
  for (auto* pin : _pin_list.get_pin_list()) {
    pin->invalidate_port_geometry();
  }
  if (_obs_box_list) {
    for (auto* shape : *_obs_box_list) {
      delete shape;
    }
    _obs_box_list.reset();
  }
}

void IdbInstance::set_obs_box_list()
{
  if (_obs_box_list) {
    for (auto* shape : *_obs_box_list) {
      delete shape;
    }
    _obs_box_list.reset();
  }
  _has_obs_geometry = _cell_master != nullptr;
}

void IdbInstance::visit_obs_shapes(const std::function<void(const IdbPin::PortShape&)>& visit)
{
  if (_obs_box_list) {
    for (auto* shape : *_obs_box_list) {
      if (shape != nullptr) {
        visit({shape});
      }
    }
  } else if (_has_obs_geometry && _cell_master != nullptr) {
    for (auto* obs : _cell_master->get_obs_list()) {
      for (auto* layer : obs->get_obs_layer_list()) {
        visit({layer->get_shape(), &_coordinate, _orient, static_cast<int32_t>(_cell_master->get_width()),
               static_cast<int32_t>(_cell_master->get_height())});
      }
    }
  }
}

const vector<IdbLayerShape*>& IdbInstance::cached_obs_boxes() const
{
  static const vector<IdbLayerShape*> empty;
  return _obs_box_list ? *_obs_box_list : empty;
}

vector<IdbLayerShape*>& IdbInstance::get_obs_box_list()
{
  if (!_obs_box_list) {
    auto shapes = std::make_unique<vector<IdbLayerShape*>>();
    visit_obs_shapes([&](const IdbPin::PortShape& obs) {
      auto* shape = new IdbLayerShape();
      shape->set_layer(obs.shape->get_layer());
      for (auto* rect : obs.shape->get_rect_list()) {
        shape->add_rect(obs.transform(rect));
      }
      shapes->emplace_back(shape);
    });
    _obs_box_list = std::move(shapes);
  }
  return *_obs_box_list;
}
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
IdbInstanceList::IdbInstanceList(bool indexed)
{
  if (indexed) {
    _instance_map = std::make_unique<NameIndex>();
  }
}

void IdbInstanceList::init(int32_t size)
{
  _instance_list.reserve(size);
  if (_instance_map) {
    _instance_map->reserve(size);
  }
}

IdbInstanceList::~IdbInstanceList()
{
  reset();
}

vector<IdbInstance*> IdbInstanceList::get_macro_list()
{
  vector<IdbInstance*> macro_list;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->is_block()) {
      macro_list.push_back(inst);
    }
  }

  return macro_list;
}

void IdbInstanceList::reset(bool delete_memory)
{
  if (_instance_map) {
    _instance_map->clear();
  }
  _ref_index.reset();

  for (auto* inst : _instance_list) {
    if (inst == nullptr) {
      continue;
    }
    if (_instance_map && inst->_name_owner == this) {
      inst->_name_owner = nullptr;
    }
    if (delete_memory) {
      delete inst;
    }
  }
  _instance_list.clear();
  std::vector<IdbInstance*>().swap(_instance_list);
}

IdbInstance* IdbInstanceList::find_instance(std::string_view name)
{
  if (_instance_map) {
    const auto it = _instance_map->find(name);
    return it == _instance_map->end() ? nullptr : it->second;
  }

  const auto it = std::find_if(_instance_list.begin(), _instance_list.end(),
                               [name](auto* instance) { return instance != nullptr && instance->get_name() == name; });
  return it == _instance_list.end() ? nullptr : *it;
}

IdbInstance* IdbInstanceList::find_instance(size_t index)
{
  if (_instance_list.size() > index) {
    return _instance_list.at(index);
  }

  return nullptr;
}

void IdbInstance::set_name(string name)
{
  if (_name_owner == nullptr) {
    _name = std::move(name);
  } else {
    _name_owner->rename_instance(_name, std::move(name));
  }
}

bool IdbInstanceList::rename_instance(string old_name, string new_name)
{
  if (old_name == new_name) {
    return true;
  }
  auto* instance = find_instance(old_name);
  if (instance == nullptr || new_name.empty() || find_instance(new_name) != nullptr) {
    return false;
  }
  if (instance->_name_owner != nullptr && instance->_name_owner != this) {
    return instance->_name_owner->rename_instance(std::move(old_name), std::move(new_name));
  }
  if (_instance_map) {
    _instance_map->erase(old_name);
  }
  instance->_name = std::move(new_name);
  if (_instance_map) {
    _instance_map->emplace(instance->get_name(), instance);
  }
  return true;
}

bool IdbInstanceList::contains(IdbInstance* instance)
{
  if (instance == nullptr) {
    return false;
  }
  if (_instance_map && instance->_name_owner == this && !instance->get_name().empty()) {
    return find_instance(instance->get_name()) == instance;
  }
  if (_ref_index) {
    return _ref_index->contains(instance);
  }
  return std::find(_instance_list.begin(), _instance_list.end(), instance) != _instance_list.end();
}

void IdbInstanceList::index_reference(IdbInstance* instance)
{
  if (_ref_index) {
    if (instance != nullptr && !_instance_list.empty()) {
      (*_ref_index)[instance] = _instance_list.size() - 1;
    }
  } else if (_instance_list.size() > 32) {
    _ref_index = std::make_unique<std::unordered_map<IdbInstance*, size_t>>();
    _ref_index->reserve(_instance_list.size());
    for (size_t index = 0; index < _instance_list.size(); ++index) {
      if (_instance_list[index] != nullptr) {
        (*_ref_index)[_instance_list[index]] = index;
      }
    }
  }
}

vector<IdbInstance*> IdbInstanceList::find_instance_by_master(string master_name)
{
  vector<IdbInstance*> inst_list;

  for (auto* inst : _instance_list) {
    if (inst->get_cell_master()->get_name() == master_name) {
      inst_list.push_back(inst);
    }
  }

  return inst_list;
}

IdbInstance* IdbInstanceList::add_instance(IdbInstance* instance)
{
  IdbInstance* pInstance = instance;
  if (pInstance == nullptr) {
    pInstance = new IdbInstance();
  }

  if (!pInstance->get_name().empty()) {
    IdbInstance* existed_inst = find_instance(pInstance->get_name());
    if (existed_inst != nullptr) {
      return existed_inst;
    }
  } else if (contains(pInstance)) {
    return pInstance;
  }

  pInstance->set_id(_mutex_index++);
  _instance_list.emplace_back(pInstance);
  if (_instance_map) {
    pInstance->_name_owner = this;
    if (!pInstance->get_name().empty()) {
      (*_instance_map)[pInstance->get_name()] = pInstance;
    }
  }
  index_reference(pInstance);

  return pInstance;
}

IdbInstance* IdbInstanceList::add_instance(string name)
{
  IdbInstance* existed_inst = find_instance(name);
  if (existed_inst != nullptr) {
    return existed_inst;
  }

  IdbInstance* pInstance = new IdbInstance();
  pInstance->set_id(_mutex_index++);
  pInstance->set_name(name);
  _instance_list.emplace_back(pInstance);
  if (_instance_map) {
    pInstance->_name_owner = this;
    (*_instance_map)[pInstance->get_name()] = pInstance;
  }
  index_reference(pInstance);

  return pInstance;
}

bool IdbInstanceList::add_instance_ref(IdbInstance* instance)
{
  if (instance == nullptr) {
    return false;
  }

  if (contains(instance)) {
    return true;
  }

  const auto& name = instance->get_name();
  if (!name.empty()) {
    // References from the same owning design already have unique names.
    auto* first_owner = _instance_list.empty() ? nullptr : _instance_list.front()->_name_owner;
    if (_instance_map || first_owner == nullptr || first_owner != instance->_name_owner) {
      if (auto* existing = find_instance(name); existing != nullptr) {
        return existing == instance;
      }
    }
  }
  _instance_list.emplace_back(instance);
  if (_instance_map && !name.empty()) {
    _instance_map->emplace(name, instance);
  }
  index_reference(instance);
  return true;
}

bool IdbInstanceList::add_instance_refs(const std::vector<IdbInstance*>& instances)
{
  const auto before = _instance_list.size();
  _instance_list.reserve(before + instances.size());
  for (auto* instance : instances) {
    if (!add_instance_ref(instance)) {
      while (_instance_list.size() > before) {
        auto* added = _instance_list.back();
        if (_instance_map) {
          _instance_map->erase(added->get_name());
        }
        if (_ref_index) {
          _ref_index->erase(added);
        }
        _instance_list.pop_back();
      }
      return false;
    }
  }

  return true;
}

bool IdbInstanceList::erase_instance_ref(string name)
{
  IdbInstance* target = find_instance(name);
  if (target == nullptr) {
    return false;
  }
  return erase_instance_ref(target);
}

bool IdbInstanceList::erase_instance_ref(IdbInstance* instance)
{
  if (instance == nullptr) {
    return false;
  }

  if (_ref_index) {
    auto map_it = _ref_index->find(instance);
    if (map_it != _ref_index->end()) {
      const size_t idx = map_it->second;
      if (idx < _instance_list.size() && _instance_list[idx] == instance) {
        if (_instance_map && !instance->get_name().empty()) {
          _instance_map->erase(instance->get_name());
        }
        if (instance->_name_owner == this) {
          instance->_name_owner = nullptr;
        }
        const size_t last = _instance_list.size() - 1;
        if (idx != last) {
          IdbInstance* moved = _instance_list[last];
          _instance_list[idx] = moved;
          if (moved != nullptr) {
            (*_ref_index)[moved] = idx;
          }
        }
        _instance_list.pop_back();
        _ref_index->erase(map_it);
        return true;
      }
      _ref_index.reset();
    } else if (_ref_index->size() == _instance_list.size()) {
      return false;
    } else {
      _ref_index.reset();
    }
  }

  auto iter = std::find(_instance_list.begin(), _instance_list.end(), instance);
  if (iter == _instance_list.end()) {
    return false;
  }

  if (_instance_map && !instance->get_name().empty()) {
    _instance_map->erase(instance->get_name());
  }
  if (instance->_name_owner == this) {
    instance->_name_owner = nullptr;
  }
  _instance_list.erase(iter);
  return true;
}

/**
 * @Brief : remove instance by name in the instance list
 * @param  name name of instance to be removed
 * @return true
 * @return false
 */
bool IdbInstanceList::remove_instance(string name)
{
  IdbInstance* target = find_instance(name);
  if (target == nullptr) {
    return false;
  }

  /// remove all the pin connection in net
  auto pins = target->get_existing_pin_list();
  for (auto pin : pins->get_pin_list()) {
    auto net = pin->get_net();
    if (net != nullptr) {
      net->remove_pin(pin);
      net->erase_instance_ref(target);
    }
  }

  /// delete instance & release resource
  if (!erase_instance_ref(target)) {
    return false;
  }
  delete target;

  return true;
}

/**
 * @brief
 * Get pin list in the instance list by the pin name list
 *
 */
int32_t IdbInstanceList::get_pin_list_by_names(vector<string> pin_name_list, IdbPins* pin_list, IdbInstanceList* instance_list)
{
  int32_t number = 0;
  for (IdbInstance* instance : _instance_list) {
    if (instance != nullptr) {
      IdbPins* instacne_pin_list = instance->get_pin_list();
      for (IdbPin* pin : instacne_pin_list->get_pin_list()) {
        vector<string>::iterator iter = std::find(pin_name_list.begin(), pin_name_list.end(), pin->get_term_name());
        if (iter != pin_name_list.end()) {
          pin_list->add_pin_list(pin);
          instance_list->add_instance_ref(instance);
          ++number;

          // just only one pin connected to current net in one instance
          break;
        }
      }
    }
  }

  return number;
}

int32_t IdbInstanceList::get_num(IdbInstanceType type)
{
  if (IdbInstanceType::kMax == type) {
    return _instance_list.size();
  }

  int32_t num = 0;

  for (auto inst : _instance_list) {
    if (type == IdbInstanceType::kMax || inst->get_type() == type) {
      num++;
      continue;
    }

    if (type == IdbInstanceType::kNetlist && IdbInstanceType::kNone == inst->get_type()) {
      num++;
    }
  }

  return num;
}

int32_t IdbInstanceList::get_num_by_master_type(CellMasterType type)
{
  if (CellMasterType::kMax == type) {
    return _instance_list.size();
  }

  int32_t num = 0;

  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() == type) {
      num++;
    }
  }

  return num;
}

int32_t IdbInstanceList::get_num_by_master_type_range(CellMasterType type_begin, CellMasterType type_end)
{
  int32_t num = 0;

  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() >= type_begin && inst->get_cell_master()->get_type() <= type_end) {
      num++;
    }
  }

  return num;
}

int32_t IdbInstanceList::get_num_core_logic()
{
  int32_t num = 0;

  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() == CellMasterType::kCore && inst->get_cell_master()->is_logic()) {
      num++;
    }
  }

  return num;
}

int32_t IdbInstanceList::get_num_physics()
{
  int32_t num = 0;

  for (auto inst : _instance_list) {
    auto cell_type = inst->get_cell_master()->get_type();
    if (cell_type == CellMasterType::kCover || cell_type == CellMasterType::kCoverBump || cell_type == CellMasterType::kPadSpacer
        || (cell_type >= CellMasterType::kCoreSpacer && cell_type <= CellMasterType::kEndcapBottomRight)) {
      num++;
    }
  }

  return num;
}

uint IdbInstanceList::get_num_clockcell()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    if (inst->is_clock_instance()) {
      number++;
    }
  }

  return number;
}

uint IdbInstanceList::get_connected_pin_num()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    number += inst->get_connected_pin_num();
  }
  return number;
}

uint IdbInstanceList::get_iopads_pin_num()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->is_pad()) {
      number += inst->get_connected_pin_num();
    }
  }
  return number;
}

uint IdbInstanceList::get_macro_pin_num()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->is_block()) {
      number += inst->get_connected_pin_num();
    }
  }
  return number;
}

uint IdbInstanceList::get_logic_pin_num()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() == CellMasterType::kCore && inst->get_cell_master()->is_logic()) {
      number += inst->get_connected_pin_num();
    }
  }
  return number;
}

uint IdbInstanceList::get_clock_pin_num()
{
  uint number = 0;
  for (auto inst : _instance_list) {
    if (inst->is_clock_instance()) {
      number += inst->get_connected_pin_num();
    }
  }
  return number;
}

uint64_t IdbInstanceList::get_area(CellMasterType type)
{
  uint64_t inst_area = 0;
  for (auto inst : _instance_list) {
    if (type == CellMasterType::kMax || inst->get_cell_master()->get_type() == type) {
      inst_area += masterArea(inst->get_cell_master());
    }
  }

  return inst_area;
}

uint64_t IdbInstanceList::get_area_by_master_type_range(CellMasterType type_begin, CellMasterType type_end)
{
  uint64_t inst_area = 0;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() >= type_begin && inst->get_cell_master()->get_type() <= type_end) {
      inst_area += masterArea(inst->get_cell_master());
    }
  }

  return inst_area;
}

uint64_t IdbInstanceList::get_area_core_logic()
{
  uint64_t inst_area = 0;
  for (auto inst : _instance_list) {
    if (inst->get_cell_master()->get_type() == CellMasterType::kCore && inst->get_cell_master()->is_logic()) {
      inst_area += masterArea(inst->get_cell_master());
    }
  }

  return inst_area;
}

uint64_t IdbInstanceList::get_area_physics()
{
  uint64_t inst_area = 0;
  for (auto inst : _instance_list) {
    auto cell_type = inst->get_cell_master()->get_type();
    if (cell_type == CellMasterType::kCover || cell_type == CellMasterType::kCoverBump || cell_type == CellMasterType::kPadSpacer
        || (cell_type >= CellMasterType::kCoreSpacer && cell_type <= CellMasterType::kEndcapBottomRight)) {
      inst_area += masterArea(inst->get_cell_master());
    }
  }

  return inst_area;
}

uint64_t IdbInstanceList::get_area_clock()
{
  uint64_t inst_area = 0;
  for (auto inst : _instance_list) {
    if (inst->is_clock_instance()) {
      inst_area += masterArea(inst->get_cell_master());
    }
  }

  return inst_area;
}

vector<IdbInstance*> IdbInstanceList::get_iopad_list(std::vector<std::string> master_list)
{
  vector<IdbInstance*> inst_list;
  if (master_list.size() == 0) {
    for (auto inst : _instance_list) {
      if (inst->get_cell_master()->is_pad() && !inst->get_cell_master()->is_spacer()) {
        inst_list.push_back(inst);
      }
    }
  } else {
    for (auto& master_name : master_list) {
      auto insts_find = find_instance_by_master(master_name);
      inst_list.insert(inst_list.end(), std::make_move_iterator(insts_find.begin()), std::make_move_iterator(insts_find.end()));
    }
  }

  return inst_list;
}

vector<IdbInstance*> IdbInstanceList::get_corner_list(std::vector<std::string> master_list)
{
  vector<IdbInstance*> inst_list;

  if (master_list.size() == 0) {
    for (auto* inst : _instance_list) {
      auto* site = inst->get_cell_master()->get_site();
      if (site != nullptr && site->is_corner_site()) {
        inst_list.push_back(inst);
      }
    }
  } else {
    for (auto& master_name : master_list) {
      auto insts_find = find_instance_by_master(master_name);
      inst_list.insert(inst_list.end(), std::make_move_iterator(insts_find.begin()), std::make_move_iterator(insts_find.end()));
    }
  }

  return inst_list;
}

}  // namespace idb

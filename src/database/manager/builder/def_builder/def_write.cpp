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
 * @file		def_write.cpp
 * @author		Yell
 * @date		25/05/2021
 * @version		0.1
* @description


        There is a def builder to write def file from data structure.
 *
 */

////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////
////////////////////////////////////////////////////////////////////////////////////////////////////////////////////

#include "def_write.h"

#include <stdarg.h>
#include <zlib.h>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <optional>
#include <string_view>

#include "../../../data/design/IdbDesign.h"
#include "boost_definition.h"
#include "utility/logger/Logger.hpp"

namespace idb {

namespace {

// Keep logical supply ports visible to DEF-to-netlist import. Their physical
// instance terminals and routing are exported through the matching SPECIALNET.
bool has_regular_pg_connection(IdbPin* pin)
{
  auto* regular = pin->get_net();
  auto* special = pin->get_special_net();
  return regular != nullptr && regular->is_pdn() && special != nullptr && regular->get_net_name() == special->get_net_name()
         && regular->get_connect_type() == special->get_connect_type();
}

struct DefBusBitName
{
  std::string base_name;
  unsigned index = 0;
  size_t left_delimiter_pos = 0;
  size_t right_delimiter_pos = 0;
};

std::optional<DefBusBitName> parseDefBusBitName(const std::string& name, const IdbBusBitChars& bus_bit_chars)
{
  if (name.empty() || name.back() != bus_bit_chars.getRightDelimiter()) {
    return std::nullopt;
  }

  const size_t left_delimiter_pos = name.rfind(bus_bit_chars.getLeftDelimiter());
  if (left_delimiter_pos == std::string::npos || left_delimiter_pos + 1 == name.size() - 1) {
    return std::nullopt;
  }

  const std::string_view index_text(name.data() + left_delimiter_pos + 1, name.size() - left_delimiter_pos - 2);
  unsigned index = 0;
  const auto [parsed_end, error] = std::from_chars(index_text.data(), index_text.data() + index_text.size(), index);
  if (error != std::errc{} || parsed_end != index_text.data() + index_text.size()) {
    return std::nullopt;
  }

  return DefBusBitName{std::string(name.substr(0, left_delimiter_pos)), index, left_delimiter_pos, name.size() - 1};
}

std::string escapeDefBusBitChars(const std::string& name, const IdbBusBitChars* bus_bit_chars,
                                 const std::optional<DefBusBitName>& unescaped_bus_bit)
{
  if (bus_bit_chars == nullptr) {
    return name;
  }

  std::string escaped_name;
  escaped_name.reserve(name.size());
  for (size_t index = 0; index < name.size(); ++index) {
    const char character = name[index];
    const bool is_bus_bit_delimiter
        = unescaped_bus_bit && (index == unescaped_bus_bit->left_delimiter_pos || index == unescaped_bus_bit->right_delimiter_pos);
    if ((character == bus_bit_chars->getLeftDelimiter() || character == bus_bit_chars->getRightDelimiter()) && !is_bus_bit_delimiter) {
      escaped_name.push_back('\\');
    }
    escaped_name.push_back(character);
  }
  return escaped_name;
}

/// Render one routing point "( x y [ext] )"; either coordinate may be "*" for the DEF wildcard.
std::string format_routing_point(const std::string& x, const std::string& y, const std::optional<int32_t>& ext)
{
  std::string point = "( " + x + " " + y;
  if (ext.has_value()) {
    point += " " + std::to_string(*ext);
  }
  return point + " )";
}

}  // namespace

/**
 * @brief Constructor for DefWrite class.
 *
 * @param def_service Pointer to IdbDefService object.
 * @param type Type of DefWrite.
 */
DefWrite::DefWrite(IdbDefService* def_service, DefWriteType type)
{
  _def_service = def_service;
  _file_write = nullptr;
  _type = type;
}

DefWrite::~DefWrite()
{
}

/**
 * @brief Initialize the output file.
 *
 * @param file Path to the file.
 * @return true if initialization succeeds, false otherwise.
 */
bool DefWrite::initFile(const char* file)
{
  _output.resize(4 * 1024 * 1024);
  _output_size = 0;
  _output_ok = true;

  // Creating a compressed format handle
  if (std::string_view(file).find(".gz") != std::string_view::npos) {
    _font = SaveFormat::kGzip;
    _file_write_gz = gzopen(file, "w");

    if (_file_write_gz == nullptr) {
      ECCLOG.warn(ecc::Loc::current(), "Open gz file failed...");
      return false;
    }
  } else {
    _font = SaveFormat::kUnzip;
    _file_write = fopen(file, "w+");
    if (_file_write == nullptr) {
      ECCLOG.warn(ecc::Loc::current(), "Open def file failed...");
      return false;
    }
  }

  return true;
}

/**
 * @brief Close the output file.
 *
 * @return true if file closure succeeds, false otherwise.
 */
bool DefWrite::closeFile()
{
  flush_output();
  bool result = false;
  switch (_font) {
    case SaveFormat::kGzip:
      result = gzclose(_file_write_gz) == Z_OK;
      _file_write_gz = nullptr;
      break;

    case SaveFormat::kUnzip:
    default:
      result = fclose(_file_write) == 0;
      _file_write = nullptr;
      break;
  }
  return result && _output_ok;
}

/**
 * @brief Write formatted string data to the output file.
 *
 * @param strdata Formatted string data.
 */
void DefWrite::flush_output()
{
  if (_output_ok && _output_size != 0) {
    if (_font == SaveFormat::kGzip) {
      _output_ok = gzwrite(_file_write_gz, _output.data(), _output_size) == static_cast<int>(_output_size);
    } else {
      _output_ok = fwrite(_output.data(), 1, _output_size, _file_write) == _output_size;
    }
  }
  _output_size = 0;
}

void DefWrite::append(std::string_view text)
{
  while (!text.empty() && _output_ok) {
    const auto count = std::min(text.size(), _output.size() - _output_size);
    std::memcpy(_output.data() + _output_size, text.data(), count);
    _output_size += count;
    text.remove_prefix(count);
    if (_output_size == _output.size()) {
      flush_output();
    }
  }
}

void DefWrite::append(int32_t value)
{
  char digits[16];
  const auto [end, error] = std::to_chars(std::begin(digits), std::end(digits), value);
  append(std::string_view(digits, end - digits));
}

void DefWrite::writestr(const char* strdata, ...)
{
  if (!_output_ok) {
    return;
  }
  const auto available = _output.size() - _output_size;
  va_list args;
  va_start(args, strdata);
  const int length = vsnprintf(_output.data() + _output_size, available, strdata, args);
  va_end(args);
  if (length < 0) {
    _output_ok = false;
  } else if (static_cast<size_t>(length) < available) {
    _output_size += length;
  } else {
    flush_output();
    const size_t size = static_cast<size_t>(length) + 1;
    std::vector<char> oversized;
    char* buffer = _output.data();
    if (size > _output.size()) {
      oversized.resize(size);
      buffer = oversized.data();
    }
    va_start(args, strdata);
    const int written = vsnprintf(buffer, size, strdata, args);
    va_end(args);
    if (written != length) {
      _output_ok = false;
    } else if (oversized.empty()) {
      _output_size = length;
    } else {
      append(std::string_view(oversized.data(), length));
    }
  }
}

std::string DefWrite::format_instance_name(const std::string& name) const
{
  return escapeDefBusBitChars(name, _def_service->get_design()->get_bus_bit_chars(), std::nullopt);
}

std::string DefWrite::format_io_pin_name(const std::string& name) const
{
  auto* design = _def_service->get_design();
  auto* bus_bit_chars = design->get_bus_bit_chars();
  if (bus_bit_chars == nullptr) {
    return name;
  }

  auto bus_bit_name = parseDefBusBitName(name, *bus_bit_chars);
  if (bus_bit_name) {
    auto bus = design->get_bus_list()->findBus(bus_bit_name->base_name);
    if (bus && (*bus).get().get_type() == IdbBus::kBusType::kBusIo && (*bus).get().getPin(bus_bit_name->index) != nullptr) {
      return escapeDefBusBitChars(name, bus_bit_chars, bus_bit_name);
    }
  }

  return escapeDefBusBitChars(name, bus_bit_chars, std::nullopt);
}

std::string DefWrite::format_net_name(const std::string& name) const
{
  auto* design = _def_service->get_design();
  auto* bus_bit_chars = design->get_bus_bit_chars();
  if (bus_bit_chars == nullptr) {
    return name;
  }

  auto bus_bit_name = parseDefBusBitName(name, *bus_bit_chars);
  if (bus_bit_name) {
    auto bus = design->get_bus_list()->findBus(bus_bit_name->base_name);
    if (bus && (*bus).get().get_type() == IdbBus::kBusType::kBusNet && (*bus).get().getNet(bus_bit_name->index) != nullptr) {
      return escapeDefBusBitChars(name, bus_bit_chars, bus_bit_name);
    }
  }

  return escapeDefBusBitChars(name, bus_bit_chars, std::nullopt);
}

/**
 * @brief Write the design to the output file.
 *
 * @param file Path to the file.
 * @return true if writing succeeds, false otherwise.
 */
bool DefWrite::writeDb(const char* file)
{
  if (!initFile(file)) {
    return false;
  }

  bool written = false;
  switch (_type) {
    case DefWriteType::kSynthesis:
      written = writeDbSynthesis();
      break;
    case DefWriteType::kLef:
      written = writeLef();
      break;
    default:
      written = writeChip();
      break;
  }

  return closeFile() && written;
}

/**
 * @brief Write the design to the lef fine.
 *
 * @param file Path to the file.
 * @return true if writing succeeds, false otherwise.
 */
bool DefWrite::writeLef()
{
  write_version();
  write_divider_char();
  write_busbit_char();
  write_lef_macro();

  writestr("\n");
  write_libreary_end();

  return true;
}

/**
 * @brief Write the design to the output file.
 *
 * @param file Path to the file.
 * @return true if writing succeeds, false otherwise.
 */
bool DefWrite::writeChip()
{
  write_version();
  write_divider_char();
  write_busbit_char();
  write_design();
  write_units();
  write_die();
  write_row();
  write_track_grid();
  write_gcell_grid();
  write_via();
  write_non_default_rules();
  write_component();
  write_pin();
  write_blockage();
  write_region();
  write_slot();
  write_group();
  write_fill();
  if (write_special_net() != kDbSuccess) {
    return false;
  }
  write_net();

  write_end();

  return true;
}

/**
 * @brief Writes Synthesis related information to the DEF file.
 * @return True if writing is successful, false otherwise.
 */
bool DefWrite::writeDbSynthesis()
{
  write_version();
  write_design();
  write_units();
  write_non_default_rules();
  write_component();
  write_pin();
  write_net();

  write_end();

  return true;
}

/**
 * @brief Writes END DESIGN marker to the DEF file.
 * @return Status code indicating success or failure.
 */
int32_t DefWrite::write_end()
{
  writestr("END DESIGN\n");
  return kDbSuccess;
}

int32_t DefWrite::write_libreary_end()
{
  writestr("END LIBRARY\n");
  return kDbSuccess;
}

/**
 * @brief Writes the VERSION information to the DEF file.
 * @return Status code indicating success or failure.
 */
int32_t DefWrite::write_version()
{
  IdbDesign* design = _def_service->get_design();
  /// support version 5.8
  string version = design->get_version().empty() ? "5.8" : design->get_version();
  writestr("VERSION %s ;\n", version.c_str());

  ECCLOG.info(ecc::Loc::current(), "Write VERSION success...");
  return kDbSuccess;
}

int32_t DefWrite::write_divider_char()
{
  writestr("DIVIDERCHAR \"/\" ;\n");

  return kDbSuccess;
}

int32_t DefWrite::write_busbit_char()
{
  IdbDesign* design = this->get_service()->get_design();
  IdbBusBitChars* bus_bit_chars = design->get_bus_bit_chars();

  if (bus_bit_chars == nullptr) {
    return kDbFail;
  }

  writestr("BUSBITCHARS \"%c%c\" ;\n", bus_bit_chars->getLeftDelimiter(), bus_bit_chars->getRightDelimiter());

  ECCLOG.info(ecc::Loc::current(), "Write BUSBITCHARS success...");

  return kDbSuccess;
}

/**
 * @brief Writes the DESIGN name to the DEF file.
 * @return Status code indicating success or failure.
 */
int32_t DefWrite::write_design()
{
  IdbDesign* design = _def_service->get_design();
  string design_name = design->get_design_name();
  writestr("DESIGN %s ;\n", design_name.c_str());

  ECCLOG.info(ecc::Loc::current(), "Write DESIGN name success...");
  return kDbSuccess;
}

int32_t DefWrite::write_units()
{
  IdbDesign* design = _def_service->get_design();
  IdbUnits* def_units = design->get_units();
  IdbUnits* lef_units = design->get_layout()->get_units();
  if (def_units == nullptr && lef_units == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write UNITS error...");

    return kDbFail;
  }

  uint32_t def_microns = def_units->get_micron_dbu() > 0 ? def_units->get_micron_dbu() : lef_units->get_micron_dbu();
  if (def_microns <= 0) {
    ECCLOG.warn(ecc::Loc::current(), "Write UNITS error...");

    return kDbFail;
  }
  writestr("UNITS DISTANCE MICRONS %u ;\n", def_microns);
  ECCLOG.info(ecc::Loc::current(), "Write UNITS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_die()
{
  IdbLayout* layout = _def_service->get_layout();
  IdbDie* die = layout->get_die();
  if (die == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write DIE error...");

    return kDbFail;
  }

  writestr("DIEAREA ");

  for (IdbCoordinate<int32_t>* point : die->get_points()) {
    writestr("( %d %d ) ", point->get_x(), point->get_y());
  }

  writestr(";\n");

  ECCLOG.info(ecc::Loc::current(), "Write DIE success...");
  return kDbSuccess;
}

int32_t DefWrite::write_track_grid()
{
  IdbLayout* layout = _def_service->get_layout();
  IdbTrackGridList* track_grid_list = layout->get_track_grid_list();
  if (track_grid_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write Track Grid error...");
    return kDbFail;
  }

  for (IdbTrackGrid* track : track_grid_list->get_track_grid_list()) {
    string direction = IdbEnum::GetInstance()->get_layer_property()->get_track_direction_name(track->get_track()->get_direction());

    writestr("TRACKS %s %d DO %d STEP %d ", direction.c_str(), track->get_track()->get_start(), track->get_track_num(),
             track->get_track()->get_pitch());

    writestr("LAYER ");

    for (IdbLayer* layer : track->get_layer_list()) {
      writestr("%s ", layer->get_name().c_str());
    }

    writestr(";\n \n");
  }

  ECCLOG.info(ecc::Loc::current(), "Write Track Grid success...");
  return kDbSuccess;
}

int32_t DefWrite::write_via()
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbVias* via_list = design->get_via_list();
  if (via_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write VIAS error");
    return kDbFail;
  }

  if (via_list->get_num_via() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No VIAS To Write...");
    return kDbFail;
  }

  writestr("VIAS %ld ;\n", via_list->get_num_via());

  for (IdbVia* via : via_list->get_via_list()) {
    IdbViaMaster* via_master = via->get_instance();

    if (via_master->is_generate()) {
      IdbViaMasterGenerate* master_generate = via_master->get_master_generate();

      writestr(
          "- %s + VIARULE %s + CUTSIZE %d %d + LAYERS %s %s %s + CUTSPACING %d %d + ENCLOSURE %d %d %d %d "
          " + ROWCOL %d %d \n",
          via->get_name().c_str(), master_generate->get_rule_name().c_str(), master_generate->get_cut_size_x(),
          master_generate->get_cut_size_y(), master_generate->get_layer_bottom()->get_name().c_str(),
          master_generate->get_layer_cut()->get_name().c_str(), master_generate->get_layer_top()->get_name().c_str(),
          master_generate->get_cut_spcing_x(), master_generate->get_cut_spcing_y(), master_generate->get_enclosure_bottom_x(),
          master_generate->get_enclosure_bottom_y(), master_generate->get_enclosure_top_x(), master_generate->get_enclosure_top_y(),
          master_generate->get_cut_rows(), master_generate->get_cut_cols());

      const auto origin_x = master_generate->get_original_offset_x();
      const auto origin_y = master_generate->get_original_offset_y();
      if (origin_x != 0 || origin_y != 0) {
        writestr(" + ORIGIN %d %d\n", origin_x, origin_y);
      }
      const auto bottom_x = master_generate->get_offset_bottom_x();
      const auto bottom_y = master_generate->get_offset_bottom_y();
      const auto top_x = master_generate->get_offset_top_x();
      const auto top_y = master_generate->get_offset_top_y();
      if (bottom_x != 0 || bottom_y != 0 || top_x != 0 || top_y != 0) {
        writestr(" + OFFSET %d %d %d %d\n", bottom_x, bottom_y, top_x, top_y);
      }
      if (nullptr != master_generate->get_patttern()) {
        writestr(" + PATTERN %s \n", master_generate->get_patttern()->get_pattern_string().c_str());
      }

      writestr(" ;\n");
    } else {
      writestr("- %s \n", via->get_name().c_str());

      for (IdbViaMasterFixed* master_fixed : via_master->get_master_fixed_list()) {
        if (master_fixed == nullptr || master_fixed->get_layer() == nullptr) {
          continue;
        }

        for (IdbRect* rect : master_fixed->get_rect_list()) {
          if (rect == nullptr) {
            continue;
          }

          writestr("  + RECT %s ( %d %d ) ( %d %d )\n", master_fixed->get_layer()->get_name().c_str(), rect->get_low_x(), rect->get_low_y(),
                   rect->get_high_x(), rect->get_high_y());
        }
      }

      writestr(" ;\n");
    }
  }

  writestr("END VIAS\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write VIAS success...");

  return kDbSuccess;
}

int32_t DefWrite::write_row()
{
  IdbLayout* layout = _def_service->get_layout();
  IdbRows* rows = layout->get_rows();
  if (rows == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write ROWS error...");
    return kDbFail;
  }

  for (IdbRow* row : rows->get_row_list()) {
    IdbSite* site = row->get_site();
    string site_orient = IdbEnum::GetInstance()->get_site_property()->get_orient_name(site->get_orient());
    writestr("ROW %s %s %d %d %s", row->get_name().c_str(), site->get_name().c_str(), row->get_original_coordinate()->get_x(),
             row->get_original_coordinate()->get_y(), site_orient.c_str());
    if (row->get_row_num_x() > 0 && row->get_row_num_y() > 0) {
      writestr(" DO %d BY %d", row->get_row_num_x(), row->get_row_num_y());
      if (row->get_step_x() >= 0 && row->get_step_y() >= 0) {
        writestr(" STEP %d %d", row->get_step_x(), row->get_step_y());
      }
    }
    writestr(" ;\n");
  }

  writestr(" \n");

  ECCLOG.info(ecc::Loc::current(), "Write ROWS success...");
  return kDbSuccess;
}

void DefWrite::write_non_default_rules()
{
  const auto& rules = _def_service->get_design()->get_non_default_rules();
  if (rules.empty()) {
    return;
  }
  writestr("NONDEFAULTRULES %zu ;\n", rules.size());
  for (const auto& [name, rule] : rules) {
    writestr("- %s%s\n", name.c_str(), rule.hard_spacing ? " + HARDSPACING" : "");
    for (const auto& layer : rule.layers) {
      writestr("  + LAYER %s WIDTH %d", layer.layer_name.c_str(), layer.width);
      if (layer.diag_width) {
        writestr(" DIAGWIDTH %d", *layer.diag_width);
      }
      if (layer.spacing) {
        writestr(" SPACING %d", *layer.spacing);
      }
      if (layer.wire_ext) {
        writestr(" WIREEXT %d", *layer.wire_ext);
      }
      writestr("\n");
    }
    for (const auto& via : rule.use_vias) {
      writestr("  + VIA %s\n", via.c_str());
    }
    for (const auto& via_rule : rule.use_via_rules) {
      writestr("  + VIARULE %s\n", via_rule.c_str());
    }
    for (const auto& [layer, cuts] : rule.min_cuts) {
      writestr("  + MINCUTS %s %d\n", layer.c_str(), cuts);
    }
    writestr(" ;\n");
  }
  writestr("END NONDEFAULTRULES\n\n");
}

int32_t DefWrite::write_component()
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbInstanceList* instance_list = design->get_instance_list();
  if (instance_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write COMPONENTS error...");
    return kDbFail;
  }

  if (instance_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No COMPONENT To Write...");
    return kDbFail;
  }

  writestr("COMPONENTS %d ;\n", instance_list->get_num());

  for (IdbInstance* instance : instance_list->get_instance_list()) {
    std::string inst_name = format_instance_name(instance->get_name());
    string type = instance->get_type() != IdbInstanceType::kNone
                      ? "+ SOURCE " + IdbEnum::GetInstance()->get_instance_property()->get_type_str(instance->get_type())
                      : "";
    string status = IdbEnum::GetInstance()->get_instance_property()->get_status_str(instance->get_status());
    string orient = IdbEnum::GetInstance()->get_site_property()->get_orient_name(instance->get_orient());

    if (instance->is_unplaced() && orient.empty()) {
      writestr("    - %s %s %s + UNPLACED\n", inst_name.c_str(), instance->get_cell_master()->get_name().c_str(), type.c_str());
    } else if (instance->has_placed()) {
      writestr("    - %s %s %s + %s ( %d %d ) %s \n", inst_name.c_str(), instance->get_cell_master()->get_name().c_str(), type.c_str(),
               status.c_str(), instance->get_coordinate()->get_x(), instance->get_coordinate()->get_y(), orient.c_str());
    } else {
      writestr("    - %s %s %s \n", inst_name.c_str(), instance->get_cell_master()->get_name().c_str(), type.c_str());
    }

    /// halo
    auto halo = instance->get_halo();
    if (halo != nullptr) {
      std::string str_soft = halo->is_soft() ? " SOFT " : " ";
      writestr("      + HALO%s%d %d %d %d\n", str_soft.c_str(), halo->get_extend_lef(), halo->get_extend_bottom(), halo->get_extend_right(),
               halo->get_extend_top());
    }

    writestr("      ;\n");
  }

  writestr("END COMPONENTS\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write COMPONENTS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_pin()
{
  IdbDesign* design = _def_service->get_design();
  IdbPins* pin_list = design->get_io_pin_list();
  if (pin_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write PINS error...");
    return kDbFail;
  }

  writestr("PINS %d ;\n", pin_list->get_pin_num());

  for (IdbPin* pin : pin_list->get_pin_list()) {
    string direction = IdbEnum::GetInstance()->get_connect_property()->get_direction_name(pin->get_term()->get_direction());
    string use = IdbEnum::GetInstance()->get_connect_property()->get_type_name(pin->get_term()->get_type());
    const bool special_only = (pin->is_special_net_pin() || pin->get_term()->is_special_net()) && !has_regular_pg_connection(pin);
    string is_special = special_only ? "+ SPECIAL " : "";
    const std::string pin_name = format_io_pin_name(pin->get_pin_name());
    const std::string net_name = format_net_name(pin->get_net_name() == "" ? pin->get_net()->get_net_name() : pin->get_net_name());

    writestr(" - %s + NET %s %s+ DIRECTION %s", pin_name.c_str(), net_name.c_str(), is_special.c_str(), direction.c_str());

    if (use.empty()) {
      writestr("  \n");
    } else {
      writestr("  + USE %s\n", use.c_str());
    }

    if (pin->get_term()->is_port_exist() || pin->is_special_net_pin()) {
      for (IdbPort* port : pin->get_term()->get_port_list()) {
        writestr("  + PORT\n");

        string status = IdbEnum::GetInstance()->get_instance_property()->get_status_str(port->get_placement_status());
        string orient = IdbEnum::GetInstance()->get_site_property()->get_orient_name(port->get_orient());
        for (IdbLayerShape* layer_shape : port->get_layer_shape()) {
          writestr("   + LAYER %s ", layer_shape->get_layer()->get_name().c_str());
          for (IdbRect* rect : layer_shape->get_rect_list()) {
            writestr("( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
          }
          writestr("\n");
        }
        if (port->is_placed()) {
          writestr("   + %s ( %d %d ) %s\n", status.c_str(), port->get_coordinate()->get_x(), port->get_coordinate()->get_y(),
                   orient.c_str());
        }
      }
    } else {
      string status = IdbEnum::GetInstance()->get_instance_property()->get_status_str(pin->get_term()->get_placement_status());
      string orient = IdbEnum::GetInstance()->get_site_property()->get_orient_name(pin->get_orient());
      for (IdbPort* port : pin->get_term()->get_port_list()) {
        for (IdbLayerShape* layer_shape : port->get_layer_shape()) {
          writestr(" + LAYER %s ", layer_shape->get_layer()->get_name().c_str());
          for (IdbRect* rect : layer_shape->get_rect_list()) {
            writestr("( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
          }
          writestr("\n");
        }
      }
      if (pin->get_term()->is_placed()) {
        writestr(" + %s ( %d %d ) %s\n", status.c_str(), pin->get_location()->get_x(), pin->get_location()->get_y(), orient.c_str());
      }
    }

    writestr(";\n");
  }

  writestr("END PINS\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write PINS success...");

  return kDbSuccess;
}

int32_t DefWrite::write_blockage()
{
  IdbDesign* design = _def_service->get_design();
  IdbBlockageList* blockage_list = design->get_blockage_list();
  if (blockage_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write VIAS error...");
    return kDbFail;
  }

  if (blockage_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No VIA To Write...");
    return kDbFail;
  }

  writestr("BLOCKAGES %d ;\n", blockage_list->get_num());

  for (IdbBlockage* blockage : blockage_list->get_blockage_list()) {
    if (blockage->get_type() == IdbBlockage::IdbBlockageType::kRoutingBlockage) {
      IdbRoutingBlockage* routing_blockage = dynamic_cast<IdbRoutingBlockage*>(blockage);

      writestr("    - LAYER %s ", routing_blockage->get_layer_name().c_str());

      if (routing_blockage->is_pushdown() == true) {
        writestr("+ PUSHDOWN ");
      }

      if (routing_blockage->is_except_pgnet() == true) {
        writestr("+ EXCEPTPGNET ");
      }

      if (routing_blockage->get_instance() != nullptr) {
        const std::string instance_name = format_instance_name(routing_blockage->get_instance_name());
        writestr("+ COMPONENT %s ", instance_name.c_str());
      }

      for (IdbRect* rect : routing_blockage->get_rect_list()) {
        writestr("RECT ( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    } else if (blockage->get_type() == IdbBlockage::IdbBlockageType::kPlacementBlockage) {
      IdbPlacementBlockage* placement_blockage = dynamic_cast<IdbPlacementBlockage*>(blockage);

      writestr("    - PLACEMENT ");
      if (placement_blockage->is_soft()) {
        writestr("+ SOFT ");
      } else if (placement_blockage->is_partial()) {
        writestr("+ PARTIAL %g ", placement_blockage->get_max_density());
      }

      if (placement_blockage->is_soft()) {
        writestr("+ SOFT ");
      }

      if (placement_blockage->is_pushdown() == true) {
        writestr("+ PUSHDOWN ");
      }

      if (placement_blockage->get_instance() != nullptr) {
        const std::string instance_name = format_instance_name(placement_blockage->get_instance_name());
        writestr("+ COMPONENT %s ", instance_name.c_str());
      }

      for (IdbRect* rect : placement_blockage->get_rect_list()) {
        writestr("RECT ( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }
    }

    writestr(";\n");
  }

  writestr("END BLOCKAGES\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write BLOCKAGE success...");
  return kDbSuccess;
}

static std::string metal_mask_text(int32_t mask)
{
  return mask ? "MASK " + std::to_string(mask) + " " : "";
}

static std::string via_mask_text(IdbVia* via)
{
  const auto mask = via->get_mask();
  if (mask == IdbViaMask{}) {
    return {};
  }
  return "MASK " + std::to_string(mask.top) + std::to_string(mask.cut) + std::to_string(mask.bottom) + " ";
}

int32_t DefWrite::write_specialnet_wire_segment(IdbSpecialWireSegment* segment, string& wire_new_str)
{
  const auto shape = IdbEnum::GetInstance()->get_connect_property()->get_wire_shape_name(segment->get_shape_type());
  const auto& points = segment->get_point_list();
  auto* via = segment->get_via();
  auto* rect = segment->get_delta_rect();
  auto* layer = segment->get_layer();
  const auto orientation = via ? IdbEnum::GetInstance()->get_site_property()->get_orient_name(via->get_orient()) : "";
  const auto shape_text = shape.empty() ? "" : "+ SHAPE " + shape + " ";
  if (!layer && via && points.size() <= 1) {
    auto* origin = via->get_coordinate();
    const auto mask = via_mask_text(via);
    const auto attributes = shape_text + (mask.empty() ? "" : "+ " + mask);
    writestr("%s%s+ VIA %s %s ( %d %d )\n", wire_new_str.c_str(), attributes.c_str(), via->get_name().c_str(), orientation.c_str(),
             origin->get_x(), origin->get_y());
    return kDbSuccess;
  }
  if (!layer || (segment->is_via() && !via)) {
    return kDbFail;
  }
  const auto attributes = shape_text + (segment->get_mask() ? "+ " + metal_mask_text(segment->get_mask()) : "");
  if (segment->is_polygon()) {
    writestr("%s%s+ POLYGON %s", wire_new_str.c_str(), attributes.c_str(), layer->get_name().c_str());
    for (const auto& point : segment->get_polygon()) {
      writestr(" ( %d %d )", point.get_x(), point.get_y());
    }
    writestr("\n");
    return kDbSuccess;
  }
  if (rect && points.empty()) {
    writestr("%s%s+ RECT %s ( %d %d ) ( %d %d )\n", wire_new_str.c_str(), attributes.c_str(), layer->get_name().c_str(), rect->get_low_x(),
             rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
    return kDbSuccess;
  }
  if (points.empty()) {
    return kDbFail;
  }
  const int32_t width = segment->get_route_width() < 0 ? segment->get_effective_width() : segment->get_route_width();
  writestr("%s%s %d %s", wire_new_str.c_str(), layer->get_name().c_str(), width, shape_text.c_str());
  if (segment->get_style() >= 0) {
    writestr("+ STYLE %d ", segment->get_style());
  }
  IdbCoordinate<int32_t>* previous = nullptr;
  size_t edge = 0;
  for (auto* point : points) {
    if (previous) {
      writestr("%s", metal_mask_text(segment->get_mask(edge++)).c_str());
    }
    const auto x = previous && previous->get_x() == point->get_x() ? "*" : std::to_string(point->get_x());
    const auto y = previous && previous->get_y() == point->get_y() ? "*" : std::to_string(point->get_y());
    writestr("%s ", format_routing_point(x, y, segment->get_point_ext(point)).c_str());
    previous = point;
  }
  if (via) {
    writestr("%s%s", via_mask_text(via).c_str(), via->get_name().c_str());
    if (!orientation.empty()) {
      writestr(" %s", orientation.c_str());
    }
    const auto [nx, ny, dx, dy] = segment->get_via_array();
    if (nx > 1 || ny > 1) {
      writestr(" DO %d BY %d STEP %d %d", nx, ny, dx, dy);
    }
  }
  if (rect) {
    // A path RECT is relative to its anchor in DEF and absolute in iDB.
    writestr(" %sRECT ( %d %d %d %d )", metal_mask_text(segment->get_mask(edge)).c_str(), rect->get_low_x() - previous->get_x(),
             rect->get_low_y() - previous->get_y(), rect->get_high_x() - previous->get_x(), rect->get_high_y() - previous->get_y());
  }
  writestr("\n");
  return kDbSuccess;
}

int32_t DefWrite::write_specialnet_wire(IdbSpecialWire* wire)
{
  auto state = IdbEnum::GetInstance()->get_connect_property()->get_wiring_state_name(wire->get_wire_state());
  if (wire->get_wire_state() == IdbWiringStatement::kShield) {
    state += " " + wire->get_shiled_name();
  }
  string prefix = state.empty() ? "  " : "  + " + state + " ";
  for (auto* segment : wire->segments()) {
    if (write_specialnet_wire_segment(segment, prefix) != kDbSuccess) {
      return kDbFail;
    }
    prefix = "    NEW ";
  }
  return kDbSuccess;
}

namespace {
bool writeRegularSection(IdbNet* net)
{
  if (net->has_regular_def_section() || (!net->has_special_def_section() && !net->has_special_wires())) {
    return true;
  }
  const auto& wires = net->wires();
  return std::any_of(wires.begin(), wires.end(), [](auto* wire) { return wire->get_num() != 0; });
}

bool writeSpecialSection(IdbNet* net)
{
  return net->has_special_wires() || !writeRegularSection(net) || !net->get_special_pin_patterns().empty();
}
}  // namespace

void DefWrite::write_net_connections(IdbNet* net)
{
  for (auto* pin : net->io_pins()) {
    writestr(" ( PIN %s )", format_io_pin_name(pin->get_pin_name()).c_str());
  }
  for (auto* pin : net->get_instance_pin_list()->get_pin_list()) {
    if ((pin->get_term()->is_power() || pin->get_term()->is_ground()) && has_regular_pg_connection(pin)) {
      continue;
    }
    writestr(" ( %s %s )", format_instance_name(pin->get_instance()->get_name()).c_str(), pin->get_pin_name().c_str());
  }
}

void DefWrite::write_net_attributes(IdbNet* net, bool use_only)
{
  const auto use = IdbEnum::GetInstance()->get_connect_property()->get_type_name(net->get_declared_connect_type());
  if (!use.empty()) {
    writestr("  + USE %s \n", use.c_str());
  }
  if (use_only) {
    return;
  }
  if (net->get_source_type() != IdbInstanceType::kNone) {
    const auto source = IdbEnum::GetInstance()->get_instance_property()->get_type_str(net->get_source_type());
    writestr("  + SOURCE %s\n", source.c_str());
  }
  if (net->get_weight() != 0) {
    writestr("  + WEIGHT %d\n", net->get_weight());
  }
  if (!net->get_original_net_name().empty()) {
    writestr("  + ORIGINAL %s\n", net->get_original_net_name().c_str());
  }
}

int32_t DefWrite::write_special_net()
{
  IdbSpecialNetList* special_net_list = _def_service->get_design()->get_special_net_list();
  const auto& nets = _def_service->get_design()->get_net_list()->get_net_list();
  const size_t count = special_net_list->get_num() + std::count_if(nets.begin(), nets.end(), writeSpecialSection);
  if (count == 0) {
    ECCLOG.info(ecc::Loc::current(), "No SPECIALNETS...");
    return kDbSuccess;
  }

  writestr("SPECIALNETS %zu ;\n", count);

  for (IdbSpecialNet* special_net : special_net_list->get_net_list()) {
    const std::string net_name = format_net_name(special_net->get_net_name());
    writestr("- %s ", net_name.c_str());

    for (const string& pin_string : special_net->get_pin_string_list()) {
      writestr("( * %s ) ", pin_string.c_str());
    }
    for (IdbPin* pin_io : special_net->get_io_pin_list()->get_pin_list()) {
      if (has_regular_pg_connection(pin_io)) {
        continue;
      }
      const std::string pin_name = format_io_pin_name(pin_io->get_pin_name());
      writestr("( PIN %s ) ", pin_name.c_str());
    }
    for (IdbPin* pin_instance : special_net->get_instance_pin_list()->get_pin_list()) {
      if (!special_net->matches_wildcard_instance_pin(pin_instance->get_term_name())) {
        const std::string instance_name = format_instance_name(pin_instance->get_instance()->get_name());
        writestr("( %s %s ) ", instance_name.c_str(), pin_instance->get_pin_name().c_str());
      }
    }

    writestr("\n");

    string connect_str = IdbEnum::GetInstance()->get_connect_property()->get_type_name(special_net->get_connect_type());
    writestr("  + USE %s \n", connect_str.c_str());

    for (IdbSpecialWire* wire : special_net->get_wire_list()->get_wire_list()) {
      if (write_specialnet_wire(wire) != kDbSuccess) {
        ECCLOG.warn(ecc::Loc::current(), "Invalid SPECIALNETS geometry on net ", special_net->get_net_name());
        return kDbFail;
      }
    }

    writestr(" ;\n");
  }

  for (auto* net : nets) {
    if (!writeSpecialSection(net)) {
      continue;
    }
    writestr("- %s", format_net_name(net->get_net_name()).c_str());
    for (const auto& pattern : net->get_special_pin_patterns()) {
      writestr(" ( * %s )", pattern.c_str());
    }
    const bool mixed = writeRegularSection(net);
    if (!mixed) {
      write_net_connections(net);
    }
    writestr("\n");
    // A PG use inherited from NETS belongs there. Repeating it here would
    // move this IdbNet's special wires to a separate IdbSpecialNet on import.
    if (!mixed || !net->is_pdn()) {
      write_net_attributes(net, mixed);
    }
    for (auto* wire : net->special_wires()) {
      if (write_specialnet_wire(wire) != kDbSuccess) {
        ECCLOG.warn(ecc::Loc::current(), "Invalid SPECIALNETS geometry on net ", net->get_net_name());
        return kDbFail;
      }
    }
    writestr(" ;\n");
  }

  writestr("END SPECIALNETS\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write SPECIALNETS success...");

  return kDbSuccess;
}

int32_t DefWrite::write_net()
{
  IdbDesign* design = _def_service->get_design();  // Def
  IdbNetList* net_list = design->get_net_list();
  if (net_list == nullptr) {
    ECCLOG.info(ecc::Loc::current(), "No NET To Write...");
    return kDbFail;
  }

  const auto& nets = net_list->get_net_list();
  const auto include = [&](IdbNet* net) { return _type == DefWriteType::kSynthesis || writeRegularSection(net); };
  const size_t count = std::count_if(nets.begin(), nets.end(), include);
  if (count == 0) {
    return kDbSuccess;
  }

  writestr("NETS %zu ;\n", count);
  for (auto* net : nets) {
    if (!include(net)) {
      continue;
    }
    writestr("- %s", format_net_name(net->get_net_name()).c_str());
    write_net_connections(net);
    writestr("\n");
    write_net_attributes(net);
    if (!net->get_non_default_rule_name().empty()) {
      writestr("  + NONDEFAULTRULE %s\n", net->get_non_default_rule_name().c_str());
    }

    if (!net->wires().empty()) {
      for (IdbRegularWire* wire : net->wires()) {
        write_net_wire(wire);
      }
    }

    writestr(" ;\n");
  }

  writestr("END NETS\n \n");

  ECCLOG.info(ecc::Loc::current(), "Write NETS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_net_wire(IdbRegularWire* wire)
{
  string wire_state = IdbEnum::GetInstance()->get_connect_property()->get_wiring_state_name(wire->get_wire_statement());

  if (wire->get_wire_statement() == IdbWiringStatement::kShield) {
    wire_state = "  + " + wire_state + " " + wire->get_shiled_name() + " ";

  } else {
    wire_state = "  + " + wire_state + " ";
  }

  int index = 0;
  for (IdbRegularWireSegment* segment : wire->get_segment_list()) {
    string str_head = index == 0 ? wire_state : "    NEW ";
    write_net_wire_segment(segment, str_head);
    index++;
  }

  return kDbSuccess;
}

int32_t DefWrite::write_net_wire_segment(IdbRegularWireSegment* segment, string& wire_new_str)
{
  if (segment->is_rect()) {
    return write_net_wire_segment_rect(segment, wire_new_str);
  }
  return write_net_wire_segment_points(segment, wire_new_str);
}

static std::string regular_path_header(IdbRegularWireSegment* segment)
{
  const auto& name = segment->get_layer()->get_name();
  if (segment->is_taper()) {
    return name + " TAPER";
  }
  if (!segment->get_taper_rule_name().empty()) {
    return name + " TAPERRULE " + segment->get_taper_rule_name();
  }
  return name;
}

int32_t DefWrite::write_net_wire_segment_points(IdbRegularWireSegment* segment, string& wire_new_str)
{
  if (!segment->get_point_start() || !segment->get_layer() || (segment->is_via() && segment->get_via_list().empty())) {
    return kDbFail;
  }
  writestr("%s %s", wire_new_str.c_str(), regular_path_header(segment).c_str());
  IdbCoordinate<int32_t>* previous = nullptr;
  for (auto* point : segment->get_point_list()) {
    const auto x = previous && previous->get_x() == point->get_x() ? "*" : std::to_string(point->get_x());
    const auto y = previous && previous->get_y() == point->get_y() ? "*" : std::to_string(point->get_y());
    const auto text = format_routing_point(x, y, segment->get_point_ext(point));
    const auto mask = previous ? metal_mask_text(segment->get_mask()) : "";
    writestr(" %s%s%s", mask.c_str(), segment->is_virtual(point) ? "VIRTUAL " : "", text.c_str());
    previous = point;
  }
  for (auto* via : segment->get_via_list()) {
    const auto orientation = IdbEnum::GetInstance()->get_site_property()->get_orient_name(via->get_orient());
    writestr(" %s%s", via_mask_text(via).c_str(), via->get_name().c_str());
    if (!orientation.empty() && orientation != "N") {
      writestr(" %s", orientation.c_str());
    }
  }
  writestr("\n");
  return kDbSuccess;
}

int32_t DefWrite::write_net_wire_segment_rect(IdbRegularWireSegment* segment, string& wire_new_str)
{
  if (segment->get_point_list().size() <= 0 || segment->get_layer() == nullptr || segment->get_delta_rect() == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Error net wire segment rect...");
    return kDbFail;
  }

  writestr("%s %s ( %d %d ) %sRECT ( %d %d %d %d ) \n", wire_new_str.c_str(), regular_path_header(segment).c_str(),
           segment->get_point_start()->get_x(), segment->get_point_start()->get_y(), metal_mask_text(segment->get_mask()).c_str(),
           segment->get_delta_rect()->get_low_x(), segment->get_delta_rect()->get_low_y(), segment->get_delta_rect()->get_high_x(),
           segment->get_delta_rect()->get_high_y());

  return kDbSuccess;
}

/**
 * @brief Write IO pins, create each IO Term in IdbPin
 *
 */

int32_t DefWrite::write_gcell_grid()
{
  IdbLayout* layout = _def_service->get_layout();  // Lef
  IdbGCellGridList* gcell_grid_list = layout->get_gcell_grid_list();
  if (gcell_grid_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write GCELLGRID error...");
    return kDbFail;
  }

  if (gcell_grid_list->get_gcell_grid_num() <= 0) {
    ECCLOG.info(ecc::Loc::current(), "No GCELLGRID...");
    return kDbFail;
  }

  //   writestr( "GCELLGRID\n");

  for (IdbGCellGrid* gcell_grid : gcell_grid_list->get_gcell_grid_list()) {
    string direction_str = gcell_grid->get_direction() == IdbTrackDirection::kDirectionX ? "X" : "Y";

    writestr("GCELLGRID %s %d DO %d STEP %d ;\n", direction_str.c_str(), gcell_grid->get_start(), gcell_grid->get_num(),
             gcell_grid->get_space());
  }

  ECCLOG.info(ecc::Loc::current(), "Write GCELLGRID success...");
  return kDbSuccess;
}

int32_t DefWrite::write_region()
{
  IdbDesign* design = _def_service->get_design();  // def
  IdbRegionList* region_list = design->get_region_list();
  if (region_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write REGIONS error...");
    return kDbFail;
  }
  if (region_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No REGION To Write...");
    return kDbFail;
  }

  writestr("REGIONS %d ;\n", region_list->get_num());

  for (IdbRegion* region : region_list->get_region_list()) {
    const std::string region_name = format_instance_name(region->get_name());
    writestr("    - %s ", region_name.c_str());

    for (IdbRect* rect : region->get_boundary()) {
      writestr("( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
    }

    string type = IdbEnum::GetInstance()->get_region_property()->get_name(region->get_type());
    writestr("+ TYPE %s ", type.c_str());

    writestr(";\n");
  }

  writestr("END REGIONS\n\n");
  ECCLOG.info(ecc::Loc::current(), "Write REGIONS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_slot()
{
  IdbDesign* design = _def_service->get_design();  // def
  IdbSlotList* slot_list = design->get_slot_list();
  if (slot_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write SLOTS error...");
    return kDbFail;
  }

  if (slot_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No SLOT To Write...");
    return kDbFail;
  }

  writestr("SLOTS %d ;\n", slot_list->get_num());

  for (IdbSlot* slot : slot_list->get_slot_list()) {
    writestr("    - LAYER %s ", slot->get_layer_name().c_str());

    for (IdbRect* rect : slot->get_rect_list()) {
      writestr("RECT ( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
    }

    writestr(";\n");
  }

  writestr("END SLOTS\n");

  ECCLOG.info(ecc::Loc::current(), "Write SLOTS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_group()
{
  IdbDesign* design = _def_service->get_design();  // def
  IdbGroupList* group_list = design->get_group_list();
  if (group_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write GROUPS error...");
    return kDbFail;
  }

  if (group_list->get_num() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No GROUP To Write...");
    return kDbFail;
  }

  writestr("GROUPS %d ;\n", group_list->get_num());

  for (IdbGroup* group : group_list->get_group_list()) {
    const std::string group_name = format_instance_name(group->get_group_name());
    writestr("    - %s ", group_name.c_str());

    for (IdbInstance* instance : group->get_instance_list()->get_instance_list()) {
      const std::string instance_name = format_instance_name(instance->get_name());
      writestr("%s ", instance_name.c_str());
    }

    if (group->get_region() != nullptr) {
      const std::string region_name = format_instance_name(group->get_region()->get_name());
      writestr("+ REGION %s ", region_name.c_str());
    }

    writestr(";\n");
  }

  writestr("END GROUPS\n");

  ECCLOG.info(ecc::Loc::current(), "Write GROUPS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_fill()
{
  IdbDesign* design = _def_service->get_design();  // def
  IdbFillList* fill_list = design->get_fill_list();
  if (fill_list == nullptr) {
    ECCLOG.warn(ecc::Loc::current(), "Write FILLS error...");
    return kDbFail;
  }

  if (fill_list->get_num_fill() == 0) {
    ECCLOG.info(ecc::Loc::current(), "No FILL To Write...");
    return kDbFail;
  }

  writestr("FILLS %d ;\n", fill_list->get_num_fill());

  for (IdbFill* fill : fill_list->get_fill_list()) {
    if (fill->get_type() == IdbFill::IdbFillType::kLayer) {
      writestr("    - LAYER %s ", fill->get_layer()->get_layer()->get_name().c_str());

      for (IdbRect* rect : fill->get_layer()->get_rect_list()) {
        writestr("RECT ( %d %d ) ( %d %d ) ", rect->get_low_x(), rect->get_low_y(), rect->get_high_x(), rect->get_high_y());
      }

      writestr(";\n");
      continue;
    }

    if (fill->get_type() == IdbFill::IdbFillType::kVia) {
      writestr("    - VIA %s ", fill->get_via()->get_via()->get_name().c_str());

      for (IdbCoordinate<int32_t>* point : fill->get_via()->get_coordinate_list()) {
        writestr("( %d %d ) ", point->get_x(), point->get_y());
      }

      writestr(";\n");
    }
  }

  writestr("END FILLS\n");

  ECCLOG.info(ecc::Loc::current(), "Write FILLS success...");
  return kDbSuccess;
}

int32_t DefWrite::write_lef_macro()
{
  auto* design = _def_service->get_design();
  auto* layout = _def_service->get_layout();

  writestr("\n");
  writestr("MACRO %s\n", design->get_design_name().c_str());
  writestr("%sCLASS BLOCK ;\n", _spacer);
  writestr("%sFOREIGN %s ;\n", _spacer, design->get_design_name().c_str());
  writestr("%sORIGIN 0.0 0.0 ;\n", _spacer);
  writestr("%sSIZE %.3f BY %.3f ;\n", _spacer, design->transToUDB(layout->get_die()->get_width()),
           design->transToUDB(layout->get_die()->get_height()));
  writestr("%sSYMMETRY X Y ;\n", _spacer);

  write_lef_macro_pins();
  write_lef_macro_obs();

  writestr("\n");
  writestr("END %s\n", design->get_design_name().c_str());

  ECCLOG.info(ecc::Loc::current(), "Write Macro success...");
  return kDbSuccess;
}

int32_t DefWrite::write_lef_macro_pins()
{
  auto* design = _def_service->get_design();
  auto* layout = _def_service->get_layout();
  auto* layers = layout->get_layers();
  auto* pdn_list = design->get_special_net_list();
  auto* die = layout->get_die();

  /// write io ports
  auto* io_pins = design->get_io_pin_list();
  for (auto idb_pin : io_pins->get_pin_list()) {
    writestr("%sPIN %s\n", _spacer, idb_pin->get_pin_name().c_str());
    /// definition
    {
      auto* io_term = idb_pin->get_term();

      auto* enum_property = IdbEnum::GetInstance()->get_connect_property();
      /// DIRECTION
      string direction = enum_property->get_direction_name(io_term->get_direction());
      writestr("%s%sDIRECTION %s ;\n", _spacer, _spacer, direction.c_str());
      /// USE
      string use = enum_property->get_type_name(io_term->get_type());
      writestr("%s%sUSE %s ;\n", _spacer, _spacer, use.c_str());
    }

    /// PORT
    if (!idb_pin->get_port_box_list().empty()) {
      writestr("%s%sPORT\n", _spacer, _spacer);

      for (auto* layer_shape : idb_pin->get_port_box_list()) {
        writestr("%s%s%sLAYER %s ;\n", _spacer, _spacer, _spacer, layer_shape->get_layer()->get_name().c_str());
        for (auto* rect : layer_shape->get_rect_list()) {
          if (rect->get_low_x() < die->get_bounding_box()->get_low_x() || rect->get_low_y() < die->get_bounding_box()->get_low_y()
              || rect->get_high_x() > die->get_bounding_box()->get_high_x() || rect->get_high_y() > die->get_bounding_box()->get_high_y()) {
            ECCLOG.warn(ecc::Loc::current(), "error boundry");
          }

          writestr("%s%s%s%sRECT %.3f %.3f %.3f %.3f ;\n", _spacer, _spacer, _spacer, _spacer, design->transToUDB(rect->get_low_x()),
                   design->transToUDB(rect->get_low_y()), design->transToUDB(rect->get_high_x()), design->transToUDB(rect->get_high_y()));
        }
      }

      writestr("%s%sEND\n", _spacer, _spacer);
    }

    writestr("%sEND %s\n", _spacer, idb_pin->get_pin_name().c_str());
  }

  /// write top pdn
  auto get_top_pdn_rect = [&](IdbLayer* layer, bool is_power) -> std::vector<IdbRect> {
    std::vector<IdbRect> pdn_rects;

    for (auto* net : pdn_list->get_net_list()) {
      if ((net->is_vdd() && !is_power) || (net->is_vss() && is_power)) {
        continue;
      }

      for (auto* wire : net->get_wire_list()->get_wire_list()) {
        for (auto* segment : wire->segments()) {
          if ((segment->is_via() && segment->get_point_num() < 2) || segment->get_layer() != layer) {
            continue;
          }

          /// build segment rect
          int32_t routing_width = segment->get_route_width() == 0 ? ((IdbLayerRouting*) layer)->get_width() : segment->get_route_width();

          auto* point_1 = segment->get_point_start();
          auto* point_2 = segment->get_point_second();

          int32_t ll_x = 0;
          int32_t ll_y = 0;
          int32_t ur_x = 0;
          int32_t ur_y = 0;

          if (point_1->get_y() == point_2->get_y()) {
            // horizontal
            ll_x = std::min(point_1->get_x(), point_2->get_x());
            ll_y = std::min(point_1->get_y(), point_2->get_y()) - routing_width / 2;
            ur_x = std::max(point_1->get_x(), point_2->get_x());
            ur_y = ll_y + routing_width;
          } else if (point_1->get_x() == point_2->get_x()) {
            // vertical
            ll_x = std::min(point_1->get_x(), point_2->get_x()) - routing_width / 2;
            ll_y = std::min(point_1->get_y(), point_2->get_y());
            ur_x = ll_x + routing_width;
            ur_y = std::max(point_1->get_y(), point_2->get_y());
          }

          pdn_rects.emplace_back(IdbRect(ll_x, ll_y, ur_x, ur_y));
        }
      }
    }

    return pdn_rects;
  };

  auto layer_pair = get_pdn_layer_order_range();
  IdbLayer* top_layer = layers->find_layer_by_order(layer_pair.second);
  auto top_vdd = get_top_pdn_rect(top_layer, true);
  auto top_vss = get_top_pdn_rect(top_layer, false);

  auto write_pdn_as_port = [&](bool is_power) {
    auto& top_rects = is_power ? top_vdd : top_vss;
    if (top_rects.size() <= 0) {
      return;
    }

    std::string pin_name = is_power ? "vdd_stripe_generate" : "vss_stripe_generate";
    writestr("%sPIN %s\n", _spacer, pin_name.c_str());
    /// definition
    {
      /// DIRECTION
      string direction = "INOUT";
      writestr("%s%sDIRECTION %s ;\n", _spacer, _spacer, direction.c_str());
      /// USE
      string use = is_power ? "POWER" : "GROUND";
      writestr("%s%sUSE %s ;\n", _spacer, _spacer, use.c_str());
    }

    /// PORT
    {
      writestr("%s%sPORT\n", _spacer, _spacer);

      for (auto& rect : top_rects) {
        writestr("%s%s%sLAYER %s ;\n", _spacer, _spacer, _spacer, top_layer->get_name().c_str());
        writestr("%s%s%s%sRECT %.3f %.3f %.3f %.3f ;\n", _spacer, _spacer, _spacer, _spacer, design->transToUDB(rect.get_low_x()),
                 design->transToUDB(rect.get_low_y()), design->transToUDB(rect.get_high_x()), design->transToUDB(rect.get_high_y()));
      }

      writestr("%s%sEND\n", _spacer, _spacer);
    }

    writestr("%sEND %s\n", _spacer, pin_name.c_str());
  };

  write_pdn_as_port(true);
  write_pdn_as_port(false);

  return kDbSuccess;
}
std::pair<int, int> DefWrite::get_pdn_layer_order_range()
{
  auto* design = _def_service->get_design();
  auto* layout = _def_service->get_layout();
  auto* pdn_list = design->get_special_net_list();

  int min_layer = layout->get_layers()->get_layers_num() - 1;
  int max_layer = 0;

  for (auto* net : pdn_list->get_net_list()) {
    for (auto* wire : net->get_wire_list()->get_wire_list()) {
      for (auto* segment : wire->segments()) {
        if (segment->is_via() && segment->get_point_num() < 2) {
          continue;
        }
        auto order = segment->get_layer()->get_order();
        min_layer = std::min(min_layer, (int) order);
        max_layer = std::max(max_layer, (int) order);
      }
    }
  }
  return std::make_pair(min_layer, max_layer);
}

int32_t DefWrite::write_lef_macro_obs()
{
  auto* design = _def_service->get_design();
  auto* layout = _def_service->get_layout();
  auto* die = layout->get_die();
  auto* layers = layout->get_layers();
  auto* io_pins = design->get_io_pin_list();
  auto* pdn_list = design->get_special_net_list();

  auto get_obs_rect = [&](IdbLayer* layer, bool is_top) -> std::vector<IdbRect> {
    std::vector<IdbRect> obs_list;

    ecc_solver::GtlPolygon90Set polyset_die;

    auto* die_bbox = die->get_bounding_box();
    ecc_solver::GtlRect die_rect(die_bbox->get_low_x(), die_bbox->get_low_y(), die_bbox->get_high_x(), die_bbox->get_high_y());
    polyset_die += die_rect;

    ecc_solver::GtlPolygon90Set polyset_data;
    if (is_top) {
      /// exclude pdn data for top layer of pdn
      for (auto* net : pdn_list->get_net_list()) {
        for (auto* wire : net->get_wire_list()->get_wire_list()) {
          for (auto* segment : wire->segments()) {
            if ((segment->is_via() && segment->get_point_num() < 2) || segment->get_layer() != layer) {
              continue;
            }

            /// build segment rect
            int32_t routing_width = segment->get_route_width() == 0 ? ((IdbLayerRouting*) layer)->get_width() : segment->get_route_width();

            auto* point_1 = segment->get_point_start();
            auto* point_2 = segment->get_point_second();

            int32_t ll_x = 0;
            int32_t ll_y = 0;
            int32_t ur_x = 0;
            int32_t ur_y = 0;

            if (point_1->get_y() == point_2->get_y()) {
              // horizontal
              ll_x = std::min(point_1->get_x(), point_2->get_x());
              ll_y = std::min(point_1->get_y(), point_2->get_y()) - routing_width / 2;
              ur_x = std::max(point_1->get_x(), point_2->get_x());
              ur_y = ll_y + routing_width;
            } else if (point_1->get_x() == point_2->get_x()) {
              // vertical
              ll_x = std::min(point_1->get_x(), point_2->get_x()) - routing_width / 2;
              ll_y = std::min(point_1->get_y(), point_2->get_y());
              ur_x = ll_x + routing_width;
              ur_y = std::max(point_1->get_y(), point_2->get_y());
            }

            /// enlarge spacing required for drc
            int32_t required_size_h = ((IdbLayerRouting*) layer)->get_spacing(ur_x - ll_x, ur_y - ll_y);
            int32_t required_size_v = ((IdbLayerRouting*) layer)->get_spacing(ur_y - ll_y, ur_x - ll_x);

            ecc_solver::GtlRect bloat_rect(ll_x, ll_y, ur_x, ur_y);

            gtl::bloat(bloat_rect, gtl::HORIZONTAL, required_size_h);
            gtl::bloat(bloat_rect, gtl::VERTICAL, required_size_v);

            polyset_data += bloat_rect;
          }
        }
      }
    }

    /// exclude io port data
    for (auto* pin : io_pins->get_pin_list()) {
      for (auto* layer_shape : pin->get_port_box_list()) {
        if (layer_shape->get_layer() != layer) {
          continue;
        }

        for (auto* port_rect : layer_shape->get_rect_list()) {
          // get require spacing
          int32_t required_size_h = ((IdbLayerRouting*) layer)->get_spacing(port_rect->get_width(), port_rect->get_height());
          int32_t required_size_v = ((IdbLayerRouting*) layer)->get_spacing(port_rect->get_height(), port_rect->get_width());

          ecc_solver::GtlRect bloat_rect(port_rect->get_low_x(), port_rect->get_low_y(), port_rect->get_high_x(), port_rect->get_high_y());

          gtl::bloat(bloat_rect, gtl::HORIZONTAL, required_size_h);
          gtl::bloat(bloat_rect, gtl::VERTICAL, required_size_v);

          polyset_data += bloat_rect;
        }
      }
    }

    polyset_die.clean();
    polyset_data.clean();

    auto polyset_obs = polyset_die - polyset_data;

    auto direction = ((IdbLayerRouting*) layer)->is_horizontal() ? gtl::HORIZONTAL : gtl::VERTICAL;
    std::vector<ecc_solver::GtlRect> obs_rects;
    gtl::get_rectangles(obs_rects, polyset_obs, direction);
    obs_list.reserve(obs_rects.size());
    for (auto obs_rect : obs_rects) {
      obs_list.emplace_back(IdbRect(gtl::xl(obs_rect), gtl::yl(obs_rect), gtl::xh(obs_rect), gtl::yh(obs_rect)));
    }

    return obs_list;
  };

  /// write obs
  writestr("%sOBS\n", _spacer);

  auto layer_pair = get_pdn_layer_order_range();
  for (auto layer_order = layer_pair.first; layer_order <= layer_pair.second; layer_order += 2) {
    IdbLayer* layer = layers->find_layer_by_order(layer_order);
    auto is_top = layer_order == layer_pair.second ? true : false;
    auto obs_rects = get_obs_rect(layer, is_top);

    for (auto& obs_rect : obs_rects) {
      writestr("%s%sLAYER %s ;\n", _spacer, _spacer, layer->get_name().c_str());
      writestr("%s%sRECT %.3f %.3f %.3f %.3f ;\n", _spacer, _spacer, design->transToUDB(obs_rect.get_low_x()),
               design->transToUDB(obs_rect.get_low_y()), design->transToUDB(obs_rect.get_high_x()),
               design->transToUDB(obs_rect.get_high_y()));
    }
  }

  writestr("%sEND\n", _spacer);

  return kDbSuccess;
}

}  // namespace idb

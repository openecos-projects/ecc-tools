// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of
// Sciences Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan
// PSL v2. You may obtain a copy of Mulan PSL v2 at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
// KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
// NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
//
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
/**
 * @file Lib.h
 * @author simin tao (taosm@pcl.ac.cn)
 * @brief This is the interface of liberty module.
 * @version 0.1
 * @date 2020-11-28
 */
#pragma once
#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Config.hh"
#include "LibParserCpp.hh"
#include "LibParserStateTable.hh"
#include "LibSupply.hh"
#include "Type.hh"
#include "utility/logger/Logger.hpp"
namespace idb {
class LibType;
class LibCell;
class LibLibrary;
class LibAttrValue;
class LibAxis;
enum class LibValueScale
{
  kInternal = 0,
  kLibrary = 1
};
class LibLutTableTemplate;
class LibVectorTable;
/**
 * @brief The base object of the library.
 *
 */
class LibObject
{
 public:
  LibObject() = default;
  virtual ~LibObject() = default;
  virtual void addAxis(std::unique_ptr<LibAxis>&& axis) { ECCLOG.error(ecc::Loc::current(), "not support"); }
  virtual void set_template_variable1(const char*) { ECCLOG.error(ecc::Loc::current(), "not support"); }
  virtual void set_template_variable2(const char*) { ECCLOG.error(ecc::Loc::current(), "not support"); }
  virtual void set_template_variable3(const char*) { ECCLOG.error(ecc::Loc::current(), "not support"); }
  virtual void set_template_variable4(const char*) { ECCLOG.error(ecc::Loc::current(), "not support"); }
  virtual unsigned isLibertyPortBus() { return 0; }
  void set_file_name(const char* file_name) { _file_name = file_name; }
  const char* get_file_name() { return _file_name.c_str(); }
  void set_line_no(unsigned line_no) { _line_no = line_no; }
  [[nodiscard]] unsigned get_line_no() const { return _line_no; }

 private:
  std::string _file_name;
  unsigned _line_no = 0;
  FORBIDDEN_COPY(LibObject);
};
/**
 * @brief The liberty axis, which the lut table consist of.
 *
 */
class LibAxis : public LibObject
{
 public:
  explicit LibAxis(const char* axis_name);
  ~LibAxis() override = default;
  LibAxis(LibAxis&& other) noexcept;
  LibAxis& operator=(LibAxis&& rhs) noexcept;
  const char* get_axis_name() { return _axis_name.c_str(); }
  void set_axis_values(std::vector<double>&& table_values) { _axis_values = std::move(table_values); }
  void set_value_scale(LibValueScale value_scale) { _value_scale = value_scale; }
  LibValueScale get_value_scale() const { return _value_scale; }
  auto& get_axis_values() { return _axis_values; }
  std::size_t get_axis_size() { return _axis_values.size(); }
  double operator[](std::size_t index);

 private:
  std::string _axis_name;  //!< The axis name.

  std::vector<double> _axis_values;  //!< The axis sample values.
  LibValueScale _value_scale = LibValueScale::kInternal;

  FORBIDDEN_COPY(LibAxis);
};

/**
 * @brief The liberty NLDM table.
 *
 */
class LibTable : public LibObject
{
 public:
  enum class TableType : int
  {
    kCellRise = 0,
    kCellFall = 1,
    kRiseTransition = 2,
    kFallTransition = 3,
    kRiseConstrain = 4,
    kFallConstrain = 5,
    kRiseCurrent = 6,
    kFallCurrent = 7,
    // power
    kRisePower = 8,
    kFallPower = 9,
    // sigma
    kCellRiseSigma = 10,
    kCellFallSigma = 12,
    kRiseTransitionSigma = 14,
    kFallTransitionSigma = 16,
    kRetainingRise = 18,
    kRetainingFall = 19,
    kRetainRiseSlew = 20,
    kRetainFallSlew = 21
  };

  enum class CornerType : int
  {
    kDefault = 0,
    kEarly = 1,
    kLate = 2
  };

  static const std::map<std::string, TableType> _str2TableType;
  static const unsigned _time_index = 2;

  LibTable(TableType table_type, LibLutTableTemplate* table_template);

  ~LibTable() override = default;

  LibTable(LibTable&& other) noexcept;
  LibTable& operator=(LibTable&& rhs) noexcept;

  void addAxis(std::unique_ptr<LibAxis>&& axis) override { _axes.push_back(std::move(axis)); }

  LibAxis& getAxis(unsigned int index);

  std::vector<std::unique_ptr<LibAxis>>& get_axes();
  auto getAxesSize() { return _axes.size(); }

  void addTableValue(double table_value) { _table_values.push_back(table_value); }
  void set_table_values(std::vector<double>&& table_values) { _table_values = std::move(table_values); }
  void set_value_scale(LibValueScale value_scale) { _value_scale = value_scale; }
  LibValueScale get_value_scale() const { return _value_scale; }
  auto& get_table_values() { return _table_values; }

  void set_corner_type(CornerType corner_type) { _corner_type = corner_type; }
  CornerType get_corner_type() { return _corner_type; }

  TableType get_table_type() { return _table_type; }

  void set_table_template(LibLutTableTemplate* table_template) { _table_template = table_template; }
  LibLutTableTemplate* get_table_template() { return _table_template; }

  double findValue(double slew, double constrain_slew_or_load);

  double driveResistance();

 private:
  // Liberty LUT templates and tables use zero through three axes in the
  // supported models. Keep arbitrary-axis compatibility through the vector's
  // heap spill path without reserving 64 pointers in every object.
  std::vector<std::unique_ptr<LibAxis>> _axes;  //!< May be zero, one, two, three axes.
  std::vector<double> _table_values;            //!< The axis values.
  TableType _table_type;                        //!< The table type.

  CornerType _corner_type = CornerType::kDefault;
  LibLutTableTemplate* _table_template;  //!< The lut template.
  LibValueScale _value_scale = LibValueScale::kInternal;

  FORBIDDEN_COPY(LibTable);
};

/**
 * @brief The CCS model simulation information.
 *
 */
struct LibCurrentSimuInfo
{
  double _start_time;
  double _end_time;
  int _num_sim_point;
};

/**
 * @brief The current vector table, such as:
 *
 * vector(Output_current) {
 *         reference_time : 3.115910;
 *         index_1 ("0.00472397");
 *         index_2 ("0.365616");
 *         index_3("3.154048,3.154681,3.157112,3.159775,3.163000,3.165700,3.167170,3.168740,3.171171");
 *         values("-0.00616907,-0.00724877,-0.0171559,-0.0279607,-0.0365291,-0.0398586,-0.0304221,-0.00932126,-0.00135837");
 * }
 */
class LibVectorTable : public LibTable
{
 public:
  LibVectorTable(TableType table_type, LibLutTableTemplate* table_template);
  ~LibVectorTable() override = default;

  LibVectorTable(LibVectorTable&& other) noexcept;
  LibVectorTable& operator=(LibVectorTable&& rhs) noexcept;

  void set_ref_time(double ref_time) { _ref_time = ref_time; }
  [[nodiscard]] double get_ref_time() const { return _ref_time; }

  std::tuple<double, int> getSimulationTotalTimeAndNumPoints();

  std::vector<double> getOutputCurrent(std::optional<LibCurrentSimuInfo>& simu_info);

 private:
  double _ref_time = 0.0;  //!< The current reference time.

  FORBIDDEN_COPY(LibVectorTable);
};

/**
 * @brief The output current data for upper layer interface.
 *
 */
class LibCurrentData
{
 public:
  LibCurrentData(LibVectorTable* low_low, LibVectorTable* low_high, LibVectorTable* high_low, LibVectorTable* high_high, double slew,
                 double load);
  ~LibCurrentData() = default;

  LibCurrentData(const LibCurrentData& orig) = default;
  LibCurrentData& operator=(const LibCurrentData& rhs) = default;

  LibCurrentData(LibCurrentData&& orig) = default;
  LibCurrentData& operator=(LibCurrentData&& rhs) = default;

  LibCurrentData* copy() { return new LibCurrentData(*this); }

  LibVectorTable* get_low_low() { return _low_low; }
  LibVectorTable* get_low_high() { return _low_high; }
  LibVectorTable* get_high_low() { return _high_low; }
  LibVectorTable* get_high_high() { return _high_high; }

  std::tuple<double, int> getSimulationTotalTimeAndNumPoints();

  std::vector<double> getOutputCurrent(std::optional<LibCurrentSimuInfo>& simu_info);

 private:
  LibVectorTable* _low_low;    //!< low slew and low load
  LibVectorTable* _low_high;   //!< low slew and high load
  LibVectorTable* _high_low;   //!< high slew and low load
  LibVectorTable* _high_high;  //!< high slew and high load

  double _slew;
  double _load;
};

/**
 * @brief The liberty CCS table include one or more vector table.
 *
 */
class LibCCSTable : public LibObject
{
 public:
  explicit LibCCSTable(LibTable::TableType table_type);
  ~LibCCSTable() override = default;
  void addTable(std::unique_ptr<LibVectorTable>&& current_table) { _vector_tables.emplace_back(std::move(current_table)); }
  auto get_table_type() { return _table_type; }
  auto& get_vector_tables() { return _vector_tables; }

 private:
  LibTable::TableType _table_type;                              //!< The table type.
  std::vector<std::unique_ptr<LibVectorTable>> _vector_tables;  //!< The current tables.

  FORBIDDEN_COPY(LibCCSTable);
};

#define STR_TO_TABLE_TYPE(str) LibTable::_str2TableType.at(str)

/**
 * @brief The liberty table model, include delay model and check model.
 *
 */
class LibTableModel : public LibObject
{
 public:
  LibTableModel() = default;
  ~LibTableModel() override = default;
  virtual unsigned isDelayModel() { return 0; }
  virtual unsigned isCheckModel() { return 0; }
  virtual unsigned isPowerModel() { return 0; }
  virtual unsigned addTable(std::unique_ptr<LibTable>&& table) = 0;
  virtual LibTable* getTable(int index) = 0;
  virtual std::optional<double> gateDelay(TransType trans_type, double slew, double load)
  {
    ECCLOG.error(ecc::Loc::current(), "not support");
    return 0.0;
  }
  virtual std::optional<double> gateDelaySigma(AnalysisMode mode, TransType trans_type, double slew, double load) { return 0.0; }
  virtual std::optional<double> gateSlew(TransType trans_type, double slew, double load)
  {
    ECCLOG.error(ecc::Loc::current(), "not support");
    return 0.0;
  }
  virtual std::optional<double> gateSlewSigma(AnalysisMode mode, TransType trans_type, double slew, double load) { return 0.0; }
  virtual std::optional<double> gateCheckConstrain(TransType trans_type, double slew, double load)
  {
    ECCLOG.error(ecc::Loc::current(), "not support");
    return 0.0;
  }

  virtual std::unique_ptr<LibCurrentData> gateOutputCurrent(TransType trans_type, double slew, double load)
  {
    ECCLOG.error(ecc::Loc::current(), "not support");
    return nullptr;
  }

  virtual double driveResistance() { return 0.0; }

  virtual double gatePower(TransType trans_type, double slew, std::optional<double> load)
  {
    ECCLOG.error(ecc::Loc::current(), "not support");
    return 0.0;
  }

 private:
  FORBIDDEN_COPY(LibTableModel);
};
#define CAST_TYPE_TO_INDEX(type) ((static_cast<int>(type) > 3) ? (static_cast<int>(type) - 4) : static_cast<int>(type))
#define CAST_CURRENT_TYPE_TO_INDEX(type) (static_cast<int>(type) - 6)
#define CAST_POWER_TYPE_TO_INDEX(type) (static_cast<int>(type) - 8)

/**
 * @brief The liberty delay model.
 *
 */
class LibDelayTableModel final : public LibTableModel
{
 public:
  static constexpr size_t kTableNum = 4;         //!< The model contain delay/slew, rise/fall four table, eight sigma
                                                 //!< table(rise/fall, early/late, delay/slew ).
  static constexpr size_t kCurrentTableNum = 2;  //!< Current rise/fall table.

  unsigned isDelayModel() override { return 1; }

  LibDelayTableModel() = default;
  ~LibDelayTableModel() = default;

  LibDelayTableModel(LibDelayTableModel&& other) noexcept;
  LibDelayTableModel& operator=(LibDelayTableModel&& rhs) noexcept;

  int calcShiftIndex(LibTable::CornerType corner_type)
  {
    int shift = 0;
    if (corner_type != LibTable::CornerType::kDefault) {
      shift = -2 + (static_cast<int>(corner_type) - 1);
    }
    return shift;
  }

  unsigned addTable(std::unique_ptr<LibTable>&& table)
  {
    auto table_type = table->get_table_type();
    if (table_type >= LibTable::TableType::kRetainingRise && table_type <= LibTable::TableType::kRetainFallSlew) {
      _retaining_tables.at(static_cast<int>(table_type) - static_cast<int>(LibTable::TableType::kRetainingRise)) = std::move(table);
      return 1;
    }
    int index = CAST_TYPE_TO_INDEX(table_type);
    int shift_index = calcShiftIndex(table->get_corner_type());
    index += shift_index;

    _tables.at(index) = std::move(table);
    return 1;
  }

  LibTable* getTable(int index) override { return _tables[index].get(); }
  auto& get_tables() { return _tables; }

  LibTable* retainingTable(LibTable::TableType type)
  {
    return _retaining_tables.at(static_cast<int>(type) - static_cast<int>(LibTable::TableType::kRetainingRise)).get();
  }

  unsigned addCurrentTable(std::unique_ptr<LibCCSTable>&& table)
  {
    auto table_type = table->get_table_type();
    _current_tables[CAST_CURRENT_TYPE_TO_INDEX(table_type)] = std::move(table);
    return 1;
  }

  std::optional<double> gateDelay(TransType trans_type, double slew, double load) override;
  std::optional<double> gateDelaySigma(AnalysisMode mode, TransType trans_type, double slew, double load) override;
  std::optional<double> gateSlew(TransType trans_type, double slew, double load) override;
  std::optional<double> gateSlewSigma(AnalysisMode mode, TransType trans_type, double slew, double load) override;
  std::unique_ptr<LibCurrentData> gateOutputCurrent(TransType trans_type, double slew, double load) override;

  double driveResistance() override;

 private:
  std::array<std::unique_ptr<LibTable>, kTableNum> _tables;  // NLDM table,include cell rise/cell fall/rise transition/fall transition,
                                                             // and  eight sigma table(rise/fall, early/late, delay/slew ).
  std::array<std::unique_ptr<LibTable>, 4> _retaining_tables;
  std::array<std::unique_ptr<LibCCSTable>,
             kCurrentTableNum>  // Output current rise/fall.
      _current_tables;

  FORBIDDEN_COPY(LibDelayTableModel);
};

/**
 * @brief The liberty check model.
 *
 */
class LibCheckTableModel final : public LibTableModel
{
 public:
  static constexpr size_t kTableNum = 2;  //!< The model contain rise/fall constrain two tables.

  unsigned isCheckModel() override { return 1; }

  LibCheckTableModel() = default;
  ~LibCheckTableModel() override = default;

  LibCheckTableModel(LibCheckTableModel&& other) noexcept;
  LibCheckTableModel& operator=(LibCheckTableModel&& rhs) noexcept;

  unsigned addTable(std::unique_ptr<LibTable>&& table) override
  {
    auto table_type = table->get_table_type();
    _tables[CAST_TYPE_TO_INDEX(table_type)] = std::move(table);
    return 1;
  }

  LibTable* getTable(int index) override { return _tables[index].get(); }
  std::optional<double> gateCheckConstrain(TransType trans_type, double slew, double constrain_slew) override;

 private:
  std::array<std::unique_ptr<LibTable>, kTableNum> _tables;

  FORBIDDEN_COPY(LibCheckTableModel);
};

/**
 * @brief The liberty power model.
 *
 */
class LibPowerTableModel final : public LibTableModel
{
 public:
  static constexpr size_t kTableNum = 2;  //!< The model contain rise/fall power two table.
  unsigned isPowerModel() override { return 1; }

  LibPowerTableModel() = default;
  ~LibPowerTableModel() override = default;

  LibPowerTableModel(LibPowerTableModel&& other) noexcept;
  LibPowerTableModel& operator=(LibPowerTableModel&& rhs) noexcept;

  unsigned addTable(std::unique_ptr<LibTable>&& table)
  {
    auto table_type = table->get_table_type();
    _tables[CAST_POWER_TYPE_TO_INDEX(table_type)] = std::move(table);
    return 1;
  }
  LibTable* getTable(int index) override { return _tables[index].get(); }

  double gatePower(TransType trans_type, double slew, std::optional<double> load) override;
  auto& get_tables() { return _tables; }

 private:
  std::array<std::unique_ptr<LibTable>, kTableNum> _tables;  // power table,include rise power/fall power.
  FORBIDDEN_COPY(LibPowerTableModel);
};

/**
 * @brief class for internal power information
 *
 */
class LibInternalPowerInfo : public LibObject
{
 public:
  void set_related_pg_port(const char* related_pg_port) { _related_pg_port = related_pg_port; }
  auto& get_related_pg_port() { return _related_pg_port; }

  void set_when(const char* when) { _when = when; }
  auto& get_when() { return _when; }

  void set_power_table_model(std::unique_ptr<LibTableModel>&& power_table_model) { _power_table_model = std::move(power_table_model); }
  LibTableModel* get_power_table_model() { return _power_table_model.get(); }

  double gatePower(TransType trans_type, double slew, std::optional<double> load)
  {
    return _power_table_model->gatePower(trans_type, slew, load);
  }

 private:
  std::string _related_pg_port;                       //!< The liberty power arc related pg port.
  std::string _when;                                  //!< The liberty power arc related pg port.
  std::unique_ptr<LibTableModel> _power_table_model;  //!< The pin power table model.
};

/**
 * @brief The port in the cell.
 *
 */
class LibPort : public LibObject
{
 public:
  enum class LibertyPortType
  {
    kDefault = 0,
    kInput = 1,
    kOutput = 2,
    kInOut = 3,
    kInternal = 4
  };
  enum class LibertyCapIndex : int
  {
    kMaxRise = 0,
    kMaxFall = 1,
    kMinRise = 2,
    kMinFall = 3
  };

  enum class LibertyMaxMinLimitIndex : int
  {
    kMax = 0,
    kMin = 1
  };

  explicit LibPort(const char* port_name);
  ~LibPort() override = default;

  LibPort(LibPort&& other) noexcept;
  LibPort& operator=(LibPort&& rhs) noexcept;

  void inheritBusAttributes(const LibPort& bus);

  const std::string& get_related_power_pin() const { return _related_power_pin; }
  const std::string& get_related_ground_pin() const { return _related_ground_pin; }
  void set_related_power_pin(std::string pin) { _related_power_pin = std::move(pin); }
  void set_related_ground_pin(std::string pin) { _related_ground_pin = std::move(pin); }

  const char* get_port_name() { return _port_name.c_str(); }
  void set_ower_cell(LibCell* ower_cell) { _ower_cell = ower_cell; }
  LibCell* get_ower_cell() { return _ower_cell; }

  void set_port_type(LibertyPortType port_type) { _port_type = port_type; }
  LibertyPortType get_port_type() { return _port_type; }

  void set_is_clock_pin(bool is_clock_pin) { _is_clock_pin = is_clock_pin; }
  bool get_is_clock_pin() { return _is_clock_pin; }

  void set_clock_gate_clock_pin(bool clock_gate_clock_pin) { _clock_gate_clock_pin = clock_gate_clock_pin; }
  bool get_clock_gate_clock_pin() { return _clock_gate_clock_pin; }

  void set_clock_gate_enable_pin(bool clock_gate_enable_pin) { _clock_gate_enable_pin = clock_gate_enable_pin; }
  bool get_clock_gate_enable_pin() { return _clock_gate_enable_pin; }

  void set_clock_gate_test_pin(bool value) { _clock_gate_test_pin = value; }
  bool get_clock_gate_test_pin() const { return _clock_gate_test_pin; }
  void set_clock_gate_out_pin(bool value) { _clock_gate_out_pin = value; }
  bool get_clock_gate_out_pin() const { return _clock_gate_out_pin; }

  void set_is_clock(bool is_clock) { _is_clock = is_clock; }
  bool get_is_clock() const { return _is_clock; }

  void set_port_cap(double cap)
  {
    _port_cap = cap;
    _has_port_cap = true;
  }
  double get_port_cap() const { return _port_cap; }
  bool has_port_cap() const { return _has_port_cap; }

  void set_port_cap(AnalysisMode mode, TransType trans_type, double cap);
  std::optional<double> get_port_cap(AnalysisMode mode, TransType trans_type);

  void set_port_cap_limit(AnalysisMode mode, double cap_limit);
  std::optional<double> get_port_cap_limit(AnalysisMode mode);

  void set_port_slew_limit(AnalysisMode mode, double slew_limit);
  std::optional<double> get_port_slew_limit(AnalysisMode mode);

  void set_min_period(double value) { _min_period = value; }
  std::optional<double> get_min_period() const { return _min_period; }
  void set_min_pulse_width(TransType edge, double value) { _min_pulse_width[edge == TransType::kRise ? 0 : 1] = value; }
  std::optional<double> get_min_pulse_width(TransType edge) const { return _min_pulse_width[edge == TransType::kRise ? 0 : 1]; }

  // Takes ownership; bus bits share the tree through inheritBusAttributes.
  void set_func_expr(::LibertyExpr* lib_expr)
  {
    if (_func_expr.get() != lib_expr) {
      _func_expr = std::shared_ptr<::LibertyExpr>(lib_expr, liberty_free_expr);
    }
  }
  ::LibertyExpr* get_func_expr() { return _func_expr.get(); }

  void set_internal_node(std::string value) { _internal_node = std::move(value); }
  const std::string& get_internal_node() const { return _internal_node; }
  void set_state_function(std::string value) { _state_function = std::move(value); }
  const std::string& get_state_function() const { return _state_function; }
  void set_func_expr_str(const char* func_expr_str) { _func_expr_str = func_expr_str; }
  auto& get_func_expr_str() { return _func_expr_str; }
  void set_three_state_expr_str(const char* expression) { _three_state_expr_str = expression; }
  const std::string& get_three_state_expr_str() const { return _three_state_expr_str; }

  unsigned isInput() { return (_port_type == LibertyPortType::kInput || _port_type == LibertyPortType::kInOut); }
  unsigned isOutput() { return (_port_type == LibertyPortType::kOutput || _port_type == LibertyPortType::kInOut); }
  unsigned isInout() { return _port_type == LibertyPortType::kInOut; }

  void set_port_type(const char* port_type)
  {
    if (std::string_view(port_type) == "input") {
      _port_type = LibertyPortType::kInput;
    } else if (std::string_view(port_type) == "output") {
      _port_type = LibertyPortType::kOutput;
    } else if (std::string_view(port_type) == "internal") {
      _port_type = LibertyPortType::kInternal;
    } else {
      _port_type = LibertyPortType::kInOut;
    }
  }

  void set_fanout_load(double fanout_load_val) { _fanout_load = fanout_load_val; }
  auto& get_fanout_load() { return _fanout_load; }
  void set_max_fanout(double max_fanout) { _max_fanout = max_fanout; }
  auto& get_max_fanout() { return _max_fanout; }

  double driveResistance();

  bool isClock();
  bool isSeqDataIn();

  void addInternalPower(std::unique_ptr<LibInternalPowerInfo>&& internal_power)
  {
    _internal_powers.emplace_back(std::move(internal_power));
  }
  auto& get_internal_powers() { return _internal_powers; }

 private:
  std::string _port_name;
  std::string _related_power_pin;
  std::string _related_ground_pin;
  LibCell* _ower_cell;  //!< The cell owner the port.
  LibertyPortType _port_type = LibertyPortType::kDefault;
  bool _is_clock_pin = false;           //!< The flag of clock pin.
  bool _clock_gate_clock_pin = false;   //!< The flag of gate clock pin.
  bool _clock_gate_enable_pin = false;  //!< The flag of gate enable pin.
  bool _clock_gate_test_pin = false;
  bool _clock_gate_out_pin = false;
  bool _is_clock = false;  //!< The explicit clock flag for emitted pins.
  std::shared_ptr<::LibertyExpr> _func_expr;
  std::string _internal_node;
  std::string _state_function;
  std::string _func_expr_str;  //!< store func expr string for debug.
  std::string _three_state_expr_str;
  double _port_cap = 0.0;  //!< The input pin corresponding to the port has capacitance.
  bool _has_port_cap = false;
  std::array<std::optional<double>, MODE_TRANS_SPLIT> _port_caps{};  //!< May be port cap split max rise, max fall, min rise,
                                                                     //!< min fall.
  std::array<std::optional<double>, MODE_SPLIT> _cap_limits{};
  std::array<std::optional<double>, MODE_SPLIT> _slew_limits{};
  std::optional<double> _min_period;                        // ns
  std::array<std::optional<double>, 2> _min_pulse_width{};  // high/low, ns

  std::optional<double> _fanout_load;
  std::optional<double> _max_fanout;

  std::vector<std::unique_ptr<LibInternalPowerInfo>> _internal_powers;  //!< The internal power information.

  FORBIDDEN_COPY(LibPort);
};

/**
 * @brief The macro of foreach internal power, usage:
 * LibPort* port;
 * LibInternalPowerInfo* internal_power;
 * FOREACH_INTERNAL_POWER(port, internal_power)
 * {
 *    do_something_for_internal_power();
 * }
 */
#define FOREACH_INTERNAL_POWER(port, internal_power)                                   \
  if (auto& internal_powers = (port)->get_internal_powers(); !internal_powers.empty()) \
    for (auto p = internal_powers.begin(); p != internal_powers.end() ? internal_power = p->get(), true : false; ++p)

/**
 * @brief The liberty bus type class，such as:
 *   type (S011HD1P_X64Y4D32_BW_DATA) {
 *           base_type : array ;
 *           data_type : bit ;
 *           bit_width : 32;
 *           bit_from : 31;
 *           bit_to : 0 ;
 *           downto : true ;
 *       }
 */
class LibType : public LibObject
{
 public:
  explicit LibType(std::string&& type_name) : _type_name(std::move(type_name)) {}

  const char* get_type_name() { return _type_name.c_str(); }

  void set_base_type(std::string&& base_type) { _base_type = std::move(base_type); }
  auto& get_base_type() { return _base_type; }

  void set_data_type(std::string&& data_type) { _data_type = std::move(data_type); }
  auto& get_data_type() { return _data_type; }

  void set_bit_width(unsigned bit_width) { _bit_width = bit_width; }
  [[nodiscard]] unsigned get_bit_width() const { return _bit_width; }

  void set_bit_from(int bit_from) { _bit_from = bit_from; }
  [[nodiscard]] int get_bit_from() const { return _bit_from; }

  void set_bit_to(int bit_to) { _bit_to = bit_to; }
  [[nodiscard]] int get_bit_to() const { return _bit_to; }

 private:
  std::string _type_name;
  std::string _base_type;
  std::string _data_type;
  unsigned _bit_width = 0;
  int _bit_from = 0;
  int _bit_to = 0;
  bool _downto = false;
};

/**
 * @brief The port bus in the cell.
 *
 */
class LibPortBus : public LibPort
{
 public:
  explicit LibPortBus(const char* port_bus_name);
  ~LibPortBus() override = default;

  unsigned isLibertyPortBus() override { return 1; }

  void addlibertyPort(std::unique_ptr<LibPort>&& port) { _ports.push_back(std::move(port)); }

  auto getBusSize() { return _bus_type ? _bus_type->get_bit_width() : _ports.size(); }
  auto& get_ports() { return _ports; }

  void set_bus_type(LibType* bus_type) { _bus_type = bus_type; }
  auto* get_bus_type() { return _bus_type; }

  LibPort* operator[](int index);

 private:
  std::vector<std::unique_ptr<LibPort>> _ports;  //!< The bus ports.
  LibType* _bus_type = nullptr;

  FORBIDDEN_COPY(LibPortBus);
};

/**
 * @brief The leakage power in the cell.
 *
 */
class LibLeakagePower : public LibObject
{
 public:
  LibLeakagePower();
  ~LibLeakagePower() override = default;

  LibLeakagePower(LibLeakagePower&& other) noexcept;
  LibLeakagePower& operator=(LibLeakagePower&& rhs) noexcept;

  void set_owner_cell(LibCell* ower_cell) { _owner_cell = ower_cell; }
  LibCell* get_owner_cell() { return _owner_cell; }
  void set_related_pg_port(const char* related_pg_port) { _related_pg_port = related_pg_port; }
  void set_when(const char* when) { _when = when; }
  void set_value(double value) { _value = value; }

  const char* get_related_pg_port() { return _related_pg_port.c_str(); }
  auto& get_when() { return _when; }
  double get_value() { return _value; }

 private:
  std::string _related_pg_port;  //!< The related pg pin of the leakage power.
  std::string _when;             //!< The when of the leakage power.
  double _value = 0.0;           //!< The value of the leakage power.
  LibCell* _owner_cell;          //!< The cell owner the port.

  FORBIDDEN_COPY(LibLeakagePower);
};

/**
 * @brief The timing arc in the liberty.
 *
 */
class LibArc : public LibObject
{
 public:
  enum class ArcType
  {
    kDelayArc,
    kCheckArc
  };
  enum class TimingSense
  {
    kPositiveUnate,
    kNegativeUnate,
    kNonUnate,
    kDefault
  };
  enum class TimingType : int
  {
    kSetupRising = 1,
    kHoldRising,
    kRecoveryRising,
    kRemovalRising,
    kRisingEdge,
    kPreset,
    kClear,
    kThreeStateEnable,
    kThreeStateEnableRise,
    kThreeStateEnableFall,
    kThreeStateDisable,
    kThreeStateDisableRise,
    kThreeStateDisableFall,
    kSetupFalling,
    kHoldFalling,
    kRecoveryFalling,
    kRemovalFalling,
    kFallingEdge,
    kMinPulseWidth,
    kCombRise,
    kCombFall,
    kComb,
    kNonSeqSetupRising,
    kNonSeqSetupFalling,
    kNonSeqHoldRising,
    kNonSeqHoldFalling,
    kSkewRising,
    kSkewFalling,
    kMinimunPeriod,
    kMaxClockTree,
    kMinClockTree,
    kNoChangeHighHigh,
    kNoChangeHighLow,
    kNoChangeLowHigh,
    kNoChangeLowLow,
    kDefault
  };
  static std::string timingTypeToString(TimingType timing_type);
  LibArc();
  ~LibArc() override = default;

  LibArc(LibArc&& other) noexcept;
  LibArc& operator=(LibArc&& rhs) noexcept;

  void set_src_port(const char* src_port) { _src_port = src_port; }
  void set_snk_port(const char* snk_port) { _snk_port = snk_port; }
  const char* get_src_port() { return _src_port.c_str(); }
  const char* get_snk_port() { return _snk_port.c_str(); }

  void set_timing_sense(const char* timing_sense);
  TimingSense get_timing_sense() { return _timing_sense; }

  void set_timing_type(const char* timing_type);
  TimingType get_timing_type() { return _timing_type; }
  bool isMatchTimingType(TransType trans_type);
  void set_when(const char* when) { _when = when; }
  auto& get_when() { return _when; }
  void set_sdf_cond(const char* sdf_cond) { _sdf_cond = sdf_cond; }
  auto& get_sdf_cond() { return _sdf_cond; }

  void set_owner_cell(LibCell* ower_cell) { _owner_cell = ower_cell; }
  LibCell* get_owner_cell() { return _owner_cell; }

  void set_is_disable_arc() { _is_disable_arc = 1; }
  unsigned isDisableArc() { return _is_disable_arc; }

  unsigned isCheckArc();
  unsigned isDelayArc();
  unsigned isMpwArc();
  unsigned isCheckTableArc();
  unsigned isClockGateCheckArc();
  unsigned isClearPresetArc() { return _timing_type == TimingType::kClear || _timing_type == TimingType::kPreset; }

  unsigned isUnateArc()
  {
    return (_timing_sense == TimingSense::kPositiveUnate) || (_timing_sense == TimingSense::kNegativeUnate)
           || (_timing_sense == TimingSense::kDefault);
  }

  unsigned isPositiveArc() { return _timing_sense == TimingSense::kPositiveUnate || (_timing_sense == TimingSense::kDefault); }

  unsigned isNegativeArc() { return _timing_sense == TimingSense::kNegativeUnate; }

  unsigned isNonUnateArc() { return _timing_sense == TimingSense::kNonUnate; }

  unsigned isSetupArc() { return (_timing_type == TimingType::kSetupRising) || (_timing_type == TimingType::kSetupFalling); }

  unsigned isHoldArc() { return (_timing_type == TimingType::kHoldRising) || (_timing_type == TimingType::kHoldFalling); }

  unsigned isRecoveryArc() { return (_timing_type == TimingType::kRecoveryRising) || (_timing_type == TimingType::kRecoveryFalling); }

  unsigned isRemovalArc() { return (_timing_type == TimingType::kRemovalRising) || (_timing_type == TimingType::kRemovalFalling); }

  unsigned isRisingEdgeCheck()
  {
    return (_timing_type == TimingType::kSetupRising) || (_timing_type == TimingType::kHoldRising)
           || (_timing_type == TimingType::kRecoveryRising) || (_timing_type == TimingType::kRemovalRising);
  }

  unsigned isFallingEdgeCheck()
  {
    return (_timing_type == TimingType::kSetupFalling) || (_timing_type == TimingType::kHoldFalling)
           || (_timing_type == TimingType::kRecoveryFalling) || (_timing_type == TimingType::kRemovalFalling);
  }

  unsigned isRisingTriggerArc()
  {
    return (_timing_type == TimingType::kRisingEdge) || (_timing_type == TimingType::kSetupRising)
           || (_timing_type == TimingType::kHoldRising);
  }

  unsigned isFallingTriggerArc()
  {
    return (_timing_type == TimingType::kFallingEdge) || (_timing_type == TimingType::kSetupFalling)
           || (_timing_type == TimingType::kHoldFalling);
  }

  void set_table_model(std::unique_ptr<LibTableModel>&& table_model) { _table_model = std::move(table_model); }
  LibTableModel* get_table_model() { return _table_model.get(); }

  // Historical API contract:
  // - delay arc: first arg is slew in ns, second arg is load in library cap unit
  // - check arc: first arg is related-pin slew in ns, second arg is
  //   constrained-pin slew in liberty table time unit
  double getDelayOrConstrainCheckNs(TransType trans_type, double slew, double load_or_constrain_slew);
  double getDelaySigma(AnalysisMode mode, TransType trans_type, double slew, double load_or_constrain_slew);
  double getSlewNs(TransType trans_type, double slew, double load);
  double getSlewSigma(AnalysisMode mode, TransType trans_type, double slew, double load);

  std::unique_ptr<LibCurrentData> getOutputCurrent(TransType trans_type, double slew, double load);

  double getDriveResistance() { return _table_model ? _table_model->driveResistance() : 0.0; }

 private:
  std::string _src_port;                           //!< The liberty timing arc source port, for liberty
                                                   //!< file port may be behind the arc, so we use port
                                                   //!< name, fix me.
  std::string _snk_port;                           //!< The liberty timing arc sink port.
  LibCell* _owner_cell;                            //!< The cell owner the port.
  TimingSense _timing_sense;                       //!< The arc timing sense.
  TimingType _timing_type = TimingType::kDefault;  //!< The arc timing type.
  std::string _when;                               //!< The timing arc condition.
  std::string _sdf_cond;                           //!< The timing arc SDF condition.

  std::unique_ptr<LibTableModel> _table_model;  //!< The arc timing model.

  static std::map<std::string, TimingType> _str_to_type;

  unsigned _is_disable_arc = 0;  //!< Forbidden arc.

  FORBIDDEN_COPY(LibArc);
};

/**
 * @brief The liberty arc may have the same source and sink port, except the
 * condition is different.
 *
 */
class LibArcSet
{
 public:
  LibArcSet() = default;
  ~LibArcSet() = default;
  LibArcSet(LibArcSet&& other) noexcept;
  LibArcSet& operator=(LibArcSet&& rhs) noexcept;

  void addLibertyArc(std::unique_ptr<LibArc>&& cell_arc) { _arcs.emplace_back(std::move(cell_arc)); }

  LibArc* front() { return _arcs.front().get(); }
  auto& get_arcs() { return _arcs; }

  std::vector<double> getDelayOrConstrainCheckNs(TransType input_trans_type, TransType output_trans_type, double slew,
                                                 double load_or_constrain_slew);
  std::vector<double> getSlewNs(TransType input_trans_type, TransType output_trans_type, double slew, double load);
  bool isMatchTimingType(TransType trans_type);

  unsigned isPositiveArc();
  unsigned isNegativeArc();
  unsigned isUnateArc();
  unsigned isTwoTypeSenseArcSet();

 private:
  std::vector<std::unique_ptr<LibArc>> _arcs;

  FORBIDDEN_COPY(LibArcSet);
};

/**
 * @brief The power arc in the liberty.
 *
 */
class LibPowerArc : public LibObject
{
 public:
  LibPowerArc();
  ~LibPowerArc() override = default;

  LibPowerArc(LibPowerArc&& other) noexcept;
  LibPowerArc& operator=(LibPowerArc&& rhs) noexcept;

  void set_src_port(const char* src_port) { _src_port = src_port; }
  void set_snk_port(const char* snk_port) { _snk_port = snk_port; }

  const char* get_src_port() { return _src_port.c_str(); }
  const char* get_snk_port() { return _snk_port.c_str(); }

  bool isSrcPortEmpty() { return _src_port.empty(); }
  bool isSnkPortEmpty() { return _snk_port.empty(); }

  void set_owner_cell(LibCell* ower_cell) { _owner_cell = ower_cell; }
  LibCell* get_owner_cell() { return _owner_cell; }

  void set_related_pg_port(const char* related_pg_port) { _internal_power_info->set_related_pg_port(related_pg_port); }
  const char* get_related_pg_port() { return _internal_power_info->get_related_pg_port().c_str(); }

  void set_when(const char* when) { _internal_power_info->set_when(when); }
  std::string get_when() { return _internal_power_info->get_when(); }

  void set_power_table_model(std::unique_ptr<LibTableModel>&& power_table_model)
  {
    _internal_power_info->set_power_table_model(std::move(power_table_model));
  }
  LibTableModel* get_power_table_model() { return _internal_power_info->get_power_table_model(); }

  void set_internal_power_info(std::unique_ptr<LibInternalPowerInfo>&& internal_power_info)
  {
    _internal_power_info = std::move(internal_power_info);
  }
  auto& get_internal_power_info() { return _internal_power_info; }

 private:
  std::string _src_port;  //!< The liberty power arc source port
  std::string _snk_port;  //!< The liberty power arc sink port.
  LibCell* _owner_cell;   //!< The cell owner the port.

  std::unique_ptr<LibInternalPowerInfo> _internal_power_info;  //!< The internal power information.

  FORBIDDEN_COPY(LibPowerArc);
};

/**
 * @brief The liberty power arc may have the same source and sink port, except
 * the condition is different.
 *
 */
class LibPowerArcSet
{
 public:
  LibPowerArcSet() = default;
  ~LibPowerArcSet() = default;
  LibPowerArcSet(LibPowerArcSet&& other) noexcept;
  LibPowerArcSet& operator=(LibPowerArcSet&& rhs) noexcept;

  void addLibertyPowerArc(std::unique_ptr<LibPowerArc>&& cell_power_arc) { _power_arcs.emplace_back(std::move(cell_power_arc)); }

  LibPowerArc* front() { return _power_arcs.front().get(); }
  auto& get_power_arcs() { return _power_arcs; }

 private:
  std::vector<std::unique_ptr<LibPowerArc>> _power_arcs;

  FORBIDDEN_COPY(LibPowerArcSet);
};

/**
 * @brief The macro of foreach power arc, usage:
 * LibPowerArcSet* power_arc_set;
 * LibPowerArc* power_arc;
 * FOREACH_POWER_ARC(power_arc_set, power_arc)
 * {
 *    do_something_for_power_arc();
 * }
 */
#define FOREACH_POWER_LIB_ARC(power_arc_set, power_arc)                        \
  if (auto& power_arcs = power_arc_set->get_power_arcs(); !power_arcs.empty()) \
    for (auto p = power_arcs.begin(); p != power_arcs.end() ? power_arc = p->get(), true : false; ++p)

/**
 * @brief Raw state variables and string attributes of a Liberty ff/latch group.
 * State variables are internal names, not physical cell pins. Expressions are
 * kept verbatim for consumers to interpret; they do not classify timing cells.
 */
struct LibSequential
{
  bool is_latch = false;
  std::vector<std::string> state_variables;
  std::map<std::string, std::string> attributes;

  const std::string& get_attribute(const std::string& name) const
  {
    static const std::string empty;
    auto it = attributes.find(name);
    return it == attributes.end() ? empty : it->second;
  }
};

/**
 * @brief The timing cell in the liberty.
 *
 */
struct LibLatch
{
  std::string state;
  std::string inverted_state;
  std::string data_in;
  std::string enable;
};

class LibCell : public LibObject
{
 public:
  LibCell(const char* cell_name, LibLibrary* owner_lib);
  ~LibCell() override;

  LibCell(LibCell&& lib_cell) noexcept;
  LibCell& operator=(LibCell&& rhs) noexcept;

  const char* get_cell_name() const { return _cell_name.c_str(); }
  void set_cell_footprint(std::string value) { _cell_footprint = std::move(value); }
  const std::string& get_cell_footprint() const { return _cell_footprint; }
  void set_threshold_voltage_group(std::string value) { _threshold_voltage_group = std::move(value); }
  const std::string& get_threshold_voltage_group() const { return _threshold_voltage_group; }
  const std::optional<LibStateTable>& get_state_table() const { return _state_table; }
  void set_state_table(LibStateTable table) { _state_table = std::move(table); }
  void set_unmodeled_resize_semantics() { _unmodeled_resize_semantics = true; }
  bool has_unmodeled_resize_semantics() const { return _unmodeled_resize_semantics; }
  std::map<std::string, LibSupplyPin>& get_supply_pins() { return _supply_pins; }
  const std::map<std::string, LibSupplyPin>& get_supply_pins() const { return _supply_pins; }
  auto& get_cell_arcs() { return _cell_arcs; }
  auto& get_cell_power_arcs() { return _cell_power_arcs; }
  const std::vector<LibSequential>& get_sequentials() const { return _sequentials; }
  void addSequential(LibSequential&& sequential) { _sequentials.emplace_back(std::move(sequential)); }

  double get_cell_area() const { return _cell_area; }
  void set_cell_area(double cell_area) { _cell_area = cell_area; }

  double get_cell_leakage_power() const { return _cell_leakage_power; }
  bool has_cell_leakage_power() const { return _has_cell_leakage_power; }
  void set_cell_leakage_power(double cell_leakage_power)
  {
    _cell_leakage_power = cell_leakage_power;
    _has_cell_leakage_power = true;
  }

  std::string get_clock_gating_integrated_cell() const { return _clock_gating_integrated_cell; }
  void set_clock_gating_integrated_cell(std::string clock_gating_integrated_cell)
  {
    _clock_gating_integrated_cell = clock_gating_integrated_cell;
  }

  bool get_is_clock_gating_integrated_cell() const { return _is_clock_gating_integrated_cell; }
  const std::vector<LibLatch>& get_latches() const { return _latches; }
  void addLatch(LibLatch latch) { _latches.push_back(std::move(latch)); }
  void set_is_clock_gating_integrated_cell(bool is_clock_gating_integrated_cell)
  {
    _is_clock_gating_integrated_cell = is_clock_gating_integrated_cell;
  }

  void addLeakagePower(std::unique_ptr<LibLeakagePower>&& leakage_power) { _leakage_power_list.emplace_back(std::move(leakage_power)); }
  auto& get_leakage_power_list() { return _leakage_power_list; }
  std::vector<LibLeakagePower*> getLeakagePowerList();
  std::size_t getCellArcSetCount() { return _cell_ports.size(); }

  void addLibertyArc(std::unique_ptr<LibArc>&& cell_arc);
  void addLibertyPowerArc(std::unique_ptr<LibPowerArc>&& cell_power_arc);
  void addLibertyPort(std::unique_ptr<LibPort>&& cell_port)
  {
    _str2ports.emplace(cell_port->get_port_name(), cell_port.get());
    _cell_ports.emplace_back(std::move(cell_port));
  }

  void addLibertyPortBus(std::unique_ptr<LibPortBus>&& cell_port_bus)
  {
    _str2portbuses.emplace(cell_port_bus->get_port_name(), cell_port_bus.get());
    _cell_port_buses.emplace_back(std::move(cell_port_bus));
  }

  LibPort* get_cell_port_or_port_bus(const char* port_name);
  unsigned get_num_port() { return _cell_ports.size(); }

  auto& get_str2ports() { return _str2ports; }
  auto& get_cell_ports() { return _cell_ports; }
  auto& get_cell_buses() { return _cell_port_buses; }
  LibLibrary* get_owner_lib() { return _owner_lib; }
  void set_owner_lib(LibLibrary* owner_lib) { _owner_lib = owner_lib; }

  std::optional<LibArcSet*> findLibertyArcSet(const char* from_port_name, const char* to_port_name, LibArc::TimingType timing_type);

  std::optional<LibArcSet*> findLibertyArcSet(const char* from_port_name, const char* to_port_name);

  std::vector<LibArcSet*> findLibertyArcSet(const char* to_port_name);
  std::optional<LibPowerArcSet*> findLibertyPowerArcSet(const char* from_port_name, const char* to_port_name);

  bool hasBufferFunc(LibPort* input, LibPort* output);
  bool hasInverterFunc(LibPort* input, LibPort* output);
  void bufferPorts(LibPort*& input, LibPort*& output);

  bool isBuffer();
  bool isInverter();
  bool isSequentialCell();
  bool isICG();

  void set_is_dont_use() { _is_dont_use = 1; }
  [[nodiscard]] unsigned isDontUse() const { return _is_dont_use; }
  void set_is_macro() { _is_macro_cell = 1; }
  [[nodiscard]] unsigned isMacroCell() const { return _is_macro_cell; }

  double convertInternalPowerTableToMwNs(double query_table_power);
  double convertTablePowerToMw(double query_table_power);

 private:
  std::string _cell_name;  //!< The liberty cell name.
  std::string _cell_footprint;
  std::string _threshold_voltage_group;
  std::optional<LibStateTable> _state_table;
  bool _unmodeled_resize_semantics = false;
  std::map<std::string, LibSupplyPin> _supply_pins;
  double _cell_area;                              //!< The liberty cell area.
  double _cell_leakage_power = 0.0;               //!< The cell leakage power of the cell.
  bool _has_cell_leakage_power = false;           //!< Distinguishes an explicit zero from a missing attribute.
  std::string _clock_gating_integrated_cell;      //!< The clock gate cell.
  bool _is_clock_gating_integrated_cell = false;  //!< The flag of the clock gate cell.
  std::vector<LibLatch> _latches;
  std::vector<std::unique_ptr<LibLeakagePower>> _leakage_power_list;  //!< All leakage powers of the cell.
  std::vector<std::unique_ptr<LibPort>> _cell_ports;
  std::map<std::string, LibPort*> _str2ports;  //!< The cell ports.
  std::vector<std::unique_ptr<LibPortBus>> _cell_port_buses;
  std::map<std::string, LibPortBus*> _str2portbuses;              //!< The cell port buses.
  std::vector<std::unique_ptr<LibArcSet>> _cell_arcs;             //!< All timing arcs of the cell.
  std::vector<std::unique_ptr<LibPowerArcSet>> _cell_power_arcs;  //!< All power arcs of the cell.

  LibLibrary* _owner_lib;  //!< The owner lib.

  unsigned _is_dont_use : 1;
  unsigned _is_macro_cell : 1;
  unsigned _reserved : 30;

  std::vector<LibSequential> _sequentials;  //!< Raw ff/latch definitions, independent of timing arcs.

  FORBIDDEN_COPY(LibCell);
};

/**
 * @brief usage:
 * LibCell* lib_cell;
 * LibPort* port;
 * FOREACH_CELL_PORT(lib_cell, port)
 * {
 *    do_something_for_port();
 * }
 *
 */
#define FOREACH_CELL_PORT(cell, port)                                                              \
  for (std::vector<std::unique_ptr<idb::LibPort>>::iterator iter = cell->get_cell_ports().begin(); \
       (iter != cell->get_cell_ports().end()) ? port = (iter++->get()), true : false;)

/**
 * @brief The macro of foreach leakage power, usage:
 * LibCell* lib_cell;
 * LibLeakagePower* leakage_power;
 * FOREACH_LEAKAGE_POWER(cell, leakage_power)
 * {
 *    do_something_for_leakage_powers();
 * }
 */
#define FOREACH_LEAKAGE_POWER(cell, leakage_power)                                    \
  if (auto& leakage_powers = cell->get_leakage_power_list(); !leakage_powers.empty()) \
    for (auto p = leakage_powers.begin(); p != leakage_powers.end() ? leakage_power = p->get(), true : false; ++p)

/**
 * @brief usage:
 * LibCell* lib_cell;
 * LibArcSet* timing_arc_set;
 * FOREACH_CELL_TIMING_ARC_SET(lib_cell, timing_arc_set)
 * {
 *    do_something_for_timing_arc_set();
 * }
 *
 */
#define FOREACH_CELL_TIMING_ARC_SET(cell, timing_arc_set)                                      \
  for (std::vector<std::unique_ptr<LibArcSet>>::iterator iter = cell->get_cell_arcs().begin(); \
       iter != cell->get_cell_arcs().end() ? timing_arc_set = iter++->get(), true : false;)

/**
 * @brief usage:
 * LibCell* lib_cell;
 * LibPowerArcSet* power_arc_set;
 * FOREACH_POWER_ARC_SET(lib_cell, power_arc_set)
 * {
 *    do_something_for_power_arc_set();
 * }
 */
#define FOREACH_POWER_ARC_SET(cell, power_arc_set)                                                             \
  for (std::vector<std::unique_ptr<idb::LibPowerArcSet>>::iterator iter = cell->get_cell_power_arcs().begin(); \
       iter != cell->get_cell_power_arcs().end() ? power_arc_set = iter++->get(), true : false;)

/**
 * @brief The liberty wire load model, such as:
 *
 * wire_load("1K_hvratio_1_4") {
 *   capacitance : 1.774000e-01;
 *   resistance : 3.571429e-03;
 *   slope : 5.000000;
 *   fanout_length( 1, 1.3207 );
 *   fanout_length( 2, 2.9813 );
 *   fanout_length( 3, 5.1135 );
 *   fanout_length( 4, 7.6639 );
 *   fanout_length( 5, 10.0334 );
 *   fanout_length( 6, 12.2296 );
 *   fanout_length( 8, 19.3185 );
 * }
 */
class LibWireLoad : public LibObject
{
 public:
  explicit LibWireLoad(const char* wire_load_name);
  ~LibWireLoad() override = default;

  [[nodiscard]] const char* get_wire_load_name() const { return _wire_load_name.c_str(); }

  void set_cap_per_length_unit(double cap_per_length_unit) { _cap_per_length_unit = cap_per_length_unit; }
  auto& get_cap_per_length_unit() { return _cap_per_length_unit; }

  void set_resistance_per_length_unit(double resistance_per_length_unit) { _resistance_per_length_unit = resistance_per_length_unit; }
  auto& get_resistance_per_length_unit() { return _resistance_per_length_unit; }

  void set_slope(double slope) { _slope = slope; }
  auto& get_slope() { return _slope; }

  void add_length_to_map(int fanout, double length) { _fanout_to_length[fanout] = length; }
  auto& get_fanout_to_length() { return _fanout_to_length; }

 private:
  std::string _wire_load_name;                        //!< The wire load name.
  std::map<int, double> _fanout_to_length;            //!< The fanout to length.
  std::optional<double> _cap_per_length_unit;         //!< The cap per length unit.
  std::optional<double> _resistance_per_length_unit;  //!< The resistance per length unit.
  std::optional<double> _slope;                       //!< The slope.
};

/**
 * @brief The liberty lut table template class，such as:
 *  lu_table_template(delay_template_5x5) {
 *  variable_1 : input_net_transition;
 *  variable_2 : total_output_net_capacitance;
 *  index_1 ("1000.0, 1001.0, 1002.0, 1003.0, 1004.0");
 *  index_2 ("1000.0, 1001.0, 1002.0, 1003.0, 1004.0");
 *}
 */
class LibLutTableTemplate : public LibObject
{
 public:
  enum class Variable
  {
    TOTAL_OUTPUT_NET_CAPACITANCE = 0,
    INPUT_NET_TRANSITION,
    CONSTRAINED_PIN_TRANSITION,
    RELATED_PIN_TRANSITION,
    INPUT_TRANSITION_TIME,
    TIME,
    INPUT_VOLTAGE,
    OUTPUT_VOLTAGE,
    INPUT_NOISE_HEIGHT,
    INPUT_NOISE_WIDTH,
    NORMALIZED_VOLTAGE,
    EQUAL_OR_OPPOSITE_OUTPUT_NET_CAPACITANCE
  };

  explicit LibLutTableTemplate(const char* template_name);
  ~LibLutTableTemplate() override = default;

  const char* get_template_name() { return _template_name.c_str(); }

  void set_template_variable1(const char* template_variable1) override
  {
    if (!_str2var.contains(template_variable1)) {
      ECCLOG.warn(ecc::Loc::current(), "not contain the template variable ");
    }
    // DLOG_FATAL_IF(!_str2var.contains(template_variable1))
    //     << "not contain the template variable " << template_variable1;
    _template_variable1 = _str2var.at(template_variable1);
  }

  void set_template_variable2(const char* template_variable2) override { _template_variable2 = _str2var.at(template_variable2); }

  void set_template_variable3(const char* template_variable3) override { _template_variable3 = _str2var.at(template_variable3); }

  void set_template_variable4(const char* template_variable4) override { _template_variable4 = _str2var.at(template_variable4); }

  auto get_template_variable1() { return _template_variable1; }
  auto get_template_variable2() { return _template_variable2; }
  auto get_template_variable3() { return _template_variable3; }
  auto get_template_variable4() { return _template_variable4; }

  void addAxis(std::unique_ptr<LibAxis>&& axis) override { _axes.push_back(std::move(axis)); }

  auto& get_axes() { return _axes; }

 protected:
  std::string _template_name;

  static const std::map<std::string_view, Variable> _str2var;

  std::optional<Variable> _template_variable1;
  std::optional<Variable> _template_variable2;
  std::optional<Variable> _template_variable3;
  std::optional<Variable> _template_variable4;

  std::vector<std::unique_ptr<LibAxis>> _axes;  //!< May be zero, one, two, three axes.

  FORBIDDEN_COPY(LibLutTableTemplate);
};

/**
 * @brief The liberty current template, such as:
 *  output_current_template(ccs_ntin_oload_time_1x1x11) {
 *  variable_1 : input_net_transition ;
 *  variable_2 : total_output_net_capacitance ;
 *  variable_3 : time ;
 *  index_3("1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11");
  }
 *
 */
class LibCurrentTemplate : public LibLutTableTemplate
{
 public:
  explicit LibCurrentTemplate(const char* template_name);
  ~LibCurrentTemplate() override = default;

  void set_template_axis(std::unique_ptr<LibAxis>&& axis) { _template_axis = std::move(axis); }
  LibAxis* get_template_axis() { return _template_axis.get(); }

 private:
  std::unique_ptr<LibAxis> _template_axis;  //!< The time index template.

  FORBIDDEN_COPY(LibCurrentTemplate);
};

/**
 * @brief The timing library class.
 *
 */
class LibLibrary : public LibObject
{
 public:
  explicit LibLibrary(const char* lib_name) : _lib_name(lib_name) {}
  ~LibLibrary() = default;

  LibLibrary(LibLibrary&& other) noexcept
      : _lib_name(std::move(other._lib_name)),
        _declared_cell_names(std::move(other._declared_cell_names)),
        _cells(std::move(other._cells)),
        _comment(std::move(other._comment)),
        _simulation(other._simulation),
        _library_features(std::move(other._library_features)),
        _leakage_power_unit(std::move(other._leakage_power_unit)),
        _current_unit_name(std::move(other._current_unit_name)),
        _voltage_unit_name(std::move(other._voltage_unit_name)),
        _cap_unit(other._cap_unit),
        _resistance_unit(other._resistance_unit),
        _time_unit(other._time_unit),
        _power_unit_mw_scale(other._power_unit_mw_scale),
        _has_cap_unit(other._has_cap_unit),
        _has_time_unit(other._has_time_unit),
        _default_operating_conditions(std::move(other._default_operating_conditions)),
        _default_wire_load(std::move(other._default_wire_load)),
        _nom_process(other._nom_process),
        _nom_voltage(other._nom_voltage),
        _voltage_map(std::move(other._voltage_map)),
        _nom_temperature(other._nom_temperature)
  {
  }

  LibLibrary& operator=(LibLibrary&& rhs) noexcept
  {
    _lib_name = std::move(rhs._lib_name);
    _declared_cell_names = std::move(rhs._declared_cell_names);
    _cells = std::move(rhs._cells);
    _comment = std::move(rhs._comment);
    _simulation = rhs._simulation;
    _library_features = std::move(rhs._library_features);
    _leakage_power_unit = std::move(rhs._leakage_power_unit);
    _power_unit_mw_scale = rhs._power_unit_mw_scale;
    _current_unit_name = std::move(rhs._current_unit_name);
    _voltage_unit_name = std::move(rhs._voltage_unit_name);
    _cap_unit = rhs._cap_unit;
    _resistance_unit = rhs._resistance_unit;
    _time_unit = rhs._time_unit;
    _has_cap_unit = rhs._has_cap_unit;
    _has_time_unit = rhs._has_time_unit;
    _default_operating_conditions = std::move(rhs._default_operating_conditions);
    _default_wire_load = std::move(rhs._default_wire_load);
    _nom_process = rhs._nom_process;
    _nom_voltage = rhs._nom_voltage;
    _voltage_map = std::move(rhs._voltage_map);
    _nom_temperature = rhs._nom_temperature;

    return *this;
  }

  void addLibertyCell(std::unique_ptr<LibCell> lib_cell)
  {
    _str2cell[lib_cell->get_cell_name()] = lib_cell.get();
    _cells.emplace_back(std::move(lib_cell));
  }

  LibCell* findCell(const char* cell_name)
  {
    auto p = _str2cell.find(cell_name);
    if (p != _str2cell.end()) {
      return p->second;
    }
    return nullptr;
  }

  void addLutTemplate(std::unique_ptr<LibLutTableTemplate> lut_template)
  {
    _str2template[lut_template->get_template_name()] = lut_template.get();
    _lut_templates.emplace_back(std::move(lut_template));
  }

  LibLutTableTemplate* getLutTemplate(const char* template_name)
  {
    auto p = _str2template.find(template_name);
    if (p != _str2template.end()) {
      return p->second;
    }
    return nullptr;
  }

  void addLibType(std::unique_ptr<LibType> lib_type)
  {
    _str2type[lib_type->get_type_name()] = lib_type.get();
    _types.emplace_back(std::move(lib_type));
  }

  LibType* getLibType(const char* lib_type_name)
  {
    auto p = _str2type.find(lib_type_name);
    if (p != _str2type.end()) {
      return p->second;
    }
    return nullptr;
  }

  void addWireLoad(std::unique_ptr<LibWireLoad> wire_load)
  {
    _str2wireLoad[wire_load->get_wire_load_name()] = wire_load.get();
    _wire_loads.emplace_back(std::move(wire_load));
  }

  LibWireLoad* getWireLoad(const char* wire_load_name)
  {
    auto p = _str2wireLoad.find(wire_load_name);
    if (p != _str2wireLoad.end()) {
      return p->second;
    }
    return nullptr;
  }
  auto get_lib_name() { return _lib_name; }
  auto& get_wire_loads() { return _wire_loads; }

  void set_default_operating_conditions(const char* operating_conditions_name)
  {
    _default_operating_conditions = operating_conditions_name;
  }
  std::string get_default_operating_conditions() { return _default_operating_conditions; }

  void set_default_wire_load(const char* wire_load_name) { _default_wire_load = wire_load_name; }

  auto get_default_wire_load() { return _default_wire_load; }

  void set_comment(std::string comment) { _comment = std::move(comment); }
  const std::optional<std::string>& get_comment() const { return _comment; }

  void set_simulation(bool simulation) { _simulation = simulation; }
  const std::optional<bool>& get_simulation() const { return _simulation; }

  void add_library_feature(std::string feature)
  {
    if (!feature.empty()) {
      _library_features.emplace_back(std::move(feature));
    }
  }
  const std::vector<std::string>& get_library_features() const { return _library_features; }

  void set_leakage_power_unit(std::string leakage_power_unit) { _leakage_power_unit = std::move(leakage_power_unit); }
  const std::optional<std::string>& get_leakage_power_unit() const { return _leakage_power_unit; }

  void set_current_unit_name(std::string current_unit_name) { _current_unit_name = std::move(current_unit_name); }
  const std::optional<std::string>& get_current_unit_name() const { return _current_unit_name; }

  void set_voltage_unit_name(std::string voltage_unit_name) { _voltage_unit_name = std::move(voltage_unit_name); }
  const std::optional<std::string>& get_voltage_unit_name() const { return _voltage_unit_name; }
  double get_voltage_unit_v_scale() const;
  double get_internal_energy_pj_scale() const;

  void set_cap_unit(CapacitiveUnit cap_unit)
  {
    _cap_unit = cap_unit;
    _has_cap_unit = true;
  }
  CapacitiveUnit get_cap_unit() { return _cap_unit; }
  bool has_cap_unit() const { return _has_cap_unit; }

  void set_resistance_unit(ResistanceUnit resistance_unit) { _resistance_unit = resistance_unit; }
  auto get_resistance_unit() { return _resistance_unit; }

  void set_time_unit(TimeUnit time_unit)
  {
    _time_unit = time_unit;
    _has_time_unit = true;
  }
  auto get_time_unit() { return _time_unit; }
  bool has_time_unit() const { return _has_time_unit; }
  double convert_time_unit_to_ns(double src_value)
  {
    if (get_time_unit() == TimeUnit::kNS) {
      return src_value;
    } else if (get_time_unit() == TimeUnit::kPS) {
      return src_value * 1e-3;
    } else if (get_time_unit() == TimeUnit::kFS) {
      return src_value * 1e-6;
    }
    return 0.0;
  }

  void set_power_unit_mw_scale(double power_unit_mw_scale) { _power_unit_mw_scale = power_unit_mw_scale; }
  double get_power_unit_mw_scale() const { return _power_unit_mw_scale; }
  double convert_power_unit_to_mw(double src_value) const { return src_value * _power_unit_mw_scale; }

  struct CellHeader
  {
    std::string footprint;
    std::string threshold_voltage_group;
    bool dont_use = false;
  };

  void registerCellName(std::string_view name) { _declared_cell_names.insert_or_assign(std::string(name), std::nullopt); }
  void registerCellHeader(std::string_view name, CellHeader header)
  {
    _declared_cell_names.insert_or_assign(std::string(name), std::move(header));
  }
  [[nodiscard]] bool declaresCell(const std::string& name) const { return _declared_cell_names.contains(name); }
  [[nodiscard]] const CellHeader* findCellHeader(const std::string& name) const
  {
    const auto found = _declared_cell_names.find(name);
    return found != _declared_cell_names.end() && found->second ? &*found->second : nullptr;
  }

  std::vector<std::unique_ptr<LibCell>>& get_cells() { return _cells; }
  auto& get_lut_templates() { return _lut_templates; }
  auto& get_types() { return _types; }

  void set_default_max_transition(double default_max_transition) { _default_max_transition = default_max_transition; }
  auto& get_default_max_transition() { return _default_max_transition; }

  void set_default_max_fanout(double default_max_fanout) { _default_max_fanout = default_max_fanout; }
  auto& get_default_max_fanout() { return _default_max_fanout; }

  void set_default_fanout_load(double default_fanout_load) { _default_fanout_load = default_fanout_load; }
  auto& get_default_fanout_load() { return _default_fanout_load; }

  void set_nom_voltage(double nom_voltage) { _nom_voltage = nom_voltage; }
  double get_nom_voltage() { return _nom_voltage; }
  std::map<std::string, double>& get_voltage_map() { return _voltage_map; }

  void set_nom_process(double nom_process) { _nom_process = nom_process; }
  const std::optional<double>& get_nom_process() const { return _nom_process; }

  void set_nom_temperature(double nom_temperature) { _nom_temperature = nom_temperature; }
  const std::optional<double>& get_nom_temperature() const { return _nom_temperature; }

  void set_slew_lower_threshold_pct_rise(double slew_lower_threshold_pct_rise)
  {
    // change to percent.
    _slew_lower_threshold_pct_rise = slew_lower_threshold_pct_rise / 100.0;
  }
  double get_slew_lower_threshold_pct_rise() { return _slew_lower_threshold_pct_rise; }

  void set_slew_upper_threshold_pct_rise(double slew_upper_threshold_pct_rise)
  {
    // change to percent.
    _slew_upper_threshold_pct_rise = slew_upper_threshold_pct_rise / 100.0;
  }
  double get_slew_upper_threshold_pct_rise() { return _slew_upper_threshold_pct_rise; }

  void set_slew_lower_threshold_pct_fall(double slew_lower_threshold_pct_fall)
  {
    // change to percent.
    _slew_lower_threshold_pct_fall = slew_lower_threshold_pct_fall / 100.0;
  }
  double get_slew_lower_threshold_pct_fall() { return _slew_lower_threshold_pct_fall; }

  void set_slew_upper_threshold_pct_fall(double slew_upper_threshold_pct_fall)
  {
    // change to percent.
    _slew_upper_threshold_pct_fall = slew_upper_threshold_pct_fall / 100.0;
  }
  double get_slew_upper_threshold_pct_fall() { return _slew_upper_threshold_pct_fall; }

  void set_input_threshold_pct_rise(double input_threshold_pct_rise)
  {
    // change to percent.
    _input_threshold_pct_rise = input_threshold_pct_rise / 100.0;
  }
  double get_input_threshold_pct_rise() { return _input_threshold_pct_rise; }

  void set_output_threshold_pct_rise(double output_threshold_pct_rise)
  {
    // change to percent.
    _output_threshold_pct_rise = output_threshold_pct_rise / 100.0;
  }
  double get_output_threshold_pct_rise() { return _output_threshold_pct_rise; }

  void set_input_threshold_pct_fall(double input_threshold_pct_fall) { _input_threshold_pct_fall = input_threshold_pct_fall / 100.0; }
  double get_input_threshold_pct_fall() { return _input_threshold_pct_fall; }

  void set_output_threshold_pct_fall(double output_threshold_pct_fall)
  {
    // change to percent.
    _output_threshold_pct_fall = output_threshold_pct_fall / 100.0;
  }
  double get_output_threshold_pct_fall() { return _output_threshold_pct_fall; }

  void set_slew_derate_from_library(double slew_derate_from_library) { _slew_derate_from_library = slew_derate_from_library; }
  double get_slew_derate_from_library() { return _slew_derate_from_library; }

  void printLibertyLibrary(const char* lib_file_name);
  void printLibertyLibraryJson(const char* json_file_name);

 private:
  std::string _lib_name;
  std::map<std::string, std::optional<CellHeader>> _declared_cell_names;
  std::vector<std::unique_ptr<LibCell>> _cells;  //!< The liberty cell, perserve the cell read order.
  std::map<std::string, LibCell*> _str2cell;

  std::vector<std::unique_ptr<LibLutTableTemplate>> _lut_templates;  //!< The timing table lut template, preserve the
                                                                     //!< template order.

  std::map<std::string, LibLutTableTemplate*> _str2template;

  std::vector<std::unique_ptr<LibWireLoad>> _wire_loads;  //!< The wire load models.
  std::map<std::string, LibWireLoad*> _str2wireLoad;

  std::vector<std::unique_ptr<LibType>> _types;  //!< The lib type

  std::map<std::string, LibType*> _str2type;

  std::optional<std::string> _comment;
  std::optional<bool> _simulation;
  std::vector<std::string> _library_features;
  std::optional<std::string> _leakage_power_unit;
  std::optional<std::string> _current_unit_name;
  std::optional<std::string> _voltage_unit_name;

  CapacitiveUnit _cap_unit = CapacitiveUnit::kFF;
  ResistanceUnit _resistance_unit = ResistanceUnit::kkOHM;
  TimeUnit _time_unit = TimeUnit::kNS;
  double _power_unit_mw_scale = 1.0;
  bool _has_cap_unit = false;
  bool _has_time_unit = false;

  std::optional<double> _default_max_transition;
  std::optional<double> _default_max_fanout;
  std::optional<double> _default_fanout_load;

  std::string _default_operating_conditions;
  std::string _default_wire_load;

  std::optional<double> _nom_process;
  double _nom_voltage = 0.0;  //!< The library nominal voltage
  std::map<std::string, double> _voltage_map;
  std::optional<double> _nom_temperature;

  /// @brief slew threshold
  double _slew_lower_threshold_pct_rise = 0.3;
  double _slew_upper_threshold_pct_rise = 0.7;

  double _slew_lower_threshold_pct_fall = 0.3;
  double _slew_upper_threshold_pct_fall = 0.7;

  /// @brief delay threshold
  double _input_threshold_pct_rise = 0.5;
  double _output_threshold_pct_rise = 0.5;

  double _input_threshold_pct_fall = 0.5;
  double _output_threshold_pct_fall = 0.5;

  // specify how the transition times found in
  // the library need to be derated to match the transition times between the
  // characterization trip points.
  double _slew_derate_from_library = 1.0;

  FORBIDDEN_COPY(LibLibrary);
};

/**
 * @brief usage:
 * LibLibrary* lib;
 * LibCell* cell;
 * FOREACH_LIB_CELL(lib, cell)
 * {
 *    do_something_for_cell();
 * }
 *
 */
#define FOREACH_LIB_CELL(lib, cell)                                                     \
  for (std::vector<std::unique_ptr<LibCell>>::iterator iter = lib->get_cells().begin(); \
       iter != lib->get_cells().end() ? cell = (iter++->get()), true : false;)

/**
 * @brief The base class of liberty attribute value.
 * It would be string or float.
 *
 */
class LibAttrValue
{
 public:
  LibAttrValue() = default;
  virtual ~LibAttrValue() = default;

  virtual unsigned isString() { return 0; }
  virtual unsigned isFloat() { return 0; }

  virtual double getFloatValue()
  {
    ECCLOG.error(ecc::Loc::current(), "This is unknown value.");
    return 0.0;
  }
  virtual const char* getStringValue()
  {
    ECCLOG.error(ecc::Loc::current(), "This is unknown value.");
    return nullptr;
  }
};

/**
 * @brief The liberty float value.
 *
 */
class LibFloatValue : public LibAttrValue
{
 public:
  explicit LibFloatValue(double val) : LibAttrValue(), _val(val) {}
  ~LibFloatValue() override = default;

  unsigned isFloat() override { return 1; }
  double getFloatValue() override { return _val; }

 private:
  double _val;
};

/**
 * @brief The liberty string value.
 *
 */
class LibStrValue : public LibAttrValue
{
 public:
  explicit LibStrValue(const char* val) : _val(val) {}
  ~LibStrValue() override = default;

  unsigned isString() override { return 1; }
  const char* getStringValue() override { return _val.c_str(); }

 private:
  std::string _val;
};

/**
 * @brief The library builder from the liberty to the sta analysis lib.
 *
 */
class LibBuilder
{
 public:
  enum class ArcAttributeOwner
  {
    kNone,
    kTiming,
    kInternalPower,
    kLeakagePower,
  };
  explicit LibBuilder(const char* lib_name) : _lib(std::make_unique<LibLibrary>(lib_name)) {}
  ~LibBuilder() = default;

  LibLibrary* get_lib() { return _lib.get(); }
  std::unique_ptr<LibLibrary> takeLib() { return std::move(_lib); }

  void set_obj(LibObject* obj) { _obj = obj; }
  LibObject* get_obj() { return _obj; }

  void set_cell(LibCell* cell) { _obj = _cell = cell; }
  LibCell* get_cell() { return _cell; }

  void set_leakage_power(LibLeakagePower* leakage_power) { _obj = _leakage_power = leakage_power; }
  LibLeakagePower* get_leakage_power() { return _leakage_power; }

  void set_port(LibPort* port) { _obj = _port = port; }
  LibPort* get_port() { return _port; }

  void set_port_bus(LibPortBus* port) { _obj = _port = _port_bus = port; }
  LibPortBus* get_port_bus() { return _port_bus; }

  void set_arc(LibArc* arc) { _obj = _arc = arc; }
  LibArc* get_arc() { return _arc; }

  void set_power_arc(LibPowerArc* power_arc) { _obj = _power_arc = power_arc; }
  LibPowerArc* get_power_arc() { return _power_arc; }

  void set_table_model(LibTableModel* table_model) { _obj = _table_model = table_model; }
  LibTableModel* get_table_model() { return _table_model; }

  void set_table(LibTable* table) { _obj = _table = table; }
  LibTable* get_table() { return _table; }

  void set_current_table(LibCCSTable* table)
  {
    //@note pay attention to the obj and current table is not the same.
    // for we need get current table every time we parsed the vector.
    _current_table = table;
  }
  LibCCSTable* get_current_table() { return _current_table; }
  auto exchange_arc_attribute_owner(ArcAttributeOwner owner) -> ArcAttributeOwner { return std::exchange(_arc_attribute_owner, owner); }
  auto get_arc_attribute_owner() const -> ArcAttributeOwner { return _arc_attribute_owner; }

 private:
  std::unique_ptr<LibLibrary> _lib;  //!< The current lib.

  LibObject* _obj = nullptr;                  //< The current library obj except the object below.
  LibCell* _cell = nullptr;                   //!< The parsed cell.
  LibLeakagePower* _leakage_power = nullptr;  //!< The parsed leakage power.
  LibPort* _port = nullptr;                   //!< The parsed port.
  LibPortBus* _port_bus = nullptr;            //!< The parsed port bus.
  LibArc* _arc = nullptr;                     //!< The parsed timing arc.
  LibPowerArc* _power_arc = nullptr;          //!< The parsed power arc.
  LibTableModel* _table_model = nullptr;      //!< The parsed table model.
  LibTable* _table = nullptr;                 //!< The parsed table.
  LibCCSTable* _current_table = nullptr;      //!< The parsed current table.
  ArcAttributeOwner _arc_attribute_owner = ArcAttributeOwner::kNone;
  FORBIDDEN_COPY(LibBuilder);
};

/**
 * @brief This is the top interface class for liberty module.
 *
 */
class Lib
{
 public:
  Lib() = default;
  ~Lib() = default;

  static void setSilentOutput(bool silent_output) { _silent_output.store(silent_output, std::memory_order_relaxed); }
  static bool isSilentOutput() { return _silent_output.load(std::memory_order_relaxed); }

  LibertyReader loadLibertyWithCppParser(const char* file_name);

 private:
  static std::atomic_bool _silent_output;

  FORBIDDEN_COPY(Lib);
};

}  // namespace idb

// SPDX-License-Identifier: MulanPSL-2.0
#include "InstancePowerReader.hpp"

#include <locale.h>

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "GzipStream.h"

namespace iemir {
namespace {

bool isGzipInput(const std::string& file_path)
{
  if (file_path.ends_with(".gz")) {
    return true;
  }
  std::ifstream probe(file_path, std::ios::binary);
  unsigned char magic[2] = {0, 0};
  return probe.read(reinterpret_cast<char*>(magic), 2).gcount() == 2 && magic[0] == 0x1f && magic[1] == 0x8b;
}

std::string trim(const std::string& text)
{
  std::size_t begin = 0;
  while (begin < text.size() && std::isspace(static_cast<unsigned char>(text[begin]))) {
    ++begin;
  }
  std::size_t end = text.size();
  while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
    --end;
  }
  return text.substr(begin, end - begin);
}

std::vector<std::string> splitTab(const std::string& line)
{
  std::vector<std::string> result;
  std::istringstream stream(line);
  std::string token;
  while (std::getline(stream, token, '\t')) {
    result.push_back(token);
  }
  if (!line.empty() && line.back() == '\t') {
    result.emplace_back();
  }
  return result;
}

double parseNonnegative(const std::string& text, const std::string& field, std::size_t line_number)
{
  double value = 0.0;
  auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error == std::errc::result_out_of_range && end == text.data() + text.size() && !text.empty() && text.front() != '-') {
    // GCC 11 libstdc++ returns result_out_of_range for representable subnormals (PR 103911).
    static const locale_t c_locale = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    char* parsed = nullptr;
    const double fallback = c_locale ? strtod_l(text.c_str(), &parsed, c_locale) : std::strtod(text.c_str(), &parsed);
    if (parsed == text.c_str() + text.size() && std::isfinite(fallback) && fallback > 0.0) {
      value = fallback;
      error = std::errc{};
    }
  }
  if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value) || value < 0.0) {
    throw std::runtime_error("Invalid " + field + " at line " + std::to_string(line_number) + ": " + text);
  }
  return value;
}

bool skipLine(std::string& line)
{
  if (!line.empty() && line.back() == '\r') {
    line.pop_back();
  }
  const auto first = line.find_first_not_of(" \t");
  return first == std::string::npos || line[first] == '#';
}

// Unified line reader over plain TSV or gzipped TSV with consistent error handling.
class LineSource
{
 public:
  explicit LineSource(std::string path) : _file_path(std::move(path)), _gzip(isGzipInput(_file_path))
  {
    if (_gzip) {
      _gzip_input = std::make_unique<ecc::BufferedGzipInput>(_file_path);
      if (!_gzip_input->is_open()) {
        throw std::runtime_error("Cannot open power dataset " + _file_path);
      }
    } else {
      _plain_input.open(_file_path, std::ios::binary);
      if (!_plain_input) {
        throw std::runtime_error("Cannot open power dataset " + _file_path);
      }
    }
  }

  bool isGzip() const { return _gzip; }
  std::size_t lineNumber() const { return _line_number; }

  void seekPlain(std::streamoff offset, std::size_t prior_line_number)
  {
    if (!_plain_input.seekg(offset)) {
      throw std::runtime_error("Cannot seek in power dataset " + _file_path);
    }
    _next_offset = offset;
    _line_number = prior_line_number;
  }

  bool readLine(std::string& line, std::streamoff* out_offset = nullptr)
  {
    if (_gzip) {
      bool ok = false;
      const bool got = _gzip_input->getline(line, ok);
      if (!ok) {
        throw std::runtime_error("Failed to read power dataset " + _file_path);
      }
      if (got) {
        ++_line_number;
        if (out_offset != nullptr) {
          *out_offset = -1;
        }
      }
      return got;
    }
    const std::streamoff offset = _next_offset;
    if (!std::getline(_plain_input, line)) {
      if (_plain_input.bad()) {
        throw std::runtime_error("Failed to read power dataset " + _file_path);
      }
      return false;
    }
    _next_offset += static_cast<std::streamoff>(line.size()) + 1;
    ++_line_number;
    if (out_offset != nullptr) {
      *out_offset = offset;
    }
    return true;
  }

  void advanceToLine(std::size_t target_line_number)
  {
    std::string line;
    while (_line_number + 1 < target_line_number) {
      if (!readLine(line)) {
        throw std::runtime_error("Truncated power dataset " + _file_path);
      }
    }
  }

  void finishExhaustedStream()
  {
    if (_finished) {
      return;
    }
    std::string trailing;
    while (readLine(trailing)) {
      if (!skipLine(trailing)) {
        throw std::runtime_error("Unexpected trailing data in power dataset " + _file_path);
      }
    }
    if (_gzip && !_gzip_input->finish()) {
      throw std::runtime_error("Failed to read power dataset " + _file_path);
    }
    _finished = true;
  }

  void finishReadAll()
  {
    if (_gzip && !_gzip_input->finish()) {
      throw std::runtime_error("Failed to read power dataset " + _file_path);
    }
    _finished = true;
  }

 private:
  std::string _file_path;
  bool _gzip = false;
  std::ifstream _plain_input;
  std::unique_ptr<ecc::BufferedGzipInput> _gzip_input;
  std::streamoff _next_offset = 0;
  std::size_t _line_number = 0;
  bool _finished = false;
};

InstancePowerWindow parseWindow(const std::vector<std::string>& fields, ecc::PowerMode mode, std::size_t number,
                                std::streamoff offset)
{
  if (fields.size() != 10) {
    throw std::runtime_error("Expected ten power columns at line " + std::to_string(number));
  }
  std::size_t index = 0;
  const auto& id = fields[0];
  const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), index);
  if (error != std::errc{} || end != id.data() + id.size() || (mode == ecc::PowerMode::kAverage && index != 0)) {
    throw std::runtime_error("Invalid window_index at line " + std::to_string(number));
  }
  if (mode == ecc::PowerMode::kAverage && fields[1].empty() && fields[2].empty()) {
    return {mode, index, 0.0, 0.0, offset, number, 0};
  }
  const double begin = parseNonnegative(fields[1], "begin_time_ns", number);
  const double finish = parseNonnegative(fields[2], "end_time_ns", number);
  if (begin >= finish) {
    throw std::runtime_error("Invalid window bounds at line " + std::to_string(number));
  }
  return {mode, index, begin, finish, offset, number, 0};
}

InstancePowerRecord parseRow(const std::string& current, std::size_t number, const InstancePowerWindow& window,
                             const std::map<std::string, std::string>& supply_ground_pins,
                             std::map<std::string, std::set<std::string>>& instance_pins)
{
  const auto fields = splitTab(current);
  const auto actual = parseWindow(fields, window.mode, number, 0);
  if (actual.index != window.index || actual.begin_ns != window.begin_ns || actual.end_ns != window.end_ns) {
    throw std::runtime_error("Power dataset changed at line " + std::to_string(number));
  }
  InstancePowerRecord record;
  record.instance_name = trim(fields[3]);
  record.power_pin = trim(fields[4]);
  record.ground_pin = trim(fields[5]);
  if (record.instance_name.empty()) {
    throw std::runtime_error("Empty instance name at line " + std::to_string(number));
  }
  if (!record.power_pin.empty() && record.ground_pin.empty()) {
    if (auto ground = supply_ground_pins.find(record.power_pin); ground != supply_ground_pins.end()) {
      record.ground_pin = ground->second;
    }
  }
  if (!record.ground_pin.empty() && (record.power_pin.empty() || record.power_pin == record.ground_pin)) {
    throw std::runtime_error("Invalid power/ground pin pair at line " + std::to_string(number));
  }
  auto& pins = instance_pins[record.instance_name];
  if ((!pins.empty() && (record.power_pin.empty() || pins.contains(""))) || !pins.insert(record.power_pin).second) {
    throw std::runtime_error("Duplicate or mixed generic/per-supply power for instance " + record.instance_name);
  }
  record.voltage = parseNonnegative(fields[6], "voltage_v", number);
  record.internal_power = parseNonnegative(fields[7], "internal_power_w", number);
  record.switching_power = parseNonnegative(fields[8], "switching_power_w", number);
  record.leakage_power = parseNonnegative(fields[9], "leakage_power_w", number);
  if (record.voltage <= 0.0 || !std::isfinite(record.averageCurrent())) {
    throw std::runtime_error("Invalid voltage or derived current at line " + std::to_string(number));
  }
  if (!record.power_pin.empty() && record.ground_pin.empty() && record.averageCurrent() != 0.0) {
    throw std::runtime_error("Missing return ground for " + record.instance_name + "/" + record.power_pin
                             + ". Provide supply_ground_pins.");
  }
  return record;
}

std::vector<InstancePowerRecord> readWindowRows(LineSource& source, const std::string& file_path,
                                                const InstancePowerWindow& window,
                                                const std::map<std::string, std::string>& supply_ground_pins)
{
  std::vector<InstancePowerRecord> records;
  records.reserve(window.row_count);
  std::map<std::string, std::set<std::string>> instance_pins;
  std::string line;
  while (records.size() < window.row_count && source.readLine(line)) {
    if (skipLine(line)) {
      continue;
    }
    records.push_back(parseRow(line, source.lineNumber(), window, supply_ground_pins, instance_pins));
  }
  if (records.size() != window.row_count) {
    throw std::runtime_error("Truncated power dataset " + file_path);
  }
  return records;
}

}  // namespace

void validateSupplyGroundPins(const std::map<std::string, std::string>& supply_ground_pins)
{
  for (const auto& [power, ground] : supply_ground_pins) {
    if (power.empty() || ground.empty() || power == ground) {
      throw std::invalid_argument("supply_ground_pins requires distinct, nonempty power/ground pin names");
    }
  }
}

struct InstancePowerStream::Impl
{
  std::string file_path;
  std::vector<InstancePowerWindow> windows;
  std::map<std::string, std::string> supply_ground_pins;
  std::size_t next_index = 0;
  LineSource source;

  Impl(std::string path, std::vector<InstancePowerWindow> index_windows, std::map<std::string, std::string> returns)
      : file_path(std::move(path)),
        windows(std::move(index_windows)),
        supply_ground_pins(std::move(returns)),
        source(file_path)
  {
    validateSupplyGroundPins(supply_ground_pins);
  }
};

InstancePowerStream::InstancePowerStream(const std::string& file_path, std::vector<InstancePowerWindow> windows,
                                         std::map<std::string, std::string> supply_ground_pins)
    : _impl(std::make_unique<Impl>(file_path, std::move(windows), std::move(supply_ground_pins)))
{
}

InstancePowerStream::~InstancePowerStream() = default;
InstancePowerStream::InstancePowerStream(InstancePowerStream&&) noexcept = default;
InstancePowerStream& InstancePowerStream::operator=(InstancePowerStream&&) noexcept = default;

std::size_t InstancePowerStream::windowCount() const
{
  return _impl->windows.size();
}

const std::vector<InstancePowerWindow>& InstancePowerStream::windows() const
{
  return _impl->windows;
}

bool InstancePowerStream::hasNext() const
{
  return _impl->next_index < _impl->windows.size();
}

std::vector<InstancePowerRecord> InstancePowerStream::readNext(InstancePowerWindow* out_window)
{
  if (!hasNext()) {
    throw std::out_of_range("No remaining power windows in stream");
  }
  const auto& window = _impl->windows[_impl->next_index];
  if (out_window != nullptr) {
    *out_window = window;
  }

  _impl->source.advanceToLine(window.line_number);
  auto records = readWindowRows(_impl->source, _impl->file_path, window, _impl->supply_ground_pins);
  ++_impl->next_index;
  if (_impl->next_index == _impl->windows.size()) {
    _impl->source.finishExhaustedStream();
  }
  return records;
}

std::vector<InstancePowerWindow> InstancePowerReader::readWindowIndex(const std::string& file_path)
{
  std::vector<InstancePowerWindow> windows;
  std::optional<ecc::PowerMode> mode;
  bool header = false;
  std::string prefix;

  LineSource source(file_path);
  std::string line;
  std::streamoff offset = -1;
  while (source.readLine(line, &offset)) {
    const std::size_t number = source.lineNumber();
    if (skipLine(line)) {
      if (line.starts_with("# mode=")) {
        if (mode || header) {
          throw std::runtime_error("Duplicate power mode in " + file_path);
        }
        try {
          mode = ecc::parsePowerMode(line.substr(7));
        } catch (const std::invalid_argument& error) {
          throw std::runtime_error("Invalid power mode in " + file_path + ": " + error.what());
        }
      }
      continue;
    }
    if (!header) {
      if (!mode || line != ecc::kPowerColumns) {
        throw std::runtime_error("Expected power mode and ten-column dataset header in " + file_path);
      }
      header = true;
      continue;
    }
    // All rows in a producer window share the exact same time prefix.
    if (prefix.empty() || !line.starts_with(prefix)) {
      const auto fields = splitTab(line);
      auto window = parseWindow(fields, *mode, number, offset);
      if (windows.empty() || window.index != windows.back().index) {
        if (window.index != windows.size() || (!windows.empty() && window.begin_ns != windows.back().end_ns)) {
          throw std::runtime_error("Non-contiguous power windows at line " + std::to_string(number));
        }
        windows.push_back(window);
      } else if (window.begin_ns != windows.back().begin_ns || window.end_ns != windows.back().end_ns) {
        throw std::runtime_error("Inconsistent time bounds in power window " + std::to_string(window.index));
      }
      prefix = fields[0] + '\t' + fields[1] + '\t' + fields[2] + '\t';
    }
    ++windows.back().row_count;
  }
  source.finishReadAll();

  if (windows.empty()) {
    throw std::runtime_error("Empty or unreadable power dataset " + file_path);
  }
  for (const auto& window : windows) {
    if (window.row_count != windows.front().row_count) {
      throw std::runtime_error("Power window " + std::to_string(window.index) + " has a different row count");
    }
  }
  return windows;
}

std::vector<InstancePowerRecord> InstancePowerReader::read(const std::string& file_path, const InstancePowerWindow& window,
                                                           const std::map<std::string, std::string>& supply_ground_pins)
{
  validateSupplyGroundPins(supply_ground_pins);
  LineSource source(file_path);
  if (window.offset >= 0 && !source.isGzip()) {
    source.seekPlain(window.offset, window.line_number - 1);
  } else {
    source.advanceToLine(window.line_number);
  }
  return readWindowRows(source, file_path, window, supply_ground_pins);
}

InstancePowerStream InstancePowerReader::openStream(const std::string& file_path, const std::vector<InstancePowerWindow>& windows,
                                                    const std::map<std::string, std::string>& supply_ground_pins)
{
  return InstancePowerStream(file_path, windows, supply_ground_pins);
}

}  // namespace iemir

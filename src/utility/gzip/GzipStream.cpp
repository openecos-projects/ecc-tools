#include "GzipStream.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>
#include <utility>

namespace ecc {
namespace {
constexpr unsigned kGzipBufferSize = 256 * 1024;
}

BufferedGzipInput::BufferedGzipInput(const std::filesystem::path& path)
{
  const bool require_gzip = path.native().ends_with(".gz");
  _file = gzopen(path.c_str(), "rb");
  if (_file && (gzbuffer(_file, kGzipBufferSize) != 0 || (require_gzip && gzdirect(_file)))) {
    gzclose(std::exchange(_file, nullptr));
  }
}

BufferedGzipInput::~BufferedGzipInput()
{
  if (_file)
    gzclose(_file);
}

size_t BufferedGzipInput::read(char* buf, size_t cap, bool& ok)
{
  ok = _file && !_failed;
  if (!ok || cap == 0)
    return 0;
  if (_begin < _end) {
    const size_t count = std::min(cap, _end - _begin);
    std::memcpy(buf, _buffer.data() + _begin, count);
    _begin += count;
    return count;
  }
  const int count = gzread(_file, buf, static_cast<unsigned>(std::min<size_t>(cap, INT_MAX)));
  int error = Z_OK;
  gzerror(_file, &error);
  _failed = count < 0 || error != Z_OK || (count == 0 && !gzeof(_file));
  ok = !_failed;
  return ok ? static_cast<size_t>(count) : 0;
}

bool BufferedGzipInput::getline(std::string& line, bool& ok)
{
  line.clear();
  ok = _file && !_failed;
  while (ok) {
    if (_begin == _end) {
      _end = read(_buffer.data(), _buffer.size(), ok);
      _begin = 0;
      if (!_end) {
        if (!ok || line.empty())
          return false;
        break;
      }
    }
    const char* start = _buffer.data() + _begin;
    const auto* newline = static_cast<const char*>(std::memchr(start, '\n', _end - _begin));
    const size_t count = newline ? newline - start : _end - _begin;
    line.append(start, count);
    _begin += count;
    if (newline) {
      ++_begin;
      break;
    }
  }
  if (!line.empty() && line.back() == '\r')
    line.pop_back();
  return ok;
}

bool BufferedGzipInput::finish()
{
  if (!_file)
    return false;
  int error = Z_OK;
  gzerror(_file, &error);
  const bool complete = !_failed && _begin == _end && gzeof(_file) && error == Z_OK;
  return gzclose(std::exchange(_file, nullptr)) == Z_OK && complete;
}

AtomicOutputPath::AtomicOutputPath(const std::filesystem::path& path) : _path(path)
{
  static std::atomic<unsigned long> sequence{0};
  _temporary = path.string() + ".tmp." + std::to_string(getpid()) + "." + std::to_string(sequence.fetch_add(1));
}

AtomicOutputPath::~AtomicOutputPath()
{
  if (!_temporary.empty()) {
    std::error_code ec;
    std::filesystem::remove(_temporary, ec);
  }
}

bool AtomicOutputPath::publish()
{
  std::error_code ec;
  std::filesystem::rename(_temporary, _path, ec);
  if (ec)
    return false;
  _temporary.clear();
  return true;
}

GzipOutputStream::Buffer::Buffer(const std::filesystem::path& path) : _file(gzopen(path.c_str(), "wb1"))
{
  if (_file && gzbuffer(_file, kGzipBufferSize) != 0)
    gzclose(std::exchange(_file, nullptr));
  if (_file)
    setp(_buffer.data(), _buffer.data() + _buffer.size());
}

GzipOutputStream::Buffer::~Buffer()
{
  if (_file)
    gzclose(_file);
}

int GzipOutputStream::Buffer::sync()
{
  if (!_file)
    return -1;
  const int size = static_cast<int>(pptr() - pbase());
  if (size && gzwrite(_file, pbase(), size) != size) {
    // Never retry a partially written block during close.
    setp(nullptr, nullptr);
    gzclose(std::exchange(_file, nullptr));
    return -1;
  }
  pbump(-size);
  return 0;
}

GzipOutputStream::Buffer::int_type GzipOutputStream::Buffer::overflow(int_type ch)
{
  if (sync() != 0)
    return traits_type::eof();
  if (!traits_type::eq_int_type(ch, traits_type::eof()))
    sputc(traits_type::to_char_type(ch));
  return traits_type::not_eof(ch);
}

bool GzipOutputStream::Buffer::close()
{
  if (sync() != 0)
    return false;
  setp(nullptr, nullptr);
  return gzclose(std::exchange(_file, nullptr)) == Z_OK;
}

GzipOutputStream::GzipOutputStream(const std::filesystem::path& path) : std::ostream(nullptr), _output(path), _buffer(_output.temporary())
{
  rdbuf(&_buffer);
  if (!_buffer.is_open())
    setstate(badbit);
}

bool GzipOutputStream::finish()
{
  return _buffer.close() && good() && _output.publish();
}

}  // namespace ecc

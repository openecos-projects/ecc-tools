#pragma once

#include <zlib.h>

#include <array>
#include <filesystem>
#include <ostream>
#include <string>

namespace ecc {

class BufferedGzipInput
{
 public:
  explicit BufferedGzipInput(const std::filesystem::path& path);
  ~BufferedGzipInput();
  BufferedGzipInput(const BufferedGzipInput&) = delete;
  BufferedGzipInput& operator=(const BufferedGzipInput&) = delete;

  bool is_open() const { return _file != nullptr; }
  size_t read(char* buf, size_t cap, bool& ok);
  bool getline(std::string& line, bool& ok);
  // Call after consuming the stream. EOF alone does not validate the gzip trailer.
  bool finish();

 private:
  gzFile _file = nullptr;
  std::array<char, 32768> _buffer;
  size_t _begin = 0;
  size_t _end = 0;
  bool _failed = false;
};

class AtomicOutputPath
{
 public:
  explicit AtomicOutputPath(const std::filesystem::path& path);
  ~AtomicOutputPath();
  AtomicOutputPath(const AtomicOutputPath&) = delete;
  AtomicOutputPath& operator=(const AtomicOutputPath&) = delete;
  const std::filesystem::path& temporary() const { return _temporary; }
  bool publish();

 private:
  std::filesystem::path _path;
  std::filesystem::path _temporary;
};

class GzipOutputStream : public std::ostream
{
 public:
  explicit GzipOutputStream(const std::filesystem::path& path);
  bool finish();

 private:
  class Buffer : public std::streambuf
  {
   public:
    explicit Buffer(const std::filesystem::path& path);
    ~Buffer() override;
    bool is_open() const { return _file != nullptr; }
    bool close();

   private:
    int sync() override;
    int_type overflow(int_type ch) override;
    gzFile _file = nullptr;
    std::array<char, 32768> _buffer;
  };

  AtomicOutputPath _output;
  Buffer _buffer;
};

}  // namespace ecc

#pragma once

#include <filesystem>
#include <set>
#include <string_view>

namespace iemir {

inline void removeStaleDisplays(const std::filesystem::path& directory, std::string_view prefix, const std::set<std::filesystem::path>& published)
{
  for (const auto& entry : std::filesystem::directory_iterator(directory)) {
    const auto filename = entry.path().filename();
    if (filename.string().starts_with(prefix) && filename.extension() == ".gdisplay" && entry.is_regular_file() && !published.contains(filename)) {
      std::filesystem::remove(entry.path());
    }
  }
}

}  // namespace iemir

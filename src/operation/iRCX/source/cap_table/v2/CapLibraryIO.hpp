// ***************************************************************************************
// Copyright (c) 2023-2025 Peng Cheng Laboratory
// Copyright (c) 2023-2025 Institute of Computing Technology, Chinese Academy of Sciences
// Copyright (c) 2023-2025 Beijing Institute of Open Source Chip
//
// iEDA is licensed under Mulan PSL v2.
// You can use this software according to the terms and conditions of the Mulan PSL v2.
// You may obtain a copy of the License at:
// http://license.coscl.org.cn/MulanPSL2
//
// THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
// EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
// MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
// See the Mulan PSL v2 for more details.
// ***************************************************************************************
#pragma once

#include <istream>
#include <ostream>
#include <string>

#include "CapLibrary.hpp"

namespace ircx::cap_v2 {

// Serialize a validated CapLibrary into portable little-endian binary format (with CRC32 footer).
void serializeCapLibrary(const CapLibrary& lib, std::ostream& out);

// Deserialize, verify CRC32 integrity checksum, validate schema, and build lookup indices.
// Automatically detects gzip-compressed streams (RFC 1952 magic 0x1f 0x8b).
CapLibrary deserializeCapLibrary(std::istream& in);

// Atomically write a CapLibrary to disk (optionally gzip-compressed).
void writeCapLibraryFile(const std::string& path, const CapLibrary& lib, bool compress = false);

// Read a CapLibrary from disk (transparently supports uncompressed binary and gzip).
CapLibrary readCapLibraryFile(const std::string& path);

// Peek the first bytes of a file to check whether it is an IRCX_CAPTAB_V2 binary (raw or gzipped).
bool isCapLibraryV2File(const std::string& path);

}  // namespace ircx::cap_v2

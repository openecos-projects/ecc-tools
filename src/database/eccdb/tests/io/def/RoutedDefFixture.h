// SPDX-License-Identifier: MulanPSL-2.0
#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace eccdb::test {

inline constexpr auto kRoutedLef = R"(VERSION 5.8 ;
BUSBITCHARS "[]" ;
DIVIDERCHAR "/" ;
UNITS
 DATABASE MICRONS 1000 ;
END UNITS
LAYER M1
 TYPE ROUTING ;
 DIRECTION HORIZONTAL ;
 PITCH 0.2 ;
 WIDTH 0.1 ;
 SPACING 0.1 ;
END M1
LAYER V1
 TYPE CUT ;
 SPACING 0.05 ;
END V1
LAYER M2
 TYPE ROUTING ;
 DIRECTION VERTICAL ;
 PITCH 0.2 ;
 WIDTH 0.12 ;
 SPACING 0.1 ;
END M2
VIA V12 DEFAULT
 LAYER M1 ;
 RECT -0.04 -0.04 0.04 0.04 ;
 LAYER V1 ;
 RECT -0.02 -0.02 0.02 0.02 ;
 LAYER M2 ;
 RECT -0.05 -0.05 0.05 0.05 ;
END V12
SITE CORE
 CLASS CORE ;
 SIZE 1 BY 2 ;
 SYMMETRY Y ;
END CORE
MACRO INVX1
 CLASS CORE ;
 ORIGIN 0 0 ;
 SIZE 1 BY 2 ;
 SITE CORE ;
 PIN A
  DIRECTION INPUT ;
  PORT
   LAYER M1 ;
   RECT 0.1 0.2 0.3 0.4 ;
  END
 END A
 PIN Y
  DIRECTION OUTPUT ;
  PORT
   LAYER M2 ;
   RECT 0.6 1.2 0.8 1.4 ;
  END
 END Y
 OBS
  LAYER M1 ;
  RECT 0.5 0.5 0.9 1.9 ;
 END
END INVX1
END LIBRARY
)";

inline constexpr auto kRoutedDef = R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN top ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( 0 0 ) ( 6000 4000 ) ;
ROW row CORE 0 0 N DO 6 BY 1 STEP 1000 0 ;
COMPONENTS 1 ;
- x INVX1 + PLACED ( 1000 1000 ) FN ;
END COMPONENTS
PINS 1 ;
- IN + NET n + DIRECTION INPUT + USE SIGNAL
  + LAYER M1 ( -50 -50 ) ( 50 50 ) + FIXED ( 100 1200 ) N ;
END PINS
SPECIALNETS 1 ;
- VDD + USE POWER + ROUTED M1 200 + SHAPE STRIPE ( 200 800 ) ( 5500 800 ) ;
END SPECIALNETS
NETS 1 ;
- n ( PIN IN ) ( x A )
  + ROUTED M1 ( 100 1200 0 ) ( 1100 1200 ) V12
    NEW M2 ( 1100 1200 ) ( 1100 2050 )
    NEW M2 ( 1100 2050 ) RECT ( -70 -70 80 85 ) ;
END NETS
END DESIGN
)";

inline constexpr auto kLayerMap = R"(M1 drawing 81 1
M2 drawing 82 1
V1 drawing 91 1
M1 NET 81 7
M1 slot 81 8
CHIPBLK mark 127 1
)";

class TemporaryDirectory
{
 public:
  TemporaryDirectory()
  {
    auto path = (std::filesystem::current_path() / "wp06b2-fixture-XXXXXX").string();
    if (mkdtemp(path.data()) == nullptr)
      throw std::runtime_error("cannot create test directory");
    _path = std::move(path);
  }

  ~TemporaryDirectory()
  {
    std::error_code ignored;
    std::filesystem::remove_all(_path, ignored);
  }

  std::filesystem::path path(std::string_view name) const { return _path / name; }
  std::filesystem::path write(std::string_view name, std::string_view contents) const
  {
    auto output = path(name);
    std::ofstream stream(output, std::ios::binary);
    stream << contents;
    stream.close();
    if (!stream)
      throw std::runtime_error("cannot write fixture " + output.string());
    return output;
  }

 private:
  std::filesystem::path _path;
};

inline std::string read(const std::filesystem::path& path)
{
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("cannot read fixture " + path.string());
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

inline const std::filesystem::path kIcsRoot = "/tmp/ics55_v2_pdk_root";
inline const std::filesystem::path kGcdDef = "/tmp/wp01_gcd_ics55v2/gcd_proj/default/12_filler_ecc/output/gcd_filler.def.gz";

inline std::vector<std::filesystem::path> gcdLefs()
{
  return {
      kIcsRoot / "prtech/techLEF/N551P6M_ecos.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_HVT/lef/ICsprout55_9THVT_basic.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_LVT/lef/ICsprout55_9TLVT_basic.lef",
      kIcsRoot / "IP/STD_cell/ICsprout55_SC9T_BASIC_SVT/lef/ICsprout55_9TSVT_basic.lef",
  };
}

}  // namespace eccdb::test

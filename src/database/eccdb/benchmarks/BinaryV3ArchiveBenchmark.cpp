// SPDX-License-Identifier: MulanPSL-2.0

#include "BinaryV3BenchmarkSupport.h"

namespace {

void generateRoutedDef(const std::filesystem::path& path)
{
  std::ofstream output(path);
  constexpr int instances = 100'000;
  output << R"(VERSION 5.8 ;
DIVIDERCHAR "/" ;
BUSBITCHARS "[]" ;
DESIGN scaled ;
UNITS DISTANCE MICRONS 1000 ;
DIEAREA ( -500000 -500000 ) ( 750000 750000 ) ;
)";
  output << "COMPONENTS " << instances << " ;\n";
  for (int i = 0; i < instances; ++i) {
    output << "- u" << i << " INVX1 + PLACED ( " << i % 400 * 2400 - 460000 << ' '
           << i / 400 * 4800 - 470000 << " ) N ;\n";
  }
  output << "END COMPONENTS\nNETS " << instances << " ;\n";
  for (int i = 0; i < instances; ++i) {
    const auto x = i % 400 * 2400 - 460000;
    const auto y = i / 400 * 4800 - 470000;
    output << "- n" << i << " ( u" << i << " Y ) ( u" << (i + 1) % instances << " A ) + USE SIGNAL\n"
           << "  + ROUTED M1";
    for (int j = 0; j <= 5; ++j) {
      output << " ( " << x + (j / 2 + j % 2) * 450 << ' ' << y + j / 2 * 360 << " )";
    }
    output << " ;\n";
  }
  output << "END NETS\nEND DESIGN\n";
  output.close();
  if (!output) throw std::runtime_error("failed to generate scaled DEF");
}

}  // namespace

int main()
{
  try {
    eccdb::test::TemporaryDirectory temporary;
    const std::array lefs{temporary.write("tech.lef", eccdb::test::kRoutedLef)};
    const auto def = temporary.path("scaled.def");
    generateRoutedDef(def);
    eccdb::ChipSession session;
    eccdb::test::importLefDef(session, lefs, def);
    const auto& design = session.design();
    const auto stats = design.routingStorage().routingStatistics();
    if (stats.shapes.count != 500'000 || design.netlistStorage().instances().size() != 100'000) {
      throw std::runtime_error("unexpected scaled DEF counts");
    }
    eccdb::test::reportV3RoundTrip("synthetic-100k-500k", session, def, temporary);
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}

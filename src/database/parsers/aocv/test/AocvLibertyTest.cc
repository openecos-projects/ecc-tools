// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include "AocvParser.hh"
#include "Lib.hh"

TEST(AocvLibertyTest, SharesAnalysisModeAndTransition)
{
  eccdb::AocvObjectSpec spec;
  spec.set_analysis_mode("late");
  spec.set_trans_type("rise");

  eccdb::LibPort port("A");
  port.set_port_cap(spec.get_analysis_mode(), spec.get_trans_type(), 0.25);
  EXPECT_EQ(port.get_port_cap(eccdb::AnalysisMode::kMax, eccdb::TransType::kRise), 0.25);
}

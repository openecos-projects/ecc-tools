// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <map>
#include <memory>
#include <string>

#include "LibParserCpp.hh"

namespace {

using ExprPtr = std::unique_ptr<LibertyExpr, decltype(&liberty_free_expr)>;

ExprPtr parse(const std::string& text)
{
  eccdb::LibertyExprBuilder builder(text.c_str());
  builder.execute();
  return {builder.get_result_expr(), liberty_free_expr};
}

bool evaluate(LibertyExpr* expr, const std::map<std::string, bool>& values)
{
  const ExprPtr left(liberty_get_expr_left(expr), liberty_free_expr);
  const ExprPtr right(liberty_get_expr_right(expr), liberty_free_expr);
  const bool lhs = left && evaluate(left.get(), values);
  const bool rhs = right && evaluate(right.get(), values);
  switch (expr->op) {
    case kBuffer:
      return values.at(expr->port_name);
    case kNot:
      return !lhs;
    case kOr:
    case kPlus:
      return lhs || rhs;
    case kAnd:
    case kMult:
      return lhs && rhs;
    case kXor:
      return lhs != rhs;
    case kOne:
      return true;
    case kZero:
      return false;
  }
  return false;
}

// Both spellings must agree for every value of A, B, C and D.
void expectSame(const std::string& text, const std::string& parenthesized)
{
  const auto actual = parse(text);
  const auto expected = parse(parenthesized);
  ASSERT_NE(actual, nullptr) << text;
  ASSERT_NE(expected, nullptr) << parenthesized;
  for (unsigned bits = 0; bits < 16; ++bits) {
    const std::map<std::string, bool> values{
        {"A", (bits & 1U) != 0}, {"B", (bits & 2U) != 0}, {"C", (bits & 4U) != 0}, {"D", (bits & 8U) != 0}};
    EXPECT_EQ(evaluate(actual.get(), values), evaluate(expected.get(), values)) << text << " at " << bits;
  }
}

// Liberty: inversion first, then XOR, then AND, then OR.
TEST(LibertyExpressionTest, AndBindsTighterThanOr)
{
  expectSame("A&!B + !A&B", "(A&(!B)) + ((!A)&B)");
  expectSame("A&!C + B&C", "(A&(!C)) + (B&C)");
  expectSame("A*B | C*D", "(A*B) | (C*D)");
  expectSame("A + B&C + D", "(A + (B&C)) + D");
  expectSame("A B + C D", "(A&B) + (C&D)");
}

TEST(LibertyExpressionTest, XorBindsTighterThanAnd)
{
  expectSame("A&B^C", "A&(B^C)");
  expectSame("A^B&C", "(A^B)&C");
  expectSame("A B^C", "A&(B^C)");
  expectSame("A^B C + D", "((A^B)&C) + D");
}

TEST(LibertyExpressionTest, InversionBindsTightest)
{
  expectSame("!A^B", "(!A)^B");
  expectSame("A'&B + C'", "((!A)&B) + (!C)");
  expectSame("!(A&B + C)'", "(A&B) + C");
  expectSame("(A + B) C'", "(A + B)&(!C)");
}

}  // namespace

int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

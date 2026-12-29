// SPDX-License-Identifier: MulanPSL-2.0
#include <gtest/gtest.h>

#include <functional>
#include <map>
#include <string>
#include <vector>

#include "LibParserCpp.hh"

namespace liberty_test {
namespace {

bool evalExpr(LibertyExpr* expr, const std::map<std::string, bool>& env)
{
  if (expr == nullptr) {
    ADD_FAILURE() << "Unexpected null LibertyExpr";
    return false;
  }

  switch (expr->op) {
    case LibertyExprOp::kOne:
      return true;
    case LibertyExprOp::kZero:
      return false;
    case LibertyExprOp::kBuffer: {
      EXPECT_NE(expr->port_name, nullptr);
      auto it = env.find(expr->port_name);
      EXPECT_NE(it, env.end()) << "Unknown port: " << expr->port_name;
      return it != env.end() && it->second;
    }
    case LibertyExprOp::kNot: {
      LibertyExpr* left = liberty_get_expr_left(expr);
      bool result = !evalExpr(left, env);
      liberty_free_expr(left);
      return result;
    }
    case LibertyExprOp::kAnd:
    case LibertyExprOp::kMult: {
      LibertyExpr* left = liberty_get_expr_left(expr);
      LibertyExpr* right = liberty_get_expr_right(expr);
      bool result = evalExpr(left, env) && evalExpr(right, env);
      liberty_free_expr(left);
      liberty_free_expr(right);
      return result;
    }
    case LibertyExprOp::kOr:
    case LibertyExprOp::kPlus: {
      LibertyExpr* left = liberty_get_expr_left(expr);
      LibertyExpr* right = liberty_get_expr_right(expr);
      bool result = evalExpr(left, env) || evalExpr(right, env);
      liberty_free_expr(left);
      liberty_free_expr(right);
      return result;
    }
    case LibertyExprOp::kXor: {
      LibertyExpr* left = liberty_get_expr_left(expr);
      LibertyExpr* right = liberty_get_expr_right(expr);
      bool result = evalExpr(left, env) != evalExpr(right, env);
      liberty_free_expr(left);
      liberty_free_expr(right);
      return result;
    }
    default:
      ADD_FAILURE() << "Unsupported LibertyExprOp: " << static_cast<int>(expr->op);
      return false;
  }
}

void verifyTruthTable(const char* expr_str, const std::vector<std::string>& vars,
                      const std::function<bool(const std::map<std::string, bool>&)>& expected_fn)
{
  eccdb::LibertyExprBuilder builder(expr_str);
  builder.execute();
  LibertyExpr* expr = builder.get_result_expr();
  ASSERT_NE(expr, nullptr) << "Failed to parse: " << expr_str;

  const std::size_t combos = 1ULL << vars.size();
  for (std::size_t mask = 0; mask < combos; ++mask) {
    std::map<std::string, bool> env;
    for (std::size_t i = 0; i < vars.size(); ++i) {
      env[vars[i]] = ((mask >> i) & 1ULL) != 0ULL;
    }
    EXPECT_EQ(evalExpr(expr, env), expected_fn(env)) << "Mismatch for \"" << expr_str << "\" at mask=" << mask;
  }
  liberty_free_expr(expr);
}

TEST(LibertyExprPrecedenceTest, Mux2AndBeforeOr)
{
  // Unparenthesized sum-of-products mux function: A&!S + B&S.
  // With flat left-to-right parsing this wrongly became (((A & !S) + B) & S) = B & S.
  verifyTruthTable("A&!S + B&S", {"A", "B", "S"}, [](const auto& v) { return (v.at("A") && !v.at("S")) || (v.at("B") && v.at("S")); });

  eccdb::LibertyExprBuilder builder("A&!S + B&S");
  builder.execute();
  LibertyExpr* root = builder.get_result_expr();
  ASSERT_NE(root, nullptr);
  EXPECT_EQ(root->op, LibertyExprOp::kPlus);
  LibertyExpr* lhs = liberty_get_expr_left(root);
  LibertyExpr* rhs = liberty_get_expr_right(root);
  ASSERT_NE(lhs, nullptr);
  ASSERT_NE(rhs, nullptr);
  EXPECT_EQ(lhs->op, LibertyExprOp::kAnd);
  EXPECT_EQ(rhs->op, LibertyExprOp::kAnd);
  liberty_free_expr(lhs);
  liberty_free_expr(rhs);
  liberty_free_expr(root);
}

TEST(LibertyExprPrecedenceTest, Ao22StarAndPlus)
{
  verifyTruthTable("A*B + C*D", {"A", "B", "C", "D"},
                   [](const auto& v) { return (v.at("A") && v.at("B")) || (v.at("C") && v.at("D")); });
  verifyTruthTable("A&B | C&D", {"A", "B", "C", "D"},
                   [](const auto& v) { return (v.at("A") && v.at("B")) || (v.at("C") && v.at("D")); });
}

TEST(LibertyExprPrecedenceTest, ImplicitSpaceAndBeforeOr)
{
  verifyTruthTable("A B + C D", {"A", "B", "C", "D"},
                   [](const auto& v) { return (v.at("A") && v.at("B")) || (v.at("C") && v.at("D")); });
  verifyTruthTable("A' B + A B'", {"A", "B"}, [](const auto& v) { return (!v.at("A") && v.at("B")) || (v.at("A") && !v.at("B")); });
}

TEST(LibertyExprPrecedenceTest, FullAdderSumAndCarry)
{
  verifyTruthTable("A&B&!CIN + A&!B&CIN + !A&B&CIN + !A&!B&!CIN", {"A", "B", "CIN"}, [](const auto& v) {
    bool a = v.at("A");
    bool b = v.at("B");
    bool c = v.at("CIN");
    return (a && b && !c) || (a && !b && c) || (!a && b && c) || (!a && !b && !c);
  });
  verifyTruthTable("A&B + A&CI + B&CI", {"A", "B", "CI"},
                   [](const auto& v) { return (v.at("A") && v.at("B")) || (v.at("A") && v.at("CI")) || (v.at("B") && v.at("CI")); });
}

TEST(LibertyExprPrecedenceTest, XorOverAndOverOr)
{
  verifyTruthTable("A&B ^ C&D", {"A", "B", "C", "D"},
                   [](const auto& v) { return v.at("A") && (v.at("B") != v.at("C")) && v.at("D"); });
  verifyTruthTable("A^B + C^D", {"A", "B", "C", "D"},
                   [](const auto& v) { return (v.at("A") != v.at("B")) || (v.at("C") != v.at("D")); });
  verifyTruthTable("A&B ^ C + D&E", {"A", "B", "C", "D", "E"},
                   [](const auto& v) { return (v.at("A") && (v.at("B") != v.at("C"))) || (v.at("D") && v.at("E")); });
}

TEST(LibertyExprPrecedenceTest, UnaryPostfixPrefixAndNestedParens)
{
  verifyTruthTable("!(A + B) * (C ^ D)'", {"A", "B", "C", "D"},
                   [](const auto& v) { return !(v.at("A") || v.at("B")) && !(v.at("C") != v.at("D")); });
  verifyTruthTable("(A + B) & (C + D)", {"A", "B", "C", "D"},
                   [](const auto& v) { return (v.at("A") || v.at("B")) && (v.at("C") || v.at("D")); });
  verifyTruthTable("((A + B) * C)'", {"A", "B", "C"}, [](const auto& v) { return !((v.at("A") || v.at("B")) && v.at("C")); });
  verifyTruthTable("A ~B", {"A", "B"}, [](const auto& v) { return v.at("A") && !v.at("B"); });
  verifyTruthTable("!!A + !B' + 0 & 1;", {"A", "B"}, [](const auto& v) { return v.at("A") || v.at("B"); });
}

}  // namespace
}  // namespace liberty_test

int main(int argc, char** argv)
{
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}

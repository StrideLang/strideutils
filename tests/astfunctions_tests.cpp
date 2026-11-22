#include "gtest/gtest.h"

#include "stride/parser/ast.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astruntime.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/arraynode.h"
#include "stride/parser/entitynode.h"

using namespace strd;

TEST(ASTFunctions, EvaluateConstInteger) {
  auto valueNode = std::make_shared<ValueNode>((int64_t)42, "test", 1);
  std::vector<LangError> errors;

  int64_t result =
      ASTFunctions::evaluateConstInteger(valueNode, {}, nullptr, &errors);

  EXPECT_EQ(result, 42);
  EXPECT_EQ(errors.size(), 0);
}

TEST(ASTFunctions, EvaluateConstReal) {
  auto valueNode = std::make_shared<ValueNode>((double)3.14159, "test", 1);
  std::vector<LangError> errors;

  double result =
      ASTFunctions::evaluateConstReal(valueNode, {}, nullptr, &errors);

  EXPECT_DOUBLE_EQ(result, 3.14159);
  EXPECT_EQ(errors.size(), 0);
}

TEST(ASTFunctions, EvaluateConstString) {
  auto valueNode = std::make_shared<ValueNode>(std::string("hello"), "test", 1);
  std::vector<LangError> errors;

  std::string result =
      ASTFunctions::evaluateConstString(valueNode, {}, nullptr, "", &errors);

  EXPECT_EQ(result, "hello");
  EXPECT_EQ(errors.size(), 0);
}

TEST(ASTFunctions, EvaluateTypeMismatches) {
  auto stringNode =
      std::make_shared<ValueNode>(std::string("not_an_int"), "test", 1);
  std::vector<LangError> errors;

  // Evaluating a string as an integer should yield an error
  ASTFunctions::evaluateConstInteger(stringNode, {}, nullptr, &errors);
  EXPECT_GT(errors.size(), 0);
}

namespace {
// Runs a two-argument constraint function on integers and returns its result.
bool runComparison(const std::string &name, int64_t a, int64_t b) {
  auto func = std::make_shared<FunctionNode>(
      name, std::make_shared<ListNode>("test", 1), "test", 1);
  std::vector<ASTNode> input{std::make_shared<ValueNode>(a, "test", 1),
                             std::make_shared<ValueNode>(b, "test", 1)};
  std::vector<ASTNode> output{std::make_shared<ValueNode>(false, "test", 1)};
  StrideRuntimeStatus status{};
  ASTRuntime::resolveFunction(func, input, output, status);
  EXPECT_TRUE(status.ok) << name;
  return std::static_pointer_cast<ValueNode>(output[0])->getSwitchValue();
}
} // namespace

TEST(ASTRuntime, ComparisonConstraintFunctions) {
  EXPECT_FALSE(runComparison("Greater", 3, 5));
  EXPECT_TRUE(runComparison("Greater", 5, 3));
  EXPECT_FALSE(runComparison("Greater", 4, 4));
  EXPECT_TRUE(runComparison("GreaterOrEqual", 4, 4));
  EXPECT_FALSE(runComparison("GreaterOrEqual", 3, 4));
  EXPECT_TRUE(runComparison("Less", 3, 5));
  EXPECT_FALSE(runComparison("Less", 5, 3));
  EXPECT_TRUE(runComparison("LessOrEqual", 4, 4));
  EXPECT_FALSE(runComparison("LessOrEqual", 5, 4));
  EXPECT_TRUE(runComparison("Equal", 4, 4));
  EXPECT_TRUE(runComparison("NotEqual", 3, 4));
}

TEST(ASTFunctions, ResolveConstantsFoldsOperandOfUnaryMinus) {
  // -(2 + 3): the operand folds to 5 and replaces the sum inside the minus.
  auto sum = std::make_shared<ExpressionNode>(
      ExpressionNode::Add, std::make_shared<ValueNode>((int64_t)2, "test", 1),
      std::make_shared<ValueNode>((int64_t)3, "test", 1), "test", 1);
  auto negated = std::make_shared<ExpressionNode>(ExpressionNode::UnaryMinus,
                                                  sum, "test", 1);
  ASTFunctions::resolveConstantsInNode(negated, {}, nullptr);
  ASSERT_EQ(negated->getValue()->getNodeType(), AST::Int);
  EXPECT_EQ(
      std::static_pointer_cast<ValueNode>(negated->getValue())->getIntValue(),
      5);
}

namespace {
ASTNode constElement(const std::string &array, int64_t index) {
  return std::make_shared<ArrayNode>(
      array,
      std::make_shared<ListNode>(
          std::make_shared<ValueNode>(index, "test", 1), "test", 1),
      "test", 1);
}
} // namespace

TEST(ASTFunctions, EvaluateConstArrayElements) {
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "query/constarrays.stride");
  ASSERT_TRUE(tree != nullptr);
  std::vector<LangError> errors;
  EXPECT_DOUBLE_EQ(
      ASTFunctions::evaluateConstReal(constElement("Gains", 2), {}, tree,
                                      &errors),
      2.5);
  EXPECT_EQ(ASTFunctions::evaluateConstString(constElement("Labels", 1), {},
                                              tree, "", &errors),
            "high");
  EXPECT_TRUE(errors.empty());
}

TEST(ASTFunctions, EvaluateConstWithoutErrorList) {
  // Callers that only want a value pass no error list.
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "query/constarrays.stride");
  auto missing = std::make_shared<EntityNode>("Missing", "test", 1);
  EXPECT_DOUBLE_EQ(ASTFunctions::evaluateConstReal(missing, {}, tree, nullptr),
                   0.0);
  EXPECT_EQ(ASTFunctions::evaluateConstString(missing, {}, tree, "", nullptr),
            "");
  EXPECT_DOUBLE_EQ(ASTFunctions::evaluateConstReal(nullptr, {}, tree, nullptr),
                   0.0);
  auto list = std::make_shared<ListNode>("test", 1);
  EXPECT_EQ(ASTFunctions::evaluateConstString(list, {}, tree, "", nullptr), "");
}

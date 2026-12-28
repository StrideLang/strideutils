#include "gtest/gtest.h"

#include "stride/parser/ast.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/astvalidation.h"

using namespace strd;

TEST(Schema, ObjectTypes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/05_objectTypes.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 2);
}

TEST(Schema, IntLiterals) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/01_intliterals.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 10);
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 66);
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[1].lineNumber, 67);
  EXPECT_EQ(errors[2].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[2].lineNumber, 68);
  EXPECT_EQ(errors[3].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[3].lineNumber, 72);
  EXPECT_EQ(errors[4].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[4].lineNumber, 73);
  EXPECT_EQ(errors[5].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[5].lineNumber, 74);
  EXPECT_EQ(errors[6].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[6].lineNumber, 78);
  EXPECT_EQ(errors[7].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[7].lineNumber, 79);
  EXPECT_EQ(errors[8].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[8].lineNumber, 80);
  EXPECT_EQ(errors[9].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[9].lineNumber, 81);
}

TEST(Schema, RealLiterals) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/02_realliterals.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 6);
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 56);
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[1].lineNumber, 57);
  EXPECT_EQ(errors[2].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[2].lineNumber, 58);
  EXPECT_EQ(errors[3].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[3].lineNumber, 62);
  EXPECT_EQ(errors[4].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[4].lineNumber, 63);
  EXPECT_EQ(errors[5].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[5].lineNumber, 64);
}

TEST(Schema, StringLiterals) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/03_stringliterals.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 4);
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 37);
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[1].lineNumber, 38);
  EXPECT_EQ(errors[2].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[2].lineNumber, 42);
  EXPECT_EQ(errors[3].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[3].lineNumber, 43);
}

TEST(Schema, ConstrainedList) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/04_constrainedList.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 4);
  EXPECT_EQ(errors[0].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[0].lineNumber, 63);
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[1].lineNumber, 67);
  EXPECT_EQ(errors[2].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[2].lineNumber, 71);
  EXPECT_EQ(errors[3].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[3].lineNumber, 76);
}

TEST(Schema, ConstrainedListSliceOfUndeclaredArray) {
  ASTNode tree = AST::parseFile(
      TESTS_SOURCE_DIR "schema/04_constrainedList_undeclared.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);
  // The slice is reported, not dereferenced
  bool constraintFail = false;
  for (const auto &err : errors) {
    constraintFail |= err.type == LangError::ConstraintFail;
  }
  EXPECT_TRUE(constraintFail);
}

TEST(Schema, StrictValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/06_strict_validation.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 13);
  // Fail1: scalarProp rejects list
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 107);
  // Fail2: scalarProp rejects unindexed array bundle
  EXPECT_EQ(errors[1].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[1].lineNumber, 112);
  // Fail3: scalarProp rejects array slice
  EXPECT_EQ(errors[2].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[2].lineNumber, 117);
  // Fail4: listProp rejects scalar literal
  EXPECT_EQ(errors[3].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[3].lineNumber, 122);
  // Fail5: listProp rejects single-index array element
  EXPECT_EQ(errors[4].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[4].lineNumber, 127);
  // Fail6: listProp rejects scalar entity
  EXPECT_EQ(errors[5].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[5].lineNumber, 132);
  // Fail7: listProp rejects slice violating maxItems (8 > 6)
  EXPECT_EQ(errors[6].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[6].lineNumber, 137);
  // Fail8: listProp rejects slice violating minItems (1 < 2)
  EXPECT_EQ(errors[7].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[7].lineNumber, 142);
  // Fail9: anyProp rejects list
  EXPECT_EQ(errors[8].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[8].lineNumber, 147);
  // Fail10: anyProp rejects array bundle
  EXPECT_EQ(errors[9].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[9].lineNumber, 152);
  // Fail11: anyListProp rejects scalar
  EXPECT_EQ(errors[10].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[10].lineNumber, 157);
  // Fail12: entityUnionProp rejects unlisted scalar literal
  EXPECT_EQ(errors[11].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[11].lineNumber, 162);
  // Fail13: entityUnionProp rejects collection/list
  EXPECT_EQ(errors[12].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[12].lineNumber, 167);
}

TEST(Schema, BlockValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/07_block_validation.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 4);
  // Fail1: blockProp rejects list
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 57);
  // Fail2: blockProp rejects array slice
  EXPECT_EQ(errors[1].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[1].lineNumber, 62);
  // Fail3: blockProp rejects integer literal
  EXPECT_EQ(errors[2].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[2].lineNumber, 67);
  // Fail4: blockProp rejects module declaration
  EXPECT_EQ(errors[3].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[3].lineNumber, 72);
}

TEST(Schema, ArrayDefaultValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR
                        "schema/08_array_default_validation.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 3);
  // Fail1: element type mismatch in array default list
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 44);
  // Fail2: array default list size mismatch (2 items != 4 declared)
  EXPECT_EQ(errors[1].type, LangError::ArraySizeMismatch);
  EXPECT_EQ(errors[1].lineNumber, 49);
  // Fail3: scalar switch rejects list default
  EXPECT_EQ(errors[2].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[2].lineNumber, 54);
}

TEST(Schema, GeneratorListValidation) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR
                        "schema/09_generator_list_validation.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 2);
  // Fail1: element type mismatch in generator list
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[0].lineNumber, 28);
  // Fail2: generator list size mismatch (2 items != 4 declared)
  EXPECT_EQ(errors[1].type, LangError::ArraySizeMismatch);
  EXPECT_EQ(errors[1].lineNumber, 33);
}
TEST(Schema, NumericConstraintsAndGuards) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/10_numeric_constraints.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 9);
  for (const auto &err : errors) {
    EXPECT_EQ(err.type, LangError::ConstraintFail);
  }
  // Line checks for value constraint failures:
  EXPECT_EQ(errors[0].lineNumber, 76); // realMult: 0.6
  EXPECT_EQ(errors[1].lineNumber, 77); // intAllowed: 3
  EXPECT_EQ(errors[2].lineNumber, 78); // intEnum: 25
  EXPECT_EQ(errors[3].lineNumber, 79); // realAllowed: 2.0
  EXPECT_EQ(errors[4].lineNumber, 80); // realEnum: 0.4
  // Line checks for validator guard failures:
  EXPECT_EQ(errors[5].lineNumber, 91);  // multipleOf: 0
  EXPECT_EQ(errors[6].lineNumber, 106); // maximum: 5 (< 10)
  EXPECT_EQ(errors[7].lineNumber, 120); // multipleOf: -0.5
  EXPECT_EQ(errors[8].lineNumber, 135); // exclusiveMaximum: 5.0 (<= 5.0)
  // Inclusive bounds may be equal; an exclusive bound makes equality fail,
  // and the message says which rule applies.
  ASSERT_EQ(errors.size(), 9u);
  ASSERT_EQ(errors[6].errorTokens.size(), 4u);
  EXPECT_EQ(errors[6].errorTokens[2],
            "minimum must be less than or equal to maximum");
  EXPECT_EQ(errors[6].errorTokens[3], "10 > 5");
  ASSERT_EQ(errors[8].errorTokens.size(), 4u);
  EXPECT_EQ(errors[8].errorTokens[2],
            "minimum must be less than maximum when a bound is exclusive");
  EXPECT_NE(errors[8].errorTokens[3].find(" >= "), std::string::npos);
}
TEST(Schema, LiteralEnumsInAllowedTypes) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/11_literal_enums.stride");
  EXPECT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 6);
  for (const auto &err : errors) {
    EXPECT_EQ(err.type, LangError::InvalidPortType);
  }
  EXPECT_EQ(errors[0].lineNumber, 64); // strEnum: "unknown"
  EXPECT_EQ(errors[1].lineNumber, 68); // intEnum: 3
  EXPECT_EQ(errors[2].lineNumber, 72); // realEnum: 1.0
  EXPECT_EQ(errors[3].lineNumber, 76); // switchEnum: on
  EXPECT_EQ(errors[4].lineNumber, 80); // mixedEnum: "fast"
  EXPECT_EQ(errors[5].lineNumber, 84); // openEnum: "other"
}
TEST(Schema, PublicAndWriteableFlags) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/12_public_writeable.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 9);
  // Error 1: declaration write to writeable: off property
  EXPECT_EQ(errors[0].type, LangError::ReadOnlyPort);
  EXPECT_EQ(errors[0].lineNumber, 79);

  // Error 2: declaration write to writeable: off property
  EXPECT_EQ(errors[1].type, LangError::ReadOnlyPort);
  EXPECT_EQ(errors[1].lineNumber, 84);

  // Error 3: direct member access read of private property
  EXPECT_EQ(errors[2].type, LangError::PrivatePort);
  EXPECT_EQ(errors[2].lineNumber, 88);

  // Error 4: direct member access read of private property
  EXPECT_EQ(errors[3].type, LangError::PrivatePort);
  EXPECT_EQ(errors[3].lineNumber, 91);

  // Error 5: member access in expression
  EXPECT_EQ(errors[4].type, LangError::PrivatePort);
  EXPECT_EQ(errors[4].lineNumber, 94);

  // Error 6: member access in list
  EXPECT_EQ(errors[5].type, LangError::PrivatePort);
  EXPECT_EQ(errors[5].lineNumber, 97);

  // Error 7: member access as property value in function call
  EXPECT_EQ(errors[6].type, LangError::PrivatePort);
  EXPECT_EQ(errors[6].lineNumber, 100);

  // Error 8: member access in expression within function call
  EXPECT_EQ(errors[7].type, LangError::PrivatePort);
  EXPECT_EQ(errors[7].lineNumber, 103);

  // Error 9: member access in list within function call
  EXPECT_EQ(errors[8].type, LangError::PrivatePort);
  EXPECT_EQ(errors[8].lineNumber, 106);
}
TEST(Schema, AdvancedCollectionConstraints) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR
                        "schema/13_advanced_collection_constraints.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 5);
  // Error 1: containsAtLeastOneA fails when 0 items match
  EXPECT_EQ(errors[0].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[0].lineNumber, 96);

  // Error 2: containsMinTwoA fails when only 1 item matches
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[1].lineNumber, 101);

  // Error 3: containsMaxTwoA fails when 3 items match
  EXPECT_EQ(errors[2].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[2].lineNumber, 106);

  // Error 4: uniqueByName fails with duplicate "alpha"
  EXPECT_EQ(errors[3].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[3].lineNumber, 111);

  // Error 5: uniqueByIndex fails with duplicate index 1
  EXPECT_EQ(errors[4].type, LangError::ConstraintFail);
  EXPECT_EQ(errors[4].lineNumber, 116);
}

TEST(Schema, FinalType) {
  auto strideroot = ASTFunctions::getDefaultStrideRoot();
  ASTNode tree;
  tree = AST::parseFile(TESTS_SOURCE_DIR "schema/14_final_type.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  EXPECT_EQ(errors.size(), 4);

  // Error 1: forbiddenChild1 inherits from final type _FinalBase
  EXPECT_EQ(errors[0].type, LangError::InheritedFinalType);
  EXPECT_EQ(errors[0].lineNumber, 32);

  // Error 2: forbiddenChild2 inherits from final type _FinalBase in list
  EXPECT_EQ(errors[1].type, LangError::InheritedFinalType);
  EXPECT_EQ(errors[1].lineNumber, 37);

  // Error 3: 'final' property is invalid on a signal declaration
  EXPECT_EQ(errors[2].type, LangError::InvalidPort);
  EXPECT_EQ(errors[2].lineNumber, 41);

  // Error 4: 'final' expects a Switch literal, given Int
  EXPECT_EQ(errors[3].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[3].lineNumber, 46);
}

TEST(Schema, TwoPhaseValidationPureData) {
  ASTNode schemaTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_schema.stride");
  ASSERT_TRUE(schemaTree != nullptr);

  ASTNode dataTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_data.stride");
  ASSERT_TRUE(dataTree != nullptr);

  // Notice: ASTFunctions::preprocess is NOT called on dataTree or schemaTree!
  // Pure declarative data validation operates directly on raw parsed AST.
  std::vector<LangError> errors;
  bool valid = ASTValidation::validateData(dataTree, errors, schemaTree);

  EXPECT_TRUE(valid);
  EXPECT_EQ(errors.size(), 0);
}

TEST(Schema, TwoPhaseValidationInvalidData) {
  ASTNode schemaTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_schema.stride");
  ASSERT_TRUE(schemaTree != nullptr);

  ASTNode dataTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_invalid_data.stride");
  ASSERT_TRUE(dataTree != nullptr);

  std::vector<LangError> errors;
  bool valid = ASTValidation::validateData(dataTree, errors, schemaTree);

  EXPECT_FALSE(valid);
  EXPECT_GE(errors.size(), 4);

  // All constraint failures should be reported as LangError::ConstraintFail
  for (const auto &err : errors) {
    EXPECT_EQ(err.type, LangError::ConstraintFail);
  }
}

TEST(Schema, ValidationModes) {
  ASTNode schemaTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_schema.stride");
  ASSERT_TRUE(schemaTree != nullptr);

  ASTNode dataTree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/15_two_phase_validation_data.stride");
  ASSERT_TRUE(dataTree != nullptr);

  // 1. DataOnly validation mode
  std::vector<LangError> dataErrors;
  bool dataOk = ASTValidation::validate(
      dataTree, dataErrors, ASTValidation::ValidationMode::DataOnly, schemaTree);
  EXPECT_TRUE(dataOk);
  EXPECT_TRUE(dataErrors.empty());

  // 2. Pipeline validation mode on data AST (no domain shadowing / data types)
  std::vector<LangError> pipeErrors;
  bool pipeOk = ASTValidation::validate(
      dataTree, pipeErrors, ASTValidation::ValidationMode::Pipeline, schemaTree);
  EXPECT_TRUE(pipeOk);
  EXPECT_TRUE(pipeErrors.empty());

  // 3. All validation mode
  std::vector<LangError> allErrors;
  bool allOk = ASTValidation::validate(
      dataTree, allErrors, ASTValidation::ValidationMode::All, schemaTree);
  EXPECT_TRUE(allOk);
  EXPECT_TRUE(allErrors.empty());
}

TEST(Schema, PureDataSelfContainedWithoutPreprocess) {
  ASTNode tree = AST::parseFile(TESTS_SOURCE_DIR "schema/01_intliterals.stride");
  ASSERT_TRUE(tree != nullptr);

  // Validating directly without calling ASTFunctions::preprocess(tree)
  std::vector<LangError> errors;
  bool valid = ASTValidation::validateData(tree, errors);

  EXPECT_FALSE(valid);
  EXPECT_EQ(errors.size(), 10);
  EXPECT_EQ(errors[0].type, LangError::InvalidPortType);
  EXPECT_EQ(errors[1].type, LangError::ConstraintFail);
}

TEST(Schema, MembersThroughAliasesAreTheAliasedEntitys) {
  // `alias PlatformLoopDomain { entity: STM32LoopDomain }`:
  // PlatformLoopDomain.status is STM32LoopDomain's status, not a member of
  // the alias.
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/18_alias_members.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);

  ASSERT_EQ(errors.size(), 2u);
  EXPECT_EQ(errors[0].type, LangError::InvalidPort);
  EXPECT_EQ(errors[0].lineNumber, 36);
  ASSERT_GE(errors[0].errorTokens.size(), 2u);
  EXPECT_EQ(errors[0].errorTokens[0], "testDomain");
  EXPECT_EQ(errors[0].errorTokens[1], "missing");
  EXPECT_EQ(errors[1].type, LangError::PrivatePort);
  EXPECT_EQ(errors[1].lineNumber, 39);
}

TEST(Schema, NamesInFrameworkCodeValidatedAlike) {
  // Gain and Table belong to framework Fw. From code in Fw, an entity, an
  // array element and a call all find them the same way.
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/16_framework_names.stride");
  ASSERT_TRUE(tree != nullptr);
  std::vector<ASTNode> streams;
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Declaration ||
        node->getNodeType() == AST::ArrayDeclaration) {
      node->setCompilerProperty(
          "framework", std::make_shared<ValueNode>(std::string("Fw"), "", 0));
    } else if (node->getNodeType() == AST::Stream) {
      streams.push_back(node);
    }
  }
  ASSERT_EQ(streams.size(), 2u);
  for (const auto &stream : streams) {
    std::vector<LangError> errors;
    ASTValidation::validateTypes(stream, errors, {}, tree, {}, "Fw");
    for (const auto &err : errors) {
      EXPECT_NE(err.type, LangError::UndeclaredSymbol)
          << err.getErrorText();
    }
  }
  // Outside the framework they are not found
  std::vector<LangError> errors;
  ASTValidation::validateTypes(streams[0], errors, {}, tree, {}, "Other");
  bool undeclared = false;
  for (const auto &err : errors) {
    undeclared |= err.type == LangError::UndeclaredSymbol;
  }
  EXPECT_TRUE(undeclared);
}

TEST(Schema, ConstraintsAreValidated) {
  // A constraint is self-contained: it sees the ports and entities of its
  // callable and calls library functions. Any other name is undeclared there,
  // a global constant and a global signal as much as a name declared nowhere.
  ASTNode tree =
      AST::parseFile(TESTS_SOURCE_DIR "schema/17_constraint_names.stride");
  ASSERT_TRUE(tree != nullptr);
  ASTFunctions::preprocess(tree);
  std::vector<LangError> errors;
  ASTValidation::validateTypes(tree, errors, {}, tree);
  std::vector<std::pair<std::string, int>> undeclared;
  for (const auto &err : errors) {
    if (err.type == LangError::UndeclaredSymbol) {
      undeclared.emplace_back(err.errorTokens.at(0), err.lineNumber);
    }
  }
  const std::vector<std::pair<std::string, int>> expected{
      {"Limit", 20}, {"Threshold", 21}, {"Missing", 22}};
  EXPECT_EQ(undeclared, expected);
}

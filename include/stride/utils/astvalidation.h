/*
    Stride is licensed under the terms of the GNU Affero General Public License version 3.

    Copyright (C) 2022-2026 Andres Cabrera
    All rights reserved.

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU Affero General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU Affero General Public License for more details.

    You should have received a copy of the GNU Affero General Public License
    along with this program.  If not, see <https://www.gnu.org/licenses/>.

    Based on Modified BSD License code by Andres Cabrera and Joseph Tilbian.

    Author: Andres Cabrera
*/

#ifndef ASTVALIDATION_H
#define ASTVALIDATION_H

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/utils/astquery.h"

#include <functional>
#include <set>

namespace strd {
class ASTValidation {
public:
  ASTValidation();

  enum class ValidationMode { DataOnly, Pipeline, All };

  // Validates pure data AST against declarative schemas (entity types,
  // properties, values, scalar and collection constraints, access flags).
  // Operates on raw parsed AST without requiring compiler pipeline or DSP
  // preprocessing.
  static bool validateData(ASTNode dataTree, std::vector<LangError> &errors,
                           ASTNode schemaTree = nullptr);

  // Validates post-preprocessing compilation and DSP pipeline semantics
  // (domain member shadowing in reactions/loops, data type vs schema type
  // separation).
  static bool validatePipeline(ASTNode tree, std::vector<LangError> &errors,
                               ScopeStack scopeStack = ScopeStack(),
                               ASTNode schemaTree = nullptr);

  // General validation entry point parameterized by ValidationMode.
  static bool validate(ASTNode tree, std::vector<LangError> &errors,
                       ValidationMode mode = ValidationMode::All,
                       ASTNode schemaTree = nullptr);

  static std::vector<LangError> validate(ASTNode tree);
  static std::vector<LangError> validate(ASTNode tree, ValidationMode mode,
                                         ASTNode schemaTree = nullptr);

  // Returns default Schema.stride AST root (cached), or nullptr if not found.
  static ASTNode getDefaultSchemaTree();
  // Verifies that types are declared for all nodes, and that the properties and
  // property types are allowed by the type declaration
  static void validateTypes(ASTNode node, std::vector<LangError> &errors,
                            ScopeStack scopeStack = ScopeStack(),
                            ASTNode tree = nullptr,
                            std::vector<std::string> parentNamespace = {},
                            std::string currentFramework = "",
                            std::set<const void *> *processedNodes = nullptr);

  // Reactions and loops (code generators that are domain members) share the
  // state of their domain. A block they declare with the name of a
  // declaration in an enclosing scope hides it: their streams use the local
  // block while code outside reads the other one. Reports each as a
  // ShadowedSymbol error.
  static void validateShadowing(ASTNode tree, std::vector<LangError> &errors);

  // Data types (frameworkDataType: Int, Real, UInt8, ...) and schema types
  // (type, typeClass and literals: _NumericTypes, _IntLiteral, ...) must not
  // be confused. Data type names don't start with '_' and schema type names
  // do. A declaration's type must be a data type, schema allowedTypes must
  // list typeClasses rather than data types, aliases must point to a type
  // that isn't an alias, and no block can take the name of a data type.
  // Reports each as an InvalidDataType error.
  static void validateDataTypes(ASTNode tree, std::vector<LangError> &errors);

  // Pure-AST structural & semantic checks (moved from CodeValidator)
  static std::vector<LangError> findReactionMainInputs(const ASTNode &tree);
  static std::vector<LangError>
  findInvalidConnectionProperties(const ASTNode &tree);
  static std::vector<LangError> findConstantRewrites(const ASTNode &tree);
  static void validateSymbolUniqueness(const ScopeStack &scope,
                                       const ASTNode &tree,
                                       std::vector<LangError> &errors);
  static void validatePlatform(const ASTNode &tree,
                               std::vector<LangError> &errors);
  static void validateArrayIndices(const ASTNode &node,
                                   std::vector<LangError> &errors);

  // Validate property types
  static bool isValidStringProperty(std::shared_ptr<DeclarationNode> decl,
                                    std::string propertyName,
                                    bool optional = false, bool verbose = true);
  static bool isValidSwitchProperty(std::shared_ptr<DeclarationNode> decl,
                                    std::string propertyName,
                                    bool optional = false, bool verbose = true);
  static bool isValidIntProperty(std::shared_ptr<DeclarationNode> decl,
                                 std::string propertyName,
                                 bool optional = false, bool verbose = true);
  static bool isValidRealProperty(std::shared_ptr<DeclarationNode> decl,
                                  std::string propertyName,
                                  bool optional = false, bool verbose = true);
  static bool isValidNumberProperty(std::shared_ptr<DeclarationNode> decl,
                                    std::string propertyName,
                                    bool optional = false, bool verbose = true);
  static bool isValidEntityProperty(std::shared_ptr<DeclarationNode> decl,
                                    std::string propertyName,
                                    bool optional = false, bool verbose = true);
  static bool isValidNoneProperty(std::shared_ptr<DeclarationNode> decl,
                                  std::string propertyName,
                                  bool optional = false, bool verbose = true);
  static bool isValidDeclarationProperty(std::shared_ptr<DeclarationNode> decl,
                                         std::string propertyName,
                                         bool optional = false,
                                         bool verbose = true);

  static bool isValidOr(std::function<bool(std::shared_ptr<DeclarationNode>,
                                           std::string, bool, bool)>
                            func1,
                        std::function<bool(std::shared_ptr<DeclarationNode>,
                                           std::string, bool, bool)>
                            func2,
                        std::shared_ptr<DeclarationNode> decl,
                        std::string propertyName, bool optional = false,
                        bool verbose = true);

  static bool isValidListProperty(
      std::shared_ptr<DeclarationNode> decl, std::string propertyName,
      std::function<bool(ASTNode)> validateElement =
          [](ASTNode) { return true; },
      bool optional = false, bool verbose = true);

protected:
  // Steps of validateTypesForDeclaration and validateConstrainedList
  struct PortCheck;
  struct ListCheck;

  static void validateTypesForDeclaration(
      std::shared_ptr<DeclarationNode> decl, ScopeStack scopeStack,
      std::vector<LangError> &errors, ASTNode tree,
      std::string currentFramework,
      std::set<const void *> *processedNodes = nullptr);

  static void
  validateInheritance(std::shared_ptr<DeclarationNode> decl,
                      ScopeStack scopeStack, std::vector<LangError> &errors,
                      ASTNode tree, std::string currentFramework);

  static void
  validateConstrainedInt(std::shared_ptr<DeclarationNode> constrainDecl,
                         std::shared_ptr<DeclarationNode> declaration,
                         std::string portName, ASTNode portValue,
                         std::vector<LangError> &errors);
  static void
  validateConstrainedReal(std::shared_ptr<DeclarationNode> constrainDecl,
                          std::shared_ptr<DeclarationNode> declaration,
                          std::string portName, ASTNode portValue,
                          std::vector<LangError> &errors);
  static void
  validateConstrainedString(std::shared_ptr<DeclarationNode> constrainDecl,
                            std::shared_ptr<DeclarationNode> declaration,
                            std::string portName, ASTNode portValue,
                            std::vector<LangError> &errors);
  static void validateConstrainedList(
      std::shared_ptr<DeclarationNode> constrainDecl,
      std::shared_ptr<DeclarationNode> declaration, std::string portName,
      ASTNode portValue, std::vector<LangError> &errors,
      ScopeStack scopeStack = ScopeStack(), ASTNode tree = nullptr,
      std::vector<std::string> parentNamespace = {},
      std::string currentFramework = "");
  static void validateConstrainedEntity(
      std::shared_ptr<DeclarationNode> constrainDecl,
      std::shared_ptr<DeclarationNode> declaration, std::string portName,
      ASTNode portValue, std::vector<LangError> &errors,
      ScopeStack scopeStack = ScopeStack(), ASTNode tree = nullptr,
      std::vector<std::string> parentNamespace = {},
      std::string currentFramework = "");
  static void
  validateConstraintGuards(std::shared_ptr<DeclarationNode> constrainDecl,
                           std::vector<LangError> &errors);
  static std::string getTypeName(ASTNode child,
                                 ScopeStack scopeStack = ScopeStack(),
                                 ASTNode tree = nullptr,
                                 std::vector<std::string> parentNamespace = {},
                                 std::string currentFramework = "");

  static std::vector<std::string> getValidTypeNames(
      std::vector<ASTNode> portTypesList, ScopeStack scopeStack = ScopeStack(),
      ASTNode tree = nullptr, std::vector<std::string> parentNamespace = {},
      std::string currentFramework = "");

  static bool isCollectionNode(ASTNode node, const ScopeStack &scopeStack,
                               ASTNode tree,
                               const std::vector<std::string> &parentNamespace = {},
                               const std::string &currentFramework = "");
  static bool portExpectsListType(const std::vector<ASTNode> &portTypesList);
  static int getCollectionSize(ASTNode node, const ScopeStack &scopeStack,
                               ASTNode tree,
                               const std::string &currentFramework = "");
  static bool matchesAllowedType(ASTNode element,
                                 const std::vector<std::string> &validTypes,
                                 ScopeStack scopeStack, ASTNode tree,
                                 std::vector<std::string> parentNamespace = {},
                                 std::string currentFramework = "");

public:
  // What a member access (Entity.property) stands for. When the entity's
  // declaration sets the property, its value. Otherwise the types the
  // entity's type allows for the property, such as a port's domain, which
  // the compiler sets where the module is called.
  // The entity is looked up in the scope, and then among the ports of the
  // scopes' owners: a module declaration, or the instance of one.
  struct MemberAccessTypes {
    bool entityFound{false}; // the entity is declared
    bool found{false};       // and so is its property
    std::shared_ptr<DeclarationNode> entity; // the last entity followed
    ASTNode property; // the typeProperty its type declares, if any
    ASTNode value;
    std::vector<std::string> types;
  };
  static MemberAccessTypes
  resolveMemberAccess(ASTNode member, const ScopeStack &scopeStack,
                      ASTNode tree,
                      const std::vector<std::string> &parentNamespace = {},
                      const std::string &currentFramework = "");
  // Whether a type `resolveMemberAccess` found is one of `validTypes`, or
  // inherits from one. `none` doesn't count: any property may be unset.
  static bool
  memberTypesMatch(const std::vector<std::string> &memberTypes,
                   const std::vector<std::string> &validTypes,
                   const ScopeStack &scopeStack, ASTNode tree,
                   const std::vector<std::string> &parentNamespace = {},
                   const std::string &currentFramework = "");
};
} // namespace strd

#endif // ASTVALIDATION_H

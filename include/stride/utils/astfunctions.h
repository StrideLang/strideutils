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

#ifndef ASTFUNCTIONS_H
#define ASTFUNCTIONS_H

#include "stride/parser/ast.h"
#include "stride/parser/declarationnode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"

#include <filesystem>
#include <map>
#include <set>
#include <vector>

namespace strd {
class ASTFunctions {
public:
  static std::string getDefaultStrideRoot();

  // Apply all preprocessing to AST
  static bool
  preprocess(ASTNode tree, ScopeStack *platformScope = nullptr,
             std::vector<std::string> importPaths = {},
             std::string strideroot = ASTFunctions::getDefaultStrideRoot());

  static bool resolveInheritance(ASTNode tree);
  // Marks the domains of tree and of the imported trees for
  // ASTQuery::isDomain, by their types' inheritance, and records the
  // framework's root domain for ASTQuery::getRootDomainName
  static void
  markDomains(const ASTNode &tree,
              const std::map<std::string, std::vector<ASTNode>> &importTrees);
  // Insert properties from inherited types if not present
  static bool
  resolveDeclarationInheritance(std::shared_ptr<DeclarationNode> decl,
                                ASTNode tree);

  static std::vector<ASTNode> loadAllInDirectory(std::string path);

  // A directory's entries by name, ignoring case (NTFS's order). File systems
  // list them in an order of their own, and declarations loaded in it would
  // give a different program on another machine.
  static std::vector<std::filesystem::directory_entry>
  sortedDirectoryEntries(const std::filesystem::path &path);

  // Record on each top-level declaration of a loaded file where it came from
  // (`_sourcePath`, the import path of the file, e.g. "Control::Foc"), its
  // `package` (`_package`) and the file's aliased imports (`_imports`,
  // "alias=path" strings). Calls inside the declaration are later resolved
  // against these (see canonicalizeQualifier).
  static void tagSourceFile(ASTNode fileTree, const std::string &sourcePath);

  // Prepend `prefix` to the `_sourcePath` of a declaration tagged relative to
  // a directory.
  static void prefixSourcePath(ASTNode decl, const std::string &prefix);

  // Warn (once per file) when a declaration's `package` matches neither the
  // path it was loaded from nor that path's directory.
  static void checkPackageLocation(ASTNode decl);

  // Rewrite the namespace qualifier of a call or entity reference to the
  // canonical package path of the declaration it names, as seen from
  // `context` (a library declaration, or nullptr for the root file `tree`):
  // - `Alias::Rest::Name` where Alias is in the context's import table maps
  //   to the declaration whose package or source path is `path::Rest`.
  // - an unqualified call inside a packaged library declaration resolves to
  //   a sibling in the same package first.
  // Returns true when the qualifier was changed.
  static bool canonicalizeQualifier(
      ASTNode node, std::shared_ptr<DeclarationNode> context, ASTNode tree,
      const std::map<std::string, std::vector<ASTNode>> &objects);

  // Insert system and library objects used in tree from import trees.
  // externalNodes provides library and import nodes. The key is the namespace
  // they are imported into
  static void insertRequiredObjects( //**
      ASTNode tree, std::map<std::string, std::vector<ASTNode>> externalNodes,
      ScopeStack *platformScope = nullptr);
  static void insertRequiredObjectsForNode( //**
      ASTNode node, std::map<std::string, std::vector<ASTNode>> &objects,
      ASTNode tree, ScopeStack *platformScope = nullptr,
      std::string currentFramework = "",
      std::set<const void *> *processedNodes = nullptr);

  // Insert system and library types required in declaration
  // externalNodes provides library and import nodes. The key is the namespace
  // they are imported into
  static void insertDependentTypes(
      std::shared_ptr<DeclarationNode> typeDeclaration,
      std::map<std::string, std::vector<ASTNode>> &externalNodes, ASTNode tree,
      std::set<const void *> *processedTypes = nullptr);

  // Fill default properties for all declarations from type declarations
  // The tree must contain all required declarations (type, module, reaction,
  // etc.) that define the default properties
  static void fillDefaultProperties(ASTNode tree);

  // The scopeNodes vector must contain any additional declarations needed to
  // fill the node's default properties
  static void fillDefaultPropertiesForNode(ASTNode node,
                                           std::vector<ASTNode> scopeNodes);

  // Default for a property port, taken from the declaration of its bound
  // block in moduleDecl. nullptr if the block declares no literal default.
  static ASTNode getPortEntityDefault(DeclarationNode *portDecl,
                                     std::shared_ptr<DeclarationNode> moduleDecl);

  // Process Anonymous declarations inside streams
  // extracting definitions and a replacing with name
  static void processAnoymousDeclarations(ASTNode tree);

  static void resolveConstants(ASTNode tree);
  // Recursively resolve constants
  static void resolveConstantsInNode(ASTNode node, ScopeStack scope,
                                     ASTNode tree);

  static ASTNode
  resolveMemberAccessForDecl(std::shared_ptr<DeclarationNode> decl,
                             ScopeStack scopeStack, ASTNode tree);

  // Reduce 'value' to a single constant ValueNode if possible
  static std::shared_ptr<ValueNode> resolveConstant(ASTNode value,
                                                    ScopeStack scope,
                                                    ASTNode tree,
                                                    std::string framework = "");

  static std::shared_ptr<ValueNode>
  reduceConstExpression(std::shared_ptr<ExpressionNode> expr, ScopeStack scope,
                        ASTNode tree);

  static int64_t evaluateConstInteger(ASTNode node, ScopeStack scope,
                                      ASTNode tree,
                                      std::vector<LangError> *errors);
  static double evaluateConstReal(ASTNode node, ScopeStack scope, ASTNode tree,
                                  std::vector<LangError> *errors);
  static std::string evaluateConstString(ASTNode node, ScopeStack scope,
                                         ASTNode tree,
                                         std::string currentFramework,
                                         std::vector<LangError> *errors);

  // Type defaults
  static double
  getDefaultForTypeAsDouble(std::string type, std::string port,
                            ScopeStack scope, ASTNode tree,
                            std::vector<std::string> namespaces,
                            std::vector<LangError> *errors = nullptr);
  static ASTNode
  getDefaultPortValueForType(std::string type, std::string portName,
                             ScopeStack scope, ASTNode tree,
                             std::vector<std::string> namespaces);

protected:
  // Steps of insertRequiredObjectsForNode
  static void insertForFunction(
      std::shared_ptr<FunctionNode> func,
      std::map<std::string, std::vector<ASTNode>> &objects, ASTNode tree,
      ScopeStack *platformScope, std::string currentFramework,
      std::set<const void *> *processedNodes);
  static void insertForDeclaration(
      std::shared_ptr<DeclarationNode> declaration,
      std::map<std::string, std::vector<ASTNode>> &objects, ASTNode tree,
      ScopeStack *platformScope, std::string currentFramework,
      std::set<const void *> *processedNodes);

  // Steps of fillDefaultPropertiesForNode
  static void fillDeclarationDefaults(std::shared_ptr<DeclarationNode> destBlock,
                                      const std::vector<ASTNode> &scopeNodes);
  static void fillFunctionDefaults(std::shared_ptr<FunctionNode> destFunc,
                                   const std::vector<ASTNode> &scopeNodes);

  // Steps of resolveConstantsInNode
  static void resolveConstantsInDeclaration(std::shared_ptr<DeclarationNode> decl,
                                            ScopeStack &scope, ASTNode tree);
  // The value that replaces the source of a stream, or nullptr
  static ASTNode resolveStreamSource(const ASTNode &left, ScopeStack &scope,
                                     ASTNode tree);
  // The folded value of a constant expression, or nullptr for other nodes
  static std::shared_ptr<ValueNode>
  reduceIfExpression(const ASTNode &node, ScopeStack &scope, ASTNode tree);

  // Anonymous declaration helper functions
  static std::vector<ASTNode>
  processAnonDeclsForScope(const std::vector<ASTNode> scopeTree);
  // Look for declarations in a stream, extract them and replace them with an
  // entity
  static std::vector<std::shared_ptr<DeclarationNode>>
  extractStreamDeclarations(std::shared_ptr<StreamNode> stream);
};
} // namespace strd

#endif // ASTFUNCTIONS_H

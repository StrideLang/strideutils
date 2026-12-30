#include "stride/utils/astvalidation.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/logger.h"

#include "stride/parser/arraynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/generatorrangenode.h"
#include "stride/parser/rangenode.h"

#include <algorithm>
#include <functional>
#include <map>
#include <unordered_map>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <set>
#include <sstream>
#include <unordered_set>

using namespace strd;

namespace {

bool contains(const std::vector<std::string> &names, const std::string &name) {
  return std::find(names.begin(), names.end(), name) != names.end();
}

std::string joinNames(const std::vector<std::string> &names) {
  std::string joined;
  for (size_t i = 0; i < names.size(); i++) {
    if (i > 0) {
      joined += ",";
    }
    joined += names[i];
  }
  return joined;
}

bool readInt(const ASTNode &node, int64_t &out) {
  if (!node || node->getNodeType() != AST::Int) {
    return false;
  }
  out = std::static_pointer_cast<ValueNode>(node)->getIntValue();
  return true;
}

// An Int or a Real, as a Real
bool readNumber(const ASTNode &node, double &out) {
  if (!node ||
      (node->getNodeType() != AST::Int && node->getNodeType() != AST::Real)) {
    return false;
  }
  out = std::static_pointer_cast<ValueNode>(node)->toReal();
  return true;
}

std::string frameworkOf(const ASTNode &node) {
  ASTNode frameworkNode = node->getCompilerProperty("framework");
  if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
  }
  return std::string();
}

// An error located at `at` (file, line and columns).
void reportAt(std::vector<LangError> &errors, LangError::ErrorType type,
              const ASTNode &at, std::vector<std::string> tokens) {
  LangError error;
  at->copyLocationTo(error);
  error.type = type;
  error.errorTokens = std::move(tokens);
  errors.push_back(std::move(error));
}

// Warnings don't fail validation
bool hasNoErrors(const std::vector<LangError> &errors) {
  return std::none_of(errors.begin(), errors.end(), [](const LangError &e) {
    return e.severity == LangError::Error;
  });
}

// A wrong type for a property, located at the line of `at`.
void reportInvalidPortType(std::vector<LangError> &errors, const ASTNode &at,
                           std::vector<std::string> tokens) {
  LangError error;
  error.type = LangError::InvalidPortType;
  error.lineNumber = at->getLine();
  error.filename = at->getFilename();
  error.errorTokens = std::move(tokens);
  errors.push_back(std::move(error));
}

// A value that breaks a constraint:
// [entity type, property, constraint, value]
void reportConstraintFail(std::vector<LangError> &errors,
                          const std::shared_ptr<DeclarationNode> &declaration,
                          const std::string &portName,
                          const ASTNode &constrainDecl,
                          const ASTNode &portValue) {
  reportAt(errors, LangError::ConstraintFail, portValue,
           {declaration->getEntityType(), portName, AST::toText(constrainDecl),
            AST::toText(portValue)});
}

// A name as written, with its qualifier: Ns::Name
std::string writtenName(AST &node, const std::string &name) {
  std::string written;
  for (unsigned int i = 0; i < node.getScopeLevels(); i++) {
    written += node.getScopeAt(i) + "::";
  }
  return written + name;
}

// A port of a scope's owner: the module declaration, or the declaration of
// the module instance. Innermost scope first.
std::shared_ptr<DeclarationNode> findOwnerPort(const std::string &name,
                                               const ScopeStack &scopeStack) {
  for (auto scope = scopeStack.rbegin(); scope != scopeStack.rend(); scope++) {
    ASTNode owner = scope->first;
    if (owner && owner->getNodeType() == AST::Function) {
      owner = owner->getCompilerProperty("declaration");
    }
    if (!owner || owner->getNodeType() != AST::Declaration) {
      continue;
    }
    auto ports =
        std::static_pointer_cast<DeclarationNode>(owner)->getPropertyValue(
            "ports");
    if (!ports) {
      continue;
    }
    for (const ASTNode &port : ports->getChildren()) {
      if (port && port->getNodeType() == AST::Declaration &&
          std::static_pointer_cast<DeclarationNode>(port)->getName() == name) {
        return std::static_pointer_cast<DeclarationNode>(port);
      }
    }
  }
  return nullptr;
}

// A name in a scope: a declaration the scope holds, the tree's, or, when
// the name isn't qualified, a port of a scope's owner. Scopes list a
// callable's entities, and its ports are found from the callable.
std::shared_ptr<DeclarationNode>
findScopedDeclaration(const std::string &name, bool qualified,
                      const ScopeStack &scopeStack, ASTNode tree,
                      const std::vector<std::string> &namespaces,
                      const std::string &framework = "") {
  auto decl = ASTQuery::findDeclarationByName(name, scopeStack, tree,
                                              namespaces, framework);
  if (!decl && !qualified) {
    decl = findOwnerPort(name, scopeStack);
  }
  return decl;
}

// The declaration an alias stands for (`alias PlatformLoopDomain { entity:
// STM32LoopDomain }`), following aliases of aliases. Any other declaration,
// or an alias of a value rather than of an entity, is returned as it is.
std::shared_ptr<DeclarationNode>
followAliases(std::shared_ptr<DeclarationNode> decl,
              const ScopeStack &scopeStack, ASTNode tree,
              const std::string &framework) {
  std::set<const void *> visited;
  while (decl && decl->getEntityType() == "alias" &&
         visited.insert(decl.get()).second) {
    auto target = decl->getPropertyValue("entity");
    if (!target || (target->getNodeType() != AST::Entity &&
                    target->getNodeType() != AST::Array)) {
      break;
    }
    auto next = ASTQuery::findDeclarationByName(
        ASTQuery::getNodeName(target), scopeStack, tree,
        target->getNamespaceList(), framework);
    if (!next) {
      break;
    }
    decl = next;
  }
  return decl;
}

// The declaration a name refers to, looked up from the parent namespace.
std::shared_ptr<DeclarationNode>
findReferencedDecl(const ASTNode &node, const ScopeStack &scopeStack,
                   ASTNode tree, const std::vector<std::string> &parentNamespace,
                   const std::string &framework) {
  std::vector<std::string> namespaces = node->getNamespaceList();
  namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                    parentNamespace.end());
  auto decl = findScopedDeclaration(
      ASTQuery::getNodeName(node), !node->getNamespaceList().empty(),
      scopeStack, tree, namespaces, framework);
  return followAliases(decl, scopeStack, tree, framework);
}

// The type a declaration is an instance of; a type is its own type.
std::shared_ptr<DeclarationNode>
resolveTypeDecl(const std::shared_ptr<DeclarationNode> &decl,
                const ScopeStack &scopeStack, ASTNode tree,
                const std::vector<std::string> &parentNamespace,
                const std::string &framework) {
  if (decl->getEntityType() == "type" ||
      decl->getEntityType() == "platformEntity") {
    return decl;
  }
  auto typeDecl =
      ASTQuery::findTypeDeclaration(decl, scopeStack, tree, framework);
  if (!typeDecl) {
    typeDecl = ASTQuery::findTypeDeclarationByName(
        decl->getEntityType(), scopeStack, tree, parentNamespace, framework);
  }
  return typeDecl;
}

// Whether the type, or a type it inherits from, is one of `names`.
bool typeOrAncestorIn(const std::shared_ptr<DeclarationNode> &typeDecl,
                      const std::vector<std::string> &names,
                      const ScopeStack &scopeStack, ASTNode tree) {
  if (!typeDecl) {
    return false;
  }
  if (contains(names, typeDecl->getName())) {
    return true;
  }
  for (const auto &inherited :
       ASTQuery::getInheritedTypes(typeDecl, scopeStack, tree)) {
    if (contains(names, inherited->getName())) {
      return true;
    }
  }
  return false;
}

// Whether a member access reads a port's attribute (OutputPort.size), which
// `_PortProperty` matches.
bool isPortMember(const ASTNode &member, const ScopeStack &scopeStack,
                  ASTNode tree, const std::vector<std::string> &parentNamespace,
                  const std::string &framework) {
  auto access = std::static_pointer_cast<MemberAccessNode>(member);
  std::vector<std::string> namespaces = access->getNamespaceList();
  namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                    parentNamespace.end());
  auto decl = findScopedDeclaration(access->getEntity(),
                                    !access->getNamespaceList().empty(),
                                    scopeStack, tree, namespaces, framework);
  return decl && typeOrAncestorIn(resolveTypeDecl(decl, scopeStack, tree,
                                                  parentNamespace, framework),
                                  {"_Port"}, scopeStack, tree);
}

// Entities that hold a value, which `_Entity` matches. Modules, types, ports
// and domains are not values.
bool holdsValue(const std::string &entityType) {
  static const std::set<std::string> notValues = {
      "module",           "reaction",          "loop",
      "type",             "mainInputPort",     "mainOutputPort",
      "propertyInputPort", "propertyOutputPort", "port",
      "domainDefinition", "platformModule"};
  return notValues.count(entityType) == 0;
}

// The type name of a literal value, or "" for other nodes.
std::string literalTypeName(const ASTNode &node) {
  switch (node->getNodeType()) {
  case AST::String:
    return "_StringLiteral";
  case AST::Int:
    return "_IntLiteral";
  case AST::Real:
    return "_RealLiteral";
  case AST::Switch:
    return "_SwitchLiteral";
  default:
    return std::string();
  }
}

// A literal named in allowedTypes, written the way matchesAllowedType
// compares it: 3, 0.5, on, "text". "" for other nodes.
std::string literalAllowedName(const ASTNode &node) {
  auto value = [&]() { return std::static_pointer_cast<ValueNode>(node); };
  switch (node->getNodeType()) {
  case AST::Int:
    return std::to_string(value()->getIntValue());
  case AST::Real: {
    std::ostringstream ss;
    ss << value()->toReal();
    return ss.str();
  }
  case AST::Switch:
    return value()->getSwitchValue() ? "on" : "off";
  case AST::String:
    return "\"" + value()->getStringValue() + "\"";
  default:
    return std::string();
  }
}

// Whether `value` equals a number written in `names` (within 1e-6).
bool matchesNumberName(double value, const std::vector<std::string> &names) {
  for (const auto &name : names) {
    try {
      size_t idx = 0;
      double d = std::stod(name, &idx);
      if (idx == name.size() && std::abs(d - value) < 1e-6) {
        return true;
      }
    } catch (...) {
    }
  }
  return false;
}

std::string guardSubject(const std::shared_ptr<DeclarationNode> &constrainDecl,
                         const std::string &entityType) {
  return constrainDecl->getName().empty() ? entityType
                                          : constrainDecl->getName();
}

// Reports a ConstraintFail when multipleOf is not above zero.
template <typename T, typename ReadValue>
void checkPositiveMultipleOf(
    const std::shared_ptr<DeclarationNode> &constrainDecl,
    const std::string &entityType, ReadValue readValue,
    std::vector<LangError> &errors) {
  ASTNode multNode = constrainDecl->getPropertyValue("multipleOf");
  T value{};
  if (readValue(multNode, value) && value <= 0) {
    reportAt(errors, LangError::ConstraintFail, multNode,
             {guardSubject(constrainDecl, entityType), "multipleOf",
              "multipleOf must be greater than 0", std::to_string(value)});
  }
}

// Reports a ConstraintFail when the Int `minName` is above `maxName`.
void checkCountOrder(const std::shared_ptr<DeclarationNode> &constrainDecl,
                     const std::string &entityType, const std::string &minName,
                     const std::string &maxName,
                     std::vector<LangError> &errors) {
  ASTNode minNode = constrainDecl->getPropertyValue(minName);
  ASTNode maxNode = constrainDecl->getPropertyValue(maxName);
  int64_t minVal = 0;
  int64_t maxVal = 0;
  if (readInt(minNode, minVal) && readInt(maxNode, maxVal) && minVal > maxVal) {
    reportAt(errors, LangError::ConstraintFail, maxNode,
             {guardSubject(constrainDecl, entityType), minName + "/" + maxName,
              minName + " must be less than or equal to " + maxName,
              std::to_string(minVal) + " > " + std::to_string(maxVal)});
  }
}

// How constrainedInt and constrainedReal read and compare their numbers.
struct IntValues {
  using T = int64_t;
  static bool read(const ASTNode &node, T &out) { return readInt(node, out); }
  static bool isMultiple(T value, T step) { return value % step == 0; }
  static bool equal(T a, T b) { return a == b; }
};

struct RealValues {
  using T = double;
  static bool read(const ASTNode &node, T &out) {
    return readNumber(node, out);
  }
  static bool isMultiple(T value, T step) {
    double quotient = value / step;
    return std::abs(quotient - std::round(quotient)) <= 1e-6;
  }
  static bool equal(T a, T b) { return std::abs(a - b) < 1e-6; }
};

// Checks a number against a constrainedInt or constrainedReal. Returns false
// when the value is not a number of that kind.
template <typename Values>
bool checkNumericConstraints(
    const std::shared_ptr<DeclarationNode> &constrainDecl,
    const std::shared_ptr<DeclarationNode> &declaration,
    const std::string &portName, const ASTNode &portValue,
    std::vector<LangError> &errors) {
  using T = typename Values::T;
  T value{};
  if (!Values::read(portValue, value)) {
    return false;
  }
  auto limit = [&](const char *name, T &out) {
    return Values::read(constrainDecl->getPropertyValue(name), out);
  };
  auto fail = [&]() {
    reportConstraintFail(errors, declaration, portName, constrainDecl,
                         portValue);
  };
  T bound{};
  if (limit("maximum", bound) && value > bound) {
    fail();
  }
  if (limit("minimum", bound) && value < bound) {
    fail();
  }
  if (limit("exclusiveMaximum", bound) && value >= bound) {
    fail();
  }
  if (limit("exclusiveMinimum", bound) && value <= bound) {
    fail();
  }
  if (limit("multipleOf", bound) && bound > 0 &&
      !Values::isMultiple(value, bound)) {
    fail();
  }
  ASTNode allowedValues = constrainDecl->getPropertyValue("allowedValues");
  if (allowedValues && allowedValues->getNodeType() == AST::List &&
      !allowedValues->getChildren().empty()) {
    bool match = false;
    for (const auto &item : allowedValues->getChildren()) {
      T itemValue{};
      if (Values::read(item, itemValue) && Values::equal(itemValue, value)) {
        match = true;
        break;
      }
    }
    if (!match) {
      fail();
    }
  }
  return true;
}

// Reports a ConstraintFail when a constrained numeric type's lower bound
// (the tighter of minimum/exclusiveMinimum) is not below its upper bound
// (the tighter of maximum/exclusiveMaximum). readValue(node, out) returns
// false when the node is absent or not a number of the accepted kind.
template <typename T, typename ReadValue>
void checkBoundsOrder(const std::shared_ptr<DeclarationNode> &constrainDecl,
                      const std::string &entityType, ReadValue readValue,
                      std::vector<LangError> &errors) {
  struct Bound {
    bool present = false;
    T value{};
    bool exclusive = false;
    ASTNode node = nullptr;
  };
  // An exclusive bound replaces the inclusive one only when it is tighter.
  auto tighter = [&](const char *inclusiveName, const char *exclusiveName,
                     bool isLower) {
    Bound b;
    ASTNode incNode = constrainDecl->getPropertyValue(inclusiveName);
    if (readValue(incNode, b.value)) {
      b.present = true;
      b.node = incNode;
    }
    ASTNode exNode = constrainDecl->getPropertyValue(exclusiveName);
    T exVal{};
    if (readValue(exNode, exVal) &&
        (!b.present || (isLower ? exVal > b.value : exVal < b.value))) {
      b.present = true;
      b.value = exVal;
      b.exclusive = true;
      b.node = exNode;
    }
    return b;
  };
  const Bound lo = tighter("minimum", "exclusiveMinimum", true);
  const Bound hi = tighter("maximum", "exclusiveMaximum", false);
  if (!lo.present || !hi.present) {
    return;
  }
  const bool strict = lo.exclusive || hi.exclusive;
  if (strict ? lo.value < hi.value : lo.value <= hi.value) {
    return;
  }
  LangError error;
  (hi.node ? hi.node : lo.node)->copyLocationTo(error);
  error.type = LangError::ConstraintFail;
  error.errorTokens.push_back(constrainDecl->getName().empty()
                                  ? entityType
                                  : constrainDecl->getName());
  error.errorTokens.push_back("minimum/maximum");
  error.errorTokens.push_back(
      strict ? "minimum must be less than maximum when a bound is exclusive"
             : "minimum must be less than or equal to maximum");
  error.errorTokens.push_back(std::to_string(lo.value) +
                              (strict ? " >= " : " > ") +
                              std::to_string(hi.value));
  errors.push_back(error);
}

// Every property of a call must be a port of what it calls.
void checkCallPorts(FunctionNode &func,
                    const std::shared_ptr<DeclarationNode> &declaration,
                    const ScopeStack &scopeStack, ASTNode tree,
                    std::vector<LangError> &errors) {
  std::vector<std::string> validPorts =
      ASTQuery::getModulePortNames(declaration, scopeStack, tree);
  // A platform module takes format: as its first, String input
  // (Format(format: "{} #{}")), as the code generator does
  if (declaration && declaration->getEntityType() == "platformModule") {
    validPorts.push_back("format");
  }
  for (const auto &property : func.getProperties()) {
    if (!contains(validPorts, property->getName())) {
      LangError error;
      error.type = LangError::InvalidPort;
      error.lineNumber = func.getLine();
      error.errorTokens.push_back(func.getName());
      error.errorTokens.push_back(property->getName());
      error.filename = func.getFilename();
      errors.push_back(error);
    }
  }
}

// A constraint is a self-contained computation: the names it reads are looked
// up only among the members of its callable, while its calls are looked up
// like any other call, so they can come from the library.
void validateConstraintNode(const ASTNode &node, const ScopeStack &members,
                            const ScopeStack &scopeStack, ASTNode tree,
                            const std::vector<std::string> &parentNamespace,
                            const std::string &framework,
                            std::vector<LangError> &errors) {
  if (!node) {
    return;
  }
  auto checkMember = [&](AST &named, const std::string &name) {
    if (!findScopedDeclaration(name, !named.getNamespaceList().empty(),
                               members, nullptr, named.getNamespaceList())) {
      reportAt(errors, LangError::UndeclaredSymbol, node,
               {writtenName(named, name)});
    }
  };
  switch (node->getNodeType()) {
  case AST::Entity: {
    auto *entity = static_cast<EntityNode *>(node.get());
    checkMember(*entity, entity->getName());
    break;
  }
  case AST::Array: {
    auto *array = static_cast<ArrayNode *>(node.get());
    checkMember(*array, array->getName());
    break;
  }
  case AST::MemberAccess: {
    auto *member = static_cast<MemberAccessNode *>(node.get());
    checkMember(*member, member->getEntity());
    break;
  }
  case AST::Function: {
    auto *func = static_cast<FunctionNode *>(node.get());
    std::vector<std::string> namespaces = func->getNamespaceList();
    namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                      parentNamespace.end());
    auto declaration = ASTQuery::findDeclarationByName(
        func->getName(), scopeStack, tree, namespaces, framework);
    if (!declaration) {
      declaration = ASTQuery::findTypeDeclarationByName(
          func->getName(), scopeStack, tree, namespaces, framework);
    }
    if (!declaration) {
      reportAt(errors, LangError::UndeclaredSymbol, node,
               {writtenName(*func, func->getName())});
    } else {
      checkCallPorts(*func, declaration, scopeStack, tree, errors);
    }
    break;
  }
  default:
    break;
  }
  for (const ASTNode &child : node->getChildren()) {
    validateConstraintNode(child, members, scopeStack, tree, parentNamespace,
                           framework, errors);
  }
}

} // namespace

ASTValidation::ASTValidation() {}

ASTNode ASTValidation::getDefaultSchemaTree() {
  static std::string s_cachedRoot;
  static ASTNode s_defaultSchema = nullptr;
  std::string root = ASTFunctions::getDefaultStrideRoot();
  if (root != s_cachedRoot) {
    s_cachedRoot = root;
    s_defaultSchema = nullptr;
    if (!root.empty()) {
      std::filesystem::path libDir =
          std::filesystem::path(root) / "library" / "1.0";
      std::filesystem::path schemaPath = libDir / "Schema.stride";
      if (std::filesystem::exists(schemaPath)) {
        s_defaultSchema = AST::parseFile(schemaPath.string().c_str(), nullptr);
      }
      std::filesystem::path literalsPath = libDir / "Literals.stride";
      if (std::filesystem::exists(literalsPath)) {
        if (ASTNode literalsTree =
                AST::parseFile(literalsPath.string().c_str(), nullptr)) {
          if (!s_defaultSchema) {
            s_defaultSchema = std::make_shared<AST>(AST::None, "");
          }
          for (const auto &child : literalsTree->getChildren()) {
            s_defaultSchema->addChild(child);
          }
        }
      }
    }
  }
  return s_defaultSchema;
}

bool ASTValidation::validateData(ASTNode dataTree,
                                 std::vector<LangError> &errors,
                                 ASTNode schemaTree) {
  if (!dataTree) {
    return true;
  }

  // Only prepend default Schema.stride when no custom schema was provided and
  // the AST does not already carry preprocessed schema declarations.
  const bool hasPreprocessedSchema =
      ASTQuery::findTypeDeclarationByName("type", {}, dataTree) != nullptr;
  ASTNode defaultSchema =
      (!schemaTree && hasPreprocessedSchema) ? nullptr : getDefaultSchemaTree();
  ASTNode contextTree = dataTree;
  ScopeStack scopeStack;

  if (schemaTree || defaultSchema) {
    contextTree = std::make_shared<AST>(AST::None, "");
    if (defaultSchema) {
      for (const auto &child : defaultSchema->getChildren()) {
        contextTree->addChild(child);
      }
      scopeStack.push_back({defaultSchema, defaultSchema->getChildren()});
    }
    if (schemaTree) {
      for (const auto &child : schemaTree->getChildren()) {
        contextTree->addChild(child);
      }
      scopeStack.push_back({schemaTree, schemaTree->getChildren()});
    }
    for (const auto &child : dataTree->getChildren()) {
      contextTree->addChild(child);
    }
  }

  std::set<const void *> processedNodes;
  if (schemaTree || defaultSchema) {
    for (const auto &child : dataTree->getChildren()) {
      validateTypes(child, errors, scopeStack, contextTree, {}, "",
                    &processedNodes);
    }
    if (dataTree->getChildren().empty() &&
        (dataTree->getNodeType() == AST::Declaration ||
         dataTree->getNodeType() == AST::ArrayDeclaration)) {
      validateTypes(dataTree, errors, scopeStack, contextTree, {}, "",
                    &processedNodes);
    }
  } else {
    validateTypes(dataTree, errors, scopeStack, contextTree, {}, "",
                  &processedNodes);
  }

  return hasNoErrors(errors);
}

namespace {
void validateDataTypesInTree(const ASTNode &tree, const ASTNode &contextTree,
                             std::vector<LangError> &errors);
}

bool ASTValidation::validatePipeline(ASTNode tree,
                                     std::vector<LangError> &errors,
                                     ScopeStack scopeStack,
                                     ASTNode schemaTree) {
  (void)scopeStack;
  if (!tree) {
    return true;
  }
  ASTNode contextTree = tree;
  if (schemaTree) {
    contextTree = std::make_shared<AST>(AST::None, "");
    for (const auto &child : schemaTree->getChildren()) {
      contextTree->addChild(child);
    }
    for (const auto &child : tree->getChildren()) {
      contextTree->addChild(child);
    }
  }
  validateShadowing(tree, errors);
  validateDataTypesInTree(tree, contextTree, errors);
  return hasNoErrors(errors);
}

bool ASTValidation::validate(ASTNode tree, std::vector<LangError> &errors,
                             ValidationMode mode, ASTNode schemaTree) {
  if (!tree) {
    return true;
  }
  if (mode == ValidationMode::DataOnly) {
    return validateData(tree, errors, schemaTree);
  } else if (mode == ValidationMode::Pipeline) {
    return validatePipeline(tree, errors, {}, schemaTree);
  } else {
    bool dataOk = validateData(tree, errors, schemaTree);
    bool pipeOk = validatePipeline(tree, errors, {}, schemaTree);
    return dataOk && pipeOk;
  }
}

std::vector<LangError> ASTValidation::validate(ASTNode tree) {
  std::vector<LangError> errors;
  validate(tree, errors, ValidationMode::All, nullptr);
  return errors;
}

std::vector<LangError> ASTValidation::validate(ASTNode tree,
                                               ValidationMode mode,
                                               ASTNode schemaTree) {
  std::vector<LangError> errors;
  validate(tree, errors, mode, schemaTree);
  return errors;
}

namespace {

bool isDeclarationNode(const ASTNode &node) {
  return node && (node->getNodeType() == AST::Declaration ||
                  node->getNodeType() == AST::ArrayDeclaration);
}

// Declaration named name in any enclosing scope frame.
std::shared_ptr<DeclarationNode>
findEnclosingDeclaration(const std::string &name, const ScopeStack &scope,
                         const ASTNode &self) {
  for (const auto &frame : scope) {
    for (const auto &node : frame.second) {
      if (node == self || !isDeclarationNode(node)) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getName() == name) {
        return decl;
      }
    }
  }
  return nullptr;
}

void validateShadowingInScope(ScopeStack &scope, const ASTNode &tree,
                              std::vector<LangError> &errors) {
  // Copy: recursion pushes frames, which may reallocate the stack.
  const auto nodes = scope.back().second;
  for (const auto &node : nodes) {
    if (!isDeclarationNode(node)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    auto blocks = decl->getPropertyValue("entities");
    if (!blocks || blocks->getNodeType() != AST::List) {
      continue;
    }
    // Inheritance is declared on the type (e.g. _Reaction), not the instance.
    auto typeDecl = ASTQuery::findTypeDeclaration(decl, scope, tree);
    if (typeDecl && ASTQuery::isCodeGenerator(typeDecl, scope, tree) &&
        ASTQuery::isDomainMember(typeDecl, scope, tree)) {
      for (const auto &block : blocks->getChildren()) {
        if (!isDeclarationNode(block)) {
          continue;
        }
        auto blockDecl = std::static_pointer_cast<DeclarationNode>(block);
        auto shadowed =
            findEnclosingDeclaration(blockDecl->getName(), scope, block);
        if (shadowed) {
          LangError error;
          error.type = LangError::ShadowedSymbol;
          blockDecl->copyLocationTo(error);
          error.errorTokens = {blockDecl->getName(), decl->getName(),
                               shadowed->getFilename(),
                               std::to_string(shadowed->getLine())};
          errors.push_back(error);
        }
      }
    }
    // Nested code generators see these blocks as their parent scope.
    scope.push_back({node, blocks->getChildren()});
    validateShadowingInScope(scope, tree, errors);
    scope.pop_back();
  }
}

} // namespace

void ASTValidation::validateShadowing(ASTNode tree,
                                      std::vector<LangError> &errors) {
  if (!tree) {
    return;
  }
  ScopeStack scope{{nullptr, tree->getChildren()}};
  validateShadowingInScope(scope, tree, errors);
}

namespace {

void addDataTypeError(const ASTNode &node, const std::string &name,
                      const std::string &reason,
                      std::vector<LangError> &errors) {
  LangError error;
  error.type = LangError::InvalidDataType;
  if (node) {
    node->copyLocationTo(error);
  }
  error.errorTokens = {name, reason};
  errors.push_back(error);
}

bool isNone(const ASTNode &node) {
  return !node || node->getNodeType() == AST::None;
}

// Declared data types and aliases of them, and the builtin names even when a
// block that takes their name keeps the declaration out of the tree.
bool isDataType(const std::string &name, const ASTNode &tree) {
  return DataTypes::isDataTypeName(name) &&
         DataTypes::resolve(name, tree).valid();
}

bool isSchemaTypeName(const std::string &name, const ASTNode &tree) {
  if (name.empty() || name[0] != '_') {
    return false;
  }
  if (ASTQuery::findTypeClass(name, tree)) {
    return true;
  }
  auto decl = ASTQuery::findDeclarationByName(name, {}, tree);
  return decl && decl->getEntityType() == "type";
}

// Entity names listed in an allowedTypes value, including those inside
// constrainedList and constrainedEntity.
void collectAllowedTypeNames(const ASTNode &allowed,
                             std::vector<ASTNode> &names) {
  if (!allowed) {
    return;
  }
  if (allowed->getNodeType() == AST::Entity) {
    names.push_back(allowed);
  } else if (allowed->getNodeType() == AST::List) {
    for (const auto &child : allowed->getChildren()) {
      collectAllowedTypeNames(child, names);
    }
  } else if (allowed->getNodeType() == AST::Declaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(allowed);
    collectAllowedTypeNames(decl->getPropertyValue("allowed"), names);
  }
}

void validateFrameworkDataType(const std::shared_ptr<DeclarationNode> &decl,
                               const ASTNode &tree,
                               std::vector<LangError> &errors) {
  const auto &name = decl->getName();
  if (!DataTypes::isDataTypeName(name)) {
    addDataTypeError(decl, name,
                     "Data type names can't start with '_', which marks "
                     "schema types.",
                     errors);
    return;
  }
  auto kind = decl->getPropertyValue("kind");
  auto bits = decl->getPropertyValue("bits");
  if (!kind || kind->getNodeType() != AST::String) {
    addDataTypeError(decl, name,
                     "A data type needs a kind (\"integer\", \"float\", "
                     "\"switch\" or \"string\"). Other names for a type "
                     "are aliases: alias " +
                         name + " { entity: Int32 }",
                     errors);
    return;
  }
  auto kindName = std::static_pointer_cast<ValueNode>(kind)->getStringValue();
  int64_t bitCount = -1;
  if (bits && bits->getNodeType() == AST::Int) {
    bitCount = std::static_pointer_cast<ValueNode>(bits)->getIntValue();
  }
  if (kindName == "integer") {
    if (bitCount != 8 && bitCount != 16 && bitCount != 32 && bitCount != 64) {
      addDataTypeError(decl, name, "Integer types need bits: 8, 16, 32 or 64.",
                       errors);
    } else if (name != DataTypes::fixedTypeName(DataTypes::Kind::Integer,
                                                bitCount, true) &&
               name != DataTypes::fixedTypeName(DataTypes::Kind::Integer,
                                                bitCount, false)) {
      // The name is the only place the sign is set
      addDataTypeError(
          decl, name,
          "An integer type with bits: " + std::to_string(bitCount) +
              " must be named Int" + std::to_string(bitCount) +
              " (signed) or UInt" + std::to_string(bitCount) +
              " (unsigned). Declare other names as an alias.",
          errors);
    }
  } else if (kindName == "float") {
    if (bitCount != 32 && bitCount != 64) {
      addDataTypeError(decl, name, "Float types need bits: 32 or 64.", errors);
    } else if (name != DataTypes::fixedTypeName(DataTypes::Kind::Float,
                                                bitCount, true)) {
      addDataTypeError(decl, name,
                       "A float type with bits: " + std::to_string(bitCount) +
                           " must be named Float" + std::to_string(bitCount) +
                           ". Declare other names as an alias.",
                       errors);
    }
  } else if (kindName == "switch" || kindName == "string") {
    if (!isNone(bits)) {
      addDataTypeError(decl, name, "Switch and string types take no bits.",
                       errors);
    }
  } else {
    addDataTypeError(decl, name,
                     "Unknown kind '" + kindName +
                         "'. Use \"integer\", \"float\", \"switch\" or "
                         "\"string\".",
                     errors);
  }
}

// Aliases of data types follow the naming of data types. Any alias that
// leads back to itself is an error.
void validateAlias(const std::shared_ptr<DeclarationNode> &decl,
                   const ASTNode &tree, std::vector<LangError> &errors) {
  std::vector<std::string> chain = {decl->getName()};
  auto current = decl;
  while (current && current->getEntityType() == "alias") {
    auto entity = current->getPropertyValue("entity");
    if (!entity || entity->getNodeType() != AST::Entity) {
      return; // An alias of a value, e.g. PlatformRate
    }
    auto next = ASTQuery::getNodeName(entity);
    if (std::find(chain.begin(), chain.end(), next) != chain.end()) {
      std::string path;
      for (const auto &name : chain) {
        path += name + " -> ";
      }
      addDataTypeError(decl, decl->getName(),
                       "The alias leads back to itself: " + path + next + ".",
                       errors);
      return;
    }
    chain.push_back(next);
    current = ASTQuery::findDeclarationByName(next, {}, tree);
  }
  if (isDataType(chain.back(), tree) &&
      !DataTypes::isDataTypeName(decl->getName())) {
    addDataTypeError(decl, decl->getName(),
                     "Aliases of data types can't start with '_', which marks "
                     "schema types.",
                     errors);
  }
}

void validateTypeClass(const std::shared_ptr<DeclarationNode> &decl,
                       const ASTNode &tree, std::vector<LangError> &errors) {
  if (DataTypes::isDataTypeName(decl->getName())) {
    addDataTypeError(decl, decl->getName(),
                     "typeClass names must start with '_', which marks "
                     "schema types.",
                     errors);
  }
  auto types = decl->getPropertyValue("types");
  if (!types) {
    return;
  }
  // A typeClass groups either data types (_NumericTypes) or constants, which
  // makes an enumeration a schema can use as allowedTypes (_PinPulls lists
  // PullNone, PullUp and PullDown). It can't mix the two.
  bool listsDataTypes = false;
  bool listsConstants = false;
  for (const auto &member : types->getChildren()) {
    auto memberName = ASTQuery::getNodeName(member);
    if (member->getNodeType() == AST::Entity) {
      if (isDataType(memberName, tree)) {
        listsDataTypes = true;
        continue;
      }
      auto memberDecl = ASTQuery::findDeclarationByName(
          memberName, {}, tree, member->getNamespaceList());
      if (memberDecl && memberDecl->getEntityType() == "constant") {
        listsConstants = true;
        continue;
      }
    }
    addDataTypeError(member, memberName,
                     "typeClass '" + decl->getName() +
                         "' can only list data types, or constants.",
                     errors);
  }
  if (listsDataTypes && listsConstants) {
    addDataTypeError(decl, decl->getName(),
                     "typeClass '" + decl->getName() +
                         "' lists both data types and constants. List only "
                         "one kind.",
                     errors);
  }
}

void validateSchemaType(const std::shared_ptr<DeclarationNode> &decl,
                        const ASTNode &tree, std::vector<LangError> &errors) {
  if (DataTypes::isDataTypeName(decl->getName())) {
    addDataTypeError(decl, decl->getName(),
                     "type names must start with '_', which marks schema "
                     "types.",
                     errors);
  }
  auto properties = decl->getPropertyValue("properties");
  if (!properties) {
    return;
  }
  for (const auto &property : properties->getChildren()) {
    if (property->getNodeType() != AST::Declaration) {
      continue;
    }
    auto propertyDecl = std::static_pointer_cast<DeclarationNode>(property);
    std::vector<ASTNode> allowedNames;
    collectAllowedTypeNames(propertyDecl->getPropertyValue("allowedTypes"),
                            allowedNames);
    for (const auto &allowed : allowedNames) {
      auto allowedName = ASTQuery::getNodeName(allowed);
      if (isDataType(allowedName, tree)) {
        addDataTypeError(allowed, allowedName,
                         "allowedTypes in '" + decl->getName() +
                             "' lists a data type. List a typeClass such as "
                             "_NumericTypes instead.",
                         errors);
      }
    }
  }
}

// Checks the type property and the name of decl and of the blocks it
// declares.
void validateDeclarationDataTypes(const std::shared_ptr<DeclarationNode> &decl,
                                  const ASTNode &tree,
                                  std::vector<LangError> &errors,
                                  std::set<const void *> &visited) {
  if (!visited.insert(decl.get()).second) {
    return;
  }
  const auto &entityType = decl->getEntityType();
  if (entityType == "frameworkDataType" || entityType == "typeClass" ||
      entityType == "type" || entityType == "alias") {
    return;
  }
  if (isDataType(decl->getName(), tree)) {
    addDataTypeError(decl, decl->getName(),
                     "This name belongs to a data type. Rename the " +
                         entityType + ".",
                     errors);
  }
  auto type = decl->getPropertyValue("type");
  if (type && type->getNodeType() == AST::Entity) {
    auto typeName = ASTQuery::getNodeName(type);
    if (isSchemaTypeName(typeName, tree)) {
      addDataTypeError(type, typeName,
                       "It is a schema type, not a data type. Use a data "
                       "type such as Int or Real.",
                       errors);
    }
  }
  for (const auto &property : decl->getProperties()) {
    auto value = property->getValue();
    if (!value) {
      continue;
    }
    std::vector<ASTNode> children;
    if (value->getNodeType() == AST::List) {
      children = value->getChildren();
    } else {
      children.push_back(value);
    }
    for (const auto &child : children) {
      if (isDeclarationNode(child)) {
        validateDeclarationDataTypes(
            std::static_pointer_cast<DeclarationNode>(child), tree, errors,
            visited);
      }
    }
  }
}

void validateDataTypesInTree(const ASTNode &tree, const ASTNode &contextTree,
                             std::vector<LangError> &errors) {
  if (!tree) {
    return;
  }
  ASTNode lookupTree = contextTree ? contextTree : tree;
  std::set<const void *> visited;
  for (const auto &node : tree->getChildren()) {
    if (!isDeclarationNode(node)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "frameworkDataType") {
      validateFrameworkDataType(decl, lookupTree, errors);
    } else if (decl->getEntityType() == "typeClass") {
      validateTypeClass(decl, lookupTree, errors);
    } else if (decl->getEntityType() == "type") {
      validateSchemaType(decl, lookupTree, errors);
    } else if (decl->getEntityType() == "alias") {
      validateAlias(decl, lookupTree, errors);
    } else {
      validateDeclarationDataTypes(decl, lookupTree, errors, visited);
    }
  }
}

} // namespace

void ASTValidation::validateDataTypes(ASTNode tree,
                                      std::vector<LangError> &errors) {
  validateDataTypesInTree(tree, tree, errors);
}

void ASTValidation::validateTypes(ASTNode node, std::vector<LangError> &errors,
                                  ScopeStack scopeStack, ASTNode tree,
                                  std::vector<std::string> parentNamespace,
                                  std::string currentFramework,
                                  std::set<const void *> *processedNodes) {
  if (!node) {
    return;
  }
  std::set<const void *> localProcessed;
  if (!processedNodes) {
    processedNodes = &localProcessed;
  }
  if (processedNodes->count(node.get()) > 0) {
    return;
  }
  processedNodes->insert(node.get());

  // The entity of `entity.property`, looked up from the parent namespace
  auto memberEntity =
      [&](const std::shared_ptr<MemberAccessNode> &memberAccess)
      -> std::shared_ptr<DeclarationNode> {
    if (memberAccess->getEntity().empty() ||
        memberAccess->getPropertyName().empty()) {
      return nullptr;
    }
    std::vector<std::string> namespaces = memberAccess->getNamespaceList();
    namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                      parentNamespace.end());
    // Through an alias, the members are the aliased entity's
    return followAliases(
        findScopedDeclaration(memberAccess->getEntity(),
                              !memberAccess->getNamespaceList().empty(),
                              scopeStack, tree, namespaces, currentFramework),
        scopeStack, tree, currentFramework);
  };
  // Stream writes are only allowed to writeable properties
  auto checkMemberWrite = [&](const ASTNode &dest) {
    if (!dest || dest->getNodeType() != AST::MemberAccess) {
      return;
    }
    auto memberAccess = std::static_pointer_cast<MemberAccessNode>(dest);
    auto entityDecl = memberEntity(memberAccess);
    if (entityDecl &&
        !ASTQuery::isWriteableProperty(entityDecl,
                                       memberAccess->getPropertyName(),
                                       scopeStack, tree)) {
      reportAt(errors, LangError::ReadOnlyPort, dest,
               {entityDecl->getEntityType(), memberAccess->getPropertyName()});
    }
  };
  // Every name (entity, array or call) is looked up the same way: from the
  // parent namespace, in the current framework, then as a type.
  auto findNamed = [&](AST &named, const std::string &name)
      -> std::shared_ptr<DeclarationNode> {
    std::vector<std::string> namespaces = named.getNamespaceList();
    namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                      parentNamespace.end());
    auto declaration = findScopedDeclaration(
        name, !named.getNamespaceList().empty(), scopeStack, tree, namespaces,
        currentFramework);
    if (!declaration) {
      declaration = ASTQuery::findTypeDeclarationByName(
          name, scopeStack, tree, namespaces, currentFramework);
    }
    return declaration;
  };
  auto reportUndeclared = [&](const std::string &name) {
    // A type the compiler could not name yet (an expression on a signal
    // without type:) is not a symbol the program wrote
    if (name.empty()) {
      return;
    }
    reportAt(errors, LangError::UndeclaredSymbol, node, {name});
  };

  if (node->getNodeType() == AST::ArrayDeclaration ||
      node->getNodeType() == AST::Declaration) {
    validateTypesForDeclaration(std::static_pointer_cast<DeclarationNode>(node),
                                scopeStack, errors, tree, currentFramework,
                                processedNodes);
    return; // Children have been processed with correct scopes.
  } else if (node->getNodeType() == AST::Stream) {
    // Each write target is the left of the next stream section, or the end
    ASTNode cur = node;
    while (cur && cur->getNodeType() == AST::Stream) {
      ASTNode right = std::static_pointer_cast<StreamNode>(cur)->getRight();
      ASTNode dest = right && right->getNodeType() == AST::Stream
                         ? std::static_pointer_cast<StreamNode>(right)->getLeft()
                         : right;
      if (dest && dest->getNodeType() == AST::List) {
        for (const auto &elem : dest->getChildren()) {
          checkMemberWrite(elem);
        }
      } else {
        checkMemberWrite(dest);
      }
      cur = right;
    }
  } else if (node->getNodeType() == AST::MemberAccess) {
    auto memberAccess = std::static_pointer_cast<MemberAccessNode>(node);
    auto entityDecl = memberEntity(memberAccess);
    if (entityDecl && memberAccess->getPropertyName() != "size") {
      auto member = resolveMemberAccess(node, scopeStack, tree, parentNamespace,
                                        currentFramework);
      if (member.entityFound && !member.found &&
          !isPortMember(node, scopeStack, tree, parentNamespace,
                        currentFramework)) {
        reportAt(errors, LangError::InvalidPort, node,
                 {entityDecl->getEntityType(), memberAccess->getPropertyName()});
      }
    }
    if (entityDecl &&
        !ASTQuery::isPublicProperty(entityDecl, memberAccess->getPropertyName(),
                                    scopeStack, tree)) {
      reportAt(errors, LangError::PrivatePort, node,
               {entityDecl->getEntityType(), memberAccess->getPropertyName()});
    }
  } else if (node->getNodeType() == AST::Entity) {
    EntityNode *entity = static_cast<EntityNode *>(node.get());
    if (!findNamed(*entity, entity->getName())) {
      reportUndeclared(writtenName(*entity, entity->getName()));
    }
  } else if (node->getNodeType() == AST::Array) {
    ArrayNode *arrayNode = static_cast<ArrayNode *>(node.get());
    if (!findNamed(*arrayNode, arrayNode->getName())) {
      reportUndeclared(writtenName(*arrayNode, arrayNode->getName()));
    }
  } else if (node->getNodeType() == AST::Function) {
    FunctionNode *func = static_cast<FunctionNode *>(node.get());
    auto declaration = findNamed(*func, func->getName());
    if (!declaration) {
      reportUndeclared(writtenName(*func, func->getName()));
    } else {
      checkCallPorts(*func, declaration, scopeStack, tree, errors);
    }
  }

  for (const ASTNode &childNode : node->getChildren()) {
    validateTypes(childNode, errors, scopeStack, tree, {}, currentFramework,
                  processedNodes);
  }
}

bool ASTValidation::isValidStringProperty(std::shared_ptr<DeclarationNode> decl,
                                          std::string propertyName,
                                          bool optional, bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::String) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a string" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidSwitchProperty(std::shared_ptr<DeclarationNode> decl,
                                          std::string propertyName,
                                          bool optional, bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::Switch) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a switch" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidIntProperty(std::shared_ptr<DeclarationNode> decl,
                                       std::string propertyName, bool optional,
                                       bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::Int) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be an integer" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidRealProperty(std::shared_ptr<DeclarationNode> decl,
                                        std::string propertyName, bool optional,
                                        bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::Real) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a real" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidNumberProperty(std::shared_ptr<DeclarationNode> decl,
                                          std::string propertyName,
                                          bool optional, bool verbose) {
  auto isNumber = isValidIntProperty(decl, propertyName, optional, false) ||
                  isValidRealProperty(decl, propertyName, optional, false);
  if (verbose && !isNumber) {
    LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a number" << std::endl;
  }
  return isNumber;
}

bool ASTValidation::isValidEntityProperty(std::shared_ptr<DeclarationNode> decl,
                                          std::string propertyName,
                                          bool optional, bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::Entity) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a name" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidNoneProperty(std::shared_ptr<DeclarationNode> decl,
                                        std::string propertyName, bool optional,
                                        bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::None) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be none" << std::endl;
    }
    return false;
  }
  return true;
}

bool ASTValidation::isValidDeclarationProperty(
    std::shared_ptr<DeclarationNode> decl, std::string propertyName,
    bool optional, bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::Declaration) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a declaration" << std::endl;
    }
    return false;
  } /*else {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (objectTypes.size() == 0) {
      return true;
    }
    if (std::find(objectTypes.begin(), objectTypes.end(), decl->getEntityType())
        == objectTypes.end()) {
      if (verbose) {
        LOG_ERROR() << "Failed " << propertyName
  << std::endl;
      }
    }
    return false;
  }*/
  return true;
}

bool ASTValidation::isValidOr(
    std::function<bool(std::shared_ptr<DeclarationNode>, std::string, bool,
                       bool)>
        func1,
    std::function<bool(std::shared_ptr<DeclarationNode>, std::string, bool,
                       bool)>
        func2,
    std::shared_ptr<DeclarationNode> decl, std::string propertyName,
    bool optional, bool verbose) {
  bool valid1 = func1(decl, propertyName, true, false);
  bool valid2 = func2(decl, propertyName, true, false);
  return valid1 || valid2;
}

bool ASTValidation::isValidListProperty(
    std::shared_ptr<DeclarationNode> decl, std::string propertyName,
    std::function<bool(ASTNode)> validateElement, bool optional, bool verbose) {
  auto node = decl->getPropertyValue(propertyName);
  if (!node && optional) {
    return true;
  } else if (!node || node->getNodeType() != AST::List) {
    if (verbose) {
      LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                  << decl->getName() << "." << propertyName
                  << " must be a list" << std::endl;
    }
    return false;
  }
  if (!optional) {
    for (const auto &busName : node->getChildren()) {
      if (!validateElement(busName)) {
        if (verbose) {
          LOG_ERROR() << decl->getFilename() << ":" << decl->getLine() << ": "
                    << decl->getName() << "." << propertyName
                    << " has an invalid element: " << busName->toText()
                    << std::endl;
        }
        return false;
      }
    }
  }
  return true;
}

void ASTValidation::validateInheritance(
    std::shared_ptr<DeclarationNode> decl, ScopeStack scopeStack,
    std::vector<LangError> &errors, ASTNode tree,
    std::string currentFramework) {
  auto inheritsProp = decl->getPropertyValue("inherits");
  if (!inheritsProp) {
    return;
  }
  auto checkInherited = [&](const ASTNode &child) {
    if (!child || child->getNodeType() != AST::Entity) {
      return;
    }
    auto inheritsEntity = std::static_pointer_cast<EntityNode>(child);
    std::string parentName = inheritsEntity->getName();
    std::vector<std::string> namespaces = inheritsEntity->getNamespaceList();
    auto parentDecl = ASTQuery::findDeclarationByName(
        parentName, scopeStack, tree, namespaces, currentFramework);
    if (!parentDecl) {
      parentDecl = ASTQuery::findTypeDeclarationByName(
          parentName, scopeStack, tree, namespaces, currentFramework);
    }
    if (parentDecl && ASTQuery::isFinalType(parentDecl)) {
      LangError error;
      error.type = LangError::InheritedFinalType;
      child->copyLocationTo(error);
      error.errorTokens.push_back(parentName);
      error.errorTokens.push_back(decl->getName());
      errors.push_back(error);
    }
  };

  if (inheritsProp->getNodeType() == AST::List) {
    for (const auto &elem : inheritsProp->getChildren()) {
      checkInherited(elem);
    }
  } else if (inheritsProp->getNodeType() == AST::Entity) {
    checkInherited(inheritsProp);
  }
}

// Checks the properties written in one declaration against its type.
struct ASTValidation::PortCheck {
  std::shared_ptr<DeclarationNode> decl;        // the declaration checked
  std::shared_ptr<DeclarationNode> declaration; // its type
  const std::string &blockType;
  const ScopeStack &scopeStack;
  ASTNode tree;
  const std::string &currentFramework;
  std::vector<LangError> &errors;

  // Read only properties (writeable: off) are set by the compiler. Only
  // defaults filled in by the compiler may be present.
  void checkNotReadOnly(const std::shared_ptr<PropertyNode> &port,
                        const std::vector<ASTNode> &typeProperties) const {
    if (port->getCompilerProperty("defaultFilled")) {
      return;
    }
    for (const auto &typeProperty : typeProperties) {
      auto propertyDecl = std::static_pointer_cast<DeclarationNode>(typeProperty);
      auto nameNode = propertyDecl->getPropertyValue("name");
      auto writeableNode = propertyDecl->getPropertyValue("writeable");
      if (nameNode && nameNode->getNodeType() == AST::String &&
          std::static_pointer_cast<ValueNode>(nameNode)->getStringValue() ==
              port->getName() &&
          writeableNode && writeableNode->getNodeType() == AST::Switch &&
          !std::static_pointer_cast<ValueNode>(writeableNode)
               ->getSwitchValue()) {
        reportAt(errors, LangError::ReadOnlyPort, port,
                 {blockType, port->getName()});
      }
    }
  }

  void checkPort(const std::shared_ptr<PropertyNode> &port) const {
    const std::string portName = port->getName();
    std::vector<ASTNode> portTypesList = ASTQuery::getValidTypesForPort(
        declaration, portName, scopeStack, tree);
    if (portTypesList.empty()) {
      reportAt(errors, LangError::InvalidPort, port, {blockType, portName});
      return;
    }
    ASTNode portValue = port->getValue();
    if (!portValue) {
      return;
    }
    std::vector<std::string> validTypeNames = getValidTypeNames(
        portTypesList, scopeStack, tree, {}, currentFramework);
    bool portExpectsList = portExpectsListType(portTypesList);
    bool valueIsCollection = isCollectionNode(
        portValue, scopeStack, tree, decl->getNamespaceList(), currentFramework);
    if (contains(validTypeNames, "_Entity") &&
        portValue->getNodeType() == AST::Entity) {
      valueIsCollection = false;
    }
    bool isArrayOrGenerator = decl->getNodeType() == AST::ArrayDeclaration ||
                              ASTQuery::isGenerator(decl);
    if (isArrayOrGenerator && !portExpectsList &&
        portValue->getNodeType() == AST::List) {
      // One value per element of the array
      checkArrayInitList(portName, portValue, portTypesList, validTypeNames);
      return;
    }

    bool allowsCollection = portExpectsList || contains(validTypeNames, "_List");
    bool allowsScalar = false;
    for (const auto &typeName : validTypeNames) {
      allowsScalar |= typeName != "_List";
    }
    if (valueIsCollection && !allowsCollection) {
      reportInvalidPortType(errors, port,
                            {blockType, portName, "_List",
                             joinNames(validTypeNames)});
    } else if (!valueIsCollection && !allowsScalar) {
      reportInvalidPortType(
          errors, port,
          {blockType, portName,
           getTypeName(portValue, scopeStack, tree, {}, currentFramework),
           "_List"});
    } else if (valueIsCollection) {
      for (const auto &validType : portTypesList) {
        if (validType->getNodeType() == AST::Declaration) {
          auto constrainDecl = std::static_pointer_cast<DeclarationNode>(validType);
          if (constrainDecl->getEntityType() == "constrainedList") {
            validateConstrainedList(constrainDecl, declaration, portName,
                                    portValue, errors, scopeStack, tree, {},
                                    currentFramework);
          }
        }
      }
    } else {
      checkScalarConstraints(portTypesList, portName, portValue);
      warnUncheckedMember(portName, portValue, validTypeNames);
      if (!typeAllowed(portValue, validTypeNames)) {
        reportInvalidPortType(errors, port,
                              {blockType, portName, displayType(portValue),
                               joinNames(validTypeNames)});
      }
    }
  }

  void checkArrayInitList(const std::string &portName, const ASTNode &portValue,
                          const std::vector<ASTNode> &portTypesList,
                          const std::vector<std::string> &validTypeNames) const {
    int declaredSize =
        ASTQuery::getEntityDeclaredSize(decl, scopeStack, tree, nullptr);
    if (declaredSize > 0 &&
        static_cast<int>(portValue->getChildren().size()) != declaredSize) {
      reportAt(errors, LangError::ArraySizeMismatch, portValue, {});
    }
    for (const auto &elem : portValue->getChildren()) {
      checkScalarConstraints(portTypesList, portName, elem);
      if (!typeAllowed(elem, validTypeNames)) {
        reportInvalidPortType(
            errors, elem,
            {blockType, portName,
             getTypeName(elem, scopeStack, tree, {}, currentFramework),
             joinNames(validTypeNames)});
      }
    }
  }

  // The constraints of constrainedInt, Real, String and Entity types
  void checkScalarConstraints(const std::vector<ASTNode> &portTypesList,
                              const std::string &portName,
                              const ASTNode &value) const {
    for (const auto &validType : portTypesList) {
      if (validType->getNodeType() != AST::Declaration) {
        continue;
      }
      auto constrainDecl = std::static_pointer_cast<DeclarationNode>(validType);
      const std::string constraintType = constrainDecl->getEntityType();
      if (constraintType == "constrainedInt") {
        validateConstrainedInt(constrainDecl, declaration, portName, value,
                               errors);
      } else if (constraintType == "constrainedReal") {
        validateConstrainedReal(constrainDecl, declaration, portName, value,
                                errors);
      } else if (constraintType == "constrainedString") {
        validateConstrainedString(constrainDecl, declaration, portName, value,
                                  errors);
      } else if (constraintType == "constrainedEntity") {
        validateConstrainedEntity(constrainDecl, declaration, portName, value,
                                  errors, scopeStack, tree,
                                  decl->getNamespaceList(), currentFramework);
      }
    }
  }

  // A member whose property allows _Any is taken by any port, but nothing
  // is known of its type, which a warning says
  void warnUncheckedMember(const std::string &portName, const ASTNode &value,
                           const std::vector<std::string> &validTypeNames) const {
    if (!value || value->getNodeType() != AST::MemberAccess ||
        contains(validTypeNames, "_Any") ||
        contains(validTypeNames, "_MemberAccess")) {
      return;
    }
    auto member =
        resolveMemberAccess(value, scopeStack, tree, {}, currentFramework);
    if (member.value || !member.found || !contains(member.types, "_Any") ||
        memberTypesMatch(member.types, validTypeNames, scopeStack, tree, {},
                         currentFramework)) {
      return;
    }
    auto access = std::static_pointer_cast<MemberAccessNode>(value);
    LangError warning;
    value->copyLocationTo(warning);
    warning.type = LangError::UncheckedMemberType;
    warning.severity = LangError::Warning;
    warning.errorTokens = {access->getEntity() + "." +
                               access->getPropertyName(),
                           blockType, portName};
    errors.push_back(std::move(warning));
  }

  bool typeAllowed(const ASTNode &value,
                   const std::vector<std::string> &validTypeNames) const {
    return contains(validTypeNames, "_Any") ||
           matchesAllowedType(value, validTypeNames, scopeStack, tree, {},
                              currentFramework);
  }

  // How a value is named in an error. A named constant is reported by its
  // name, which says more than its type when the property expects a group
  // of constants.
  std::string displayType(const ASTNode &portValue) const {
    ASTNode origin = portValue->getCompilerProperty("resolvedFrom");
    if (origin && origin->getNodeType() == AST::Declaration &&
        std::static_pointer_cast<DeclarationNode>(origin)->getEntityType() ==
            "constant") {
      return std::static_pointer_cast<DeclarationNode>(origin)->getName();
    }
    if (portValue->getNodeType() == AST::Entity) {
      auto constDecl = ASTQuery::findDeclarationForNode(portValue, scopeStack,
                                                        tree, currentFramework);
      if (constDecl && constDecl->getEntityType() == "constant") {
        return constDecl->getName();
      }
    }
    std::string actualType =
        getTypeName(portValue, scopeStack, tree, {}, currentFramework);
    return actualType.empty() ? ASTQuery::getNodeName(portValue) : actualType;
  }
};

void ASTValidation::validateTypesForDeclaration(
    std::shared_ptr<DeclarationNode> decl, ScopeStack scopeStack,
    std::vector<LangError> &errors, ASTNode tree, std::string currentFramework,
    std::set<const void *> *processedNodes) {
  const std::string blockType = decl->getEntityType();
  if (blockType == "constrainedInt" || blockType == "constrainedReal") {
    validateConstraintGuards(decl, errors);
  }

  const std::string frameworkName = frameworkOf(decl);
  std::shared_ptr<DeclarationNode> declaration =
      ASTQuery::findTypeDeclaration(decl, scopeStack, tree, frameworkName);
  // The declarations named by properties the schema marks providesScope (a
  // functionTest's target): the declaration's streams use their members
  std::vector<std::shared_ptr<DeclarationNode>> scopeProviders;
  if (!declaration) {
    reportAt(errors, LangError::UnknownType, decl, {blockType});
  } else {
    scopeStack.push_back({decl, ASTQuery::getModuleEntities(decl)});
    // Set by the resolver when a block is written by a module whose output
    // type comes from its output port, so its type can't be resolved.
    auto unresolvedType = decl->getCompilerProperty("unresolvedType");
    if (unresolvedType && unresolvedType->getNodeType() == AST::String) {
      reportAt(errors, LangError::UnresolvedType, decl,
               {decl->getName(), std::static_pointer_cast<ValueNode>(unresolvedType)
                                     ->getStringValue()});
    }
    auto typeProperties =
        ASTQuery::getPortsForTypeEntity(declaration, scopeStack, tree);
    if (decl->getPropertyValue("inherits")) {
      validateInheritance(decl, scopeStack, errors, tree, currentFramework);
    }
    PortCheck check{decl,       declaration, blockType,       scopeStack,
                    tree,       currentFramework, errors};
    // openProperties: on lets a declaration have properties its type does
    // not list; whoever reads the declaration checks those itself
    auto open = declaration->getPropertyValue("openProperties");
    const bool openProperties =
        open && open->getNodeType() == AST::Switch &&
        std::static_pointer_cast<ValueNode>(open)->getSwitchValue();
    for (const auto &port : decl->getProperties()) {
      check.checkNotReadOnly(port, typeProperties);
      if (openProperties &&
          ASTQuery::getValidTypesForPort(declaration, port->getName(),
                                         scopeStack, tree)
              .empty()) {
        continue;
      }
      check.checkPort(port);
    }
    scopeProviders = ASTQuery::getScopeProviders(decl, scopeStack, tree,
                                                 frameworkName, declaration);
  }
  for (const auto &provider : scopeProviders) {
    scopeStack.push_back({provider, ASTQuery::getModuleEntities(provider)});
  }

  // Its ports are found from the declaration
  const std::vector<ASTNode> members = ASTQuery::getModuleEntities(decl);
  scopeStack.push_back({decl, members});

  // For ArrayDeclarations in particular, we need to ignore the array when
  // declaring types. The inner array has no scope set, and trying to find
  // it will fail if the declaration is scoped....
  for (const auto &property : decl->getProperties()) {
    if (property->getName() == "constraints") {
      // Constraints are validated like any other property, but only see the
      // members of the callable: any other name is undeclared there.
      validateConstraintNode(property->getValue(), {{decl, members}},
                             scopeStack, tree, decl->getNamespaceList(),
                             frameworkName, errors);
      continue;
    }
    std::vector<LangError> internalErrors;
    validateTypes(property->getValue(), internalErrors, scopeStack, tree,
                  decl->getNamespaceList(), frameworkName, processedNodes);
    errors.insert(errors.end(), internalErrors.begin(), internalErrors.end());
  }
}

void ASTValidation::validateConstraintGuards(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::vector<LangError> &errors) {
  if (!constrainDecl || constrainDecl->getCompilerProperty("guardsValidated")) {
    return;
  }
  constrainDecl->setCompilerProperty(
      "guardsValidated", std::make_shared<ValueNode>(true, __FILE__, __LINE__));

  const std::string entityType = constrainDecl->getEntityType();
  if (entityType == "constrainedInt") {
    checkPositiveMultipleOf<int64_t>(constrainDecl, entityType, readInt, errors);
    checkBoundsOrder<int64_t>(constrainDecl, entityType, readInt, errors);
  } else if (entityType == "constrainedReal") {
    checkPositiveMultipleOf<double>(constrainDecl, entityType, readNumber,
                                    errors);
    checkBoundsOrder<double>(constrainDecl, entityType, readNumber, errors);
  } else if (entityType == "constrainedList") {
    checkCountOrder(constrainDecl, entityType, "minItems", "maxItems", errors);
    checkCountOrder(constrainDecl, entityType, "minContains", "maxContains",
                    errors);
  }
}

void ASTValidation::validateConstrainedInt(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::shared_ptr<DeclarationNode> declaration, std::string portName,
    ASTNode portValue, std::vector<LangError> &errors) {
  validateConstraintGuards(constrainDecl, errors);
  if (!checkNumericConstraints<IntValues>(constrainDecl, declaration, portName,
                                          portValue, errors)) {
    LOG_ERROR() << declaration->getName() << "." << portName
                << " breaks constraint " << constrainDecl->getName() << ": "
                << (portValue ? portValue->toText() : std::string("?"))
                << std::endl;
  }
}

void ASTValidation::validateConstrainedReal(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::shared_ptr<DeclarationNode> declaration, std::string portName,
    ASTNode portValue, std::vector<LangError> &errors) {
  validateConstraintGuards(constrainDecl, errors);
  checkNumericConstraints<RealValues>(constrainDecl, declaration, portName,
                                      portValue, errors);
}

void ASTValidation::validateConstrainedString(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::shared_ptr<DeclarationNode> declaration, std::string portName,
    ASTNode portValue, std::vector<LangError> &errors) {
  if (portValue->getNodeType() != AST::String) {
    return;
  }
  const auto length = static_cast<int64_t>(
      std::static_pointer_cast<ValueNode>(portValue)->getStringValue().size());
  int64_t limit = 0;
  if (readInt(constrainDecl->getPropertyValue("maxLength"), limit) &&
      length > limit) {
    reportConstraintFail(errors, declaration, portName, constrainDecl,
                         portValue);
  }
  if (readInt(constrainDecl->getPropertyValue("minLength"), limit) &&
      length < limit) {
    reportConstraintFail(errors, declaration, portName, constrainDecl,
                         portValue);
  }
}

// Checks one value against a constrainedList.
struct ASTValidation::ListCheck {
  std::shared_ptr<DeclarationNode> constrainDecl;
  std::shared_ptr<DeclarationNode> declaration;
  const std::string &portName;
  ASTNode portValue;
  const ScopeStack &scopeStack;
  ASTNode tree;
  const std::vector<std::string> &parentNamespace;
  const std::string &currentFramework;
  std::vector<LangError> &errors;

  void fail() const {
    reportConstraintFail(errors, declaration, portName, constrainDecl,
                         portValue);
  }
  // [entity type, allowed list, offending element, value]
  void failAllowed(const ASTNode &allowedNode,
                   const std::string &element) const {
    reportAt(errors, LangError::ConstraintFail, portValue,
             {declaration->getEntityType(), AST::toText(allowedNode), element,
              AST::toText(portValue)});
  }
  bool matches(const ASTNode &item,
               const std::vector<std::string> &validTypes) const {
    return matchesAllowedType(item, validTypes, scopeStack, tree,
                              parentNamespace, currentFramework);
  }
  // Stands for the elements of a generator range, which are integers
  ASTNode integerSample() const {
    return std::make_shared<ValueNode>(
        (int64_t)0, portValue->getFilename().c_str(), portValue->getLine());
  }

  void checkItemCount() const {
    const int size =
        getCollectionSize(portValue, scopeStack, tree, currentFramework);
    auto check = [&](const char *propName, bool isMaximum) {
      int64_t bound = 0;
      if (!readInt(constrainDecl->getPropertyValue(propName), bound)) {
        return;
      }
      if (size < 0) {
        LOG_WARNING()
            << "Warning: Cannot evaluate array/slice size at compile time "
               "for "
            << propName << " constraint validation on property '" << portName
            << "' in " << declaration->getEntityType() << std::endl;
      } else if (isMaximum ? size > static_cast<int>(bound)
                           : size < static_cast<int>(bound)) {
        fail();
      }
    };
    check("maxItems", true);
    check("minItems", false);
  }

  void checkUniqueItems() const {
    auto uniqueNode = constrainDecl->getPropertyValue("uniqueItems");
    if (portValue->getNodeType() != AST::List || !uniqueNode ||
        uniqueNode->getNodeType() != AST::Switch ||
        !std::static_pointer_cast<ValueNode>(uniqueNode)->getSwitchValue()) {
      return;
    }
    std::unordered_set<std::string> seen;
    for (const auto &node : portValue->getChildren()) {
      if (!seen.insert(AST::toText(node, 0, 0, false)).second) {
        fail();
        return;
      }
    }
  }

  // The property `propName` of a list item, as text that is equal for equal
  // values.
  std::string itemKey(const ASTNode &itemNode,
                      const std::string &propName) const {
    std::shared_ptr<DeclarationNode> itemDecl;
    if (itemNode->getNodeType() == AST::Declaration ||
        itemNode->getNodeType() == AST::ArrayDeclaration) {
      itemDecl = std::static_pointer_cast<DeclarationNode>(itemNode);
    } else if (itemNode->getNodeType() == AST::Entity ||
               itemNode->getNodeType() == AST::Array) {
      itemDecl = findReferencedDecl(itemNode, scopeStack, tree,
                                    parentNamespace, currentFramework);
    }
    ASTNode propVal;
    if (itemDecl) {
      propVal = itemDecl->getPropertyValue(propName);
      if (!propVal) {
        if (propName == "name" && !itemDecl->getName().empty()) {
          return itemDecl->getName();
        }
        auto propDecl = ASTQuery::findPropertyDeclaration(itemDecl, propName,
                                                          scopeStack, tree);
        if (propDecl) {
          propVal = propDecl->getPropertyValue("default");
        }
      }
    }
    if (!propVal) {
      return "<undefined>";
    }
    if (propVal->getNodeType() == AST::Expression) {
      if (auto resolved = ASTFunctions::resolveConstant(
              propVal, scopeStack, tree, currentFramework)) {
        propVal = resolved;
      }
    }
    switch (propVal->getNodeType()) {
    case AST::String:
      return std::static_pointer_cast<ValueNode>(propVal)->getStringValue();
    case AST::Int:
    case AST::Real:
    case AST::Switch:
      return literalAllowedName(propVal);
    default:
      return AST::toText(propVal, 0, 0, false);
    }
  }

  void checkUniqueBy() const {
    auto uniqueByNode = constrainDecl->getPropertyValue("uniqueBy");
    if (portValue->getNodeType() != AST::List || !uniqueByNode) {
      return;
    }
    std::string propName;
    if (uniqueByNode->getNodeType() == AST::String) {
      propName =
          std::static_pointer_cast<ValueNode>(uniqueByNode)->getStringValue();
    } else if (uniqueByNode->getNodeType() == AST::Entity) {
      propName = std::static_pointer_cast<EntityNode>(uniqueByNode)->getName();
    }
    if (propName.empty()) {
      return;
    }
    std::unordered_set<std::string> seen;
    for (const auto &itemNode : portValue->getChildren()) {
      if (!seen.insert(itemKey(itemNode, propName)).second) {
        fail();
        return;
      }
    }
  }

  void checkContains() const {
    auto containsNode = constrainDecl->getPropertyValue("contains");
    if (!containsNode || containsNode->getNodeType() == AST::None) {
      return;
    }
    std::vector<ASTNode> containsTypes =
        containsNode->getNodeType() == AST::List
            ? containsNode->getChildren()
            : std::vector<ASTNode>{containsNode};
    auto validContainsTypes = getValidTypeNames(
        containsTypes, scopeStack, tree, parentNamespace, currentFramework);

    int matchCount = 0;
    if (portValue->getNodeType() == AST::List) {
      for (const auto &item : portValue->getChildren()) {
        matchCount += matches(item, validContainsTypes) ? 1 : 0;
      }
    } else if (portValue->getNodeType() == AST::GeneratorRange) {
      if (matches(integerSample(), validContainsTypes)) {
        matchCount =
            getCollectionSize(portValue, scopeStack, tree, currentFramework);
      }
    }

    int64_t minContains = 1;
    readInt(constrainDecl->getPropertyValue("minContains"), minContains);
    if (matchCount < static_cast<int>(minContains)) {
      fail();
    }
    int64_t maxContains = 0;
    if (readInt(constrainDecl->getPropertyValue("maxContains"), maxContains) &&
        matchCount > static_cast<int>(maxContains)) {
      fail();
    }
  }

  void checkAllowed() const {
    auto allowedNode = constrainDecl->getPropertyValue("allowed");
    if (!allowedNode) {
      return;
    }
    if (allowedNode->getNodeType() != AST::List) {
      if (allowedNode->getNodeType() != AST::None) {
        LOG_ERROR()
            << "ERROR expecting list or none for allowed in constrainedList"
            << std::endl;
      }
      return;
    }
    if (allowedNode->getChildren().empty()) {
      return;
    }
    auto validTypes =
        getValidTypeNames(allowedNode->getChildren(), scopeStack, tree,
                          parentNamespace, currentFramework);
    if (contains(validTypes, "_Any")) {
      return;
    }
    if (portValue->getNodeType() == AST::List) {
      for (const auto &node : portValue->getChildren()) {
        if (!matches(node, validTypes)) {
          failAllowed(allowedNode, AST::toText(node));
        }
      }
    } else if (portValue->getNodeType() == AST::GeneratorRange) {
      if (!matches(integerSample(), validTypes)) {
        failAllowed(allowedNode, "_IntLiteral");
      }
    } else {
      // An array slice or bundle: its declared type must be allowed. An
      // undeclared one is not.
      auto foundDecl = findReferencedDecl(portValue, scopeStack, tree,
                                          parentNamespace, currentFramework);
      bool matched =
          contains(validTypes, "_Any") ||
          (foundDecl &&
           typeOrAncestorIn(resolveTypeDecl(foundDecl, scopeStack, tree,
                                            parentNamespace, currentFramework),
                            validTypes, scopeStack, tree));
      if (!matched) {
        failAllowed(allowedNode, AST::toText(portValue));
      }
    }
  }
};

void ASTValidation::validateConstrainedList(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::shared_ptr<DeclarationNode> declaration, std::string portName,
    ASTNode portValue, std::vector<LangError> &errors, ScopeStack scopeStack,
    ASTNode tree, std::vector<std::string> parentNamespace,
    std::string currentFramework) {
  validateConstraintGuards(constrainDecl, errors);
  ListCheck check{constrainDecl, declaration, portName,
                  portValue,     scopeStack,  tree,
                  parentNamespace, currentFramework, errors};
  check.checkItemCount();
  check.checkUniqueItems();
  check.checkUniqueBy();
  check.checkContains();
  check.checkAllowed();
}

void ASTValidation::validateConstrainedEntity(
    std::shared_ptr<DeclarationNode> constrainDecl,
    std::shared_ptr<DeclarationNode> declaration, std::string portName,
    ASTNode portValue, std::vector<LangError> &errors, ScopeStack scopeStack,
    ASTNode tree, std::vector<std::string> parentNamespace,
    std::string currentFramework) {
  if (!constrainDecl || !portValue) {
    return;
  }
  auto allowedNode = constrainDecl->getPropertyValue("allowed");
  if (!allowedNode) {
    return;
  }
  std::vector<ASTNode> allowedTypes;
  if (allowedNode->getNodeType() == AST::List) {
    allowedTypes = allowedNode->getChildren();
  } else {
    allowedTypes.push_back(allowedNode);
  }
  for (const auto &typeNode : allowedTypes) {
    if (typeNode->getNodeType() == AST::Declaration) {
      auto subDecl = std::static_pointer_cast<DeclarationNode>(typeNode);
      if (subDecl->getEntityType() == "constrainedInt" &&
          portValue->getNodeType() == AST::Int) {
        validateConstrainedInt(subDecl, declaration, portName, portValue,
                               errors);
      } else if (subDecl->getEntityType() == "constrainedReal" &&
                 (portValue->getNodeType() == AST::Real ||
                  portValue->getNodeType() == AST::Int)) {
        validateConstrainedReal(subDecl, declaration, portName, portValue,
                                errors);
      } else if (subDecl->getEntityType() == "constrainedString" &&
                 portValue->getNodeType() == AST::String) {
        validateConstrainedString(subDecl, declaration, portName, portValue,
                                  errors);
      }
    }
  }
}

std::string ASTValidation::getTypeName(ASTNode child, ScopeStack scopeStack,
                                       ASTNode tree,
                                       std::vector<std::string> parentNamespace,
                                       std::string currentFramework) {
  if (!child) {
    return std::string();
  }
  if (auto resolvedFrom = child->getCompilerProperty("resolvedFrom")) {
    auto resolvedTypeName = getTypeName(resolvedFrom, scopeStack, tree,
                                        parentNamespace, currentFramework);
    if (!resolvedTypeName.empty()) {
      return resolvedTypeName;
    }
  }
  std::shared_ptr<DeclarationNode> decl;
  switch (child->getNodeType()) {
  case AST::Declaration:
  case AST::ArrayDeclaration:
    decl = std::static_pointer_cast<DeclarationNode>(child);
    break;
  case AST::Entity:
  case AST::Array:
    decl = findReferencedDecl(child, scopeStack, tree, parentNamespace,
                              currentFramework);
    break;
  case AST::String:
  case AST::Int:
  case AST::Real:
  case AST::Switch:
    return literalTypeName(child);
  case AST::MemberAccess:
    return "_MemberAccess";
  case AST::None:
    return "_NoneLiteral";
  case AST::List:
    return "_List";
  case AST::GeneratorRange:
    return "_GeneratorRange";
  case AST::Stream:
    return "_StreamType";
  case AST::Expression: {
    auto resolved = ASTFunctions::resolveConstant(child, scopeStack, tree,
                                                  currentFramework);
    return resolved ? literalTypeName(resolved) : std::string();
  }
  default:
    return std::string();
  }
  if (decl) {
    if (auto typeDecl = resolveTypeDecl(decl, scopeStack, tree, parentNamespace,
                                        currentFramework)) {
      return typeDecl->getName();
    }
  }
  return std::string();
}

std::vector<std::string> ASTValidation::getValidTypeNames(
    std::vector<ASTNode> portTypesList, ScopeStack scopeStack, ASTNode tree,
    std::vector<std::string> parentNamespace, std::string currentFramework) {
  std::vector<std::string> validTypeNames;
  // A type class allows any of its members
  auto addTypeClassMembers = [&](const std::shared_ptr<DeclarationNode> &typeClass) {
    if (auto typesNode = typeClass->getPropertyValue("types")) {
      for (const auto &member : typesNode->getChildren()) {
        validTypeNames.push_back(ASTQuery::getNodeName(member));
      }
    }
  };
  for (const ASTNode &validType : portTypesList) {
    switch (validType->getNodeType()) {
    case AST::String: {
      std::string typeCode =
          std::static_pointer_cast<ValueNode>(validType)->getStringValue();
      if ((!typeCode.empty() && typeCode[0] == '_') ||
          DataTypes::isDataTypeName(typeCode) || typeCode == "none" ||
          ASTQuery::findTypeDeclarationByName(typeCode, scopeStack, tree,
                                              parentNamespace,
                                              currentFramework)) {
        validTypeNames.push_back(typeCode);
      } else if (auto typeClass = ASTQuery::findTypeClass(typeCode, tree,
                                                          currentFramework)) {
        addTypeClassMembers(typeClass);
      } else {
        validTypeNames.push_back("\"" + typeCode + "\"");
      }
      break;
    }
    case AST::Int:
    case AST::Real:
    case AST::Switch:
      validTypeNames.push_back(literalAllowedName(validType));
      break;
    case AST::None:
      validTypeNames.push_back("none");
      break;
    case AST::Expression: {
      auto resolved = ASTFunctions::resolveConstant(validType, scopeStack, tree,
                                                    currentFramework);
      std::string name = resolved ? literalAllowedName(resolved) : "";
      if (!name.empty()) {
        validTypeNames.push_back(name);
      }
      break;
    }
    case AST::Entity: {
      static const std::set<std::string> wildcards = {
          "_Any", "_List", "_ExplicitList", "_GeneratorRange", "_Entity",
          "none"};
      auto blockNode = std::static_pointer_cast<EntityNode>(validType);
      if (wildcards.count(blockNode->getName())) {
        validTypeNames.push_back(blockNode->getName());
      } else if (auto typeClass = ASTQuery::findTypeClass(
                     blockNode->getName(), tree, currentFramework)) {
        addTypeClassMembers(typeClass);
      } else {
        std::vector<std::string> namespaces = blockNode->getNamespaceList();
        namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                          parentNamespace.end());
        auto declaration = ASTQuery::findDeclarationByName(
            blockNode->getName(), scopeStack, tree, namespaces,
            currentFramework);
        validTypeNames.push_back(declaration ? declaration->getName()
                                             : blockNode->getName());
      }
      break;
    }
    case AST::Declaration: {
      auto constrainDecl = std::static_pointer_cast<DeclarationNode>(validType);
      const std::string constraintType = constrainDecl->getEntityType();
      if (constraintType == "constrainedInt") {
        validTypeNames.push_back("_IntLiteral");
      } else if (constraintType == "constrainedReal") {
        validTypeNames.push_back("_IntLiteral");
        validTypeNames.push_back("_RealLiteral");
      } else if (constraintType == "constrainedString") {
        validTypeNames.push_back("_StringLiteral");
      } else if (constraintType == "constrainedList") {
        validTypeNames.push_back("_List");
      } else if (constraintType == "constrainedEntity") {
        if (auto allowedNode = constrainDecl->getPropertyValue("allowed")) {
          std::vector<ASTNode> allowedList =
              allowedNode->getNodeType() == AST::List
                  ? allowedNode->getChildren()
                  : std::vector<ASTNode>{allowedNode};
          auto subTypes = getValidTypeNames(allowedList, scopeStack, tree,
                                            parentNamespace, currentFramework);
          validTypeNames.insert(validTypeNames.end(), subTypes.begin(),
                                subTypes.end());
        }
      }
      break;
    }
    default:
      break;
    }
  }
  return validTypeNames;
}

bool ASTValidation::isCollectionNode(
    ASTNode node, const ScopeStack &scopeStack, ASTNode tree,
    const std::vector<std::string> &parentNamespace,
    const std::string &currentFramework) {
  if (!node) {
    return false;
  }
  if (node->getNodeType() == AST::List) {
    return true;
  }
  if (node->getNodeType() == AST::GeneratorRange) {
    return true;
  }
  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    if (arrayNode->index()) {
      for (const auto &idx : arrayNode->index()->getChildren()) {
        if (idx->getNodeType() == AST::Range ||
            idx->getNodeType() == AST::GeneratorRange) {
          return true; // Array slice, e.g. Sig[0:8] or Sig[0..8]
        }
      }
    }
    return false; // Single element access, e.g. Sig[1] -> scalar
  }
  if (node->getNodeType() == AST::Entity) {
    auto entityNode = std::static_pointer_cast<EntityNode>(node);
    std::vector<std::string> namespaces = entityNode->getNamespaceList();
    namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                      parentNamespace.end());
    auto decl = findScopedDeclaration(
        entityNode->getName(), !entityNode->getNamespaceList().empty(),
        scopeStack, tree, namespaces, currentFramework);
    if (decl && (decl->getNodeType() == AST::ArrayDeclaration ||
                 ASTQuery::isGenerator(decl))) {
      return true; // Full array bundle reference, e.g. Sig -> collection
    }
    return false;
  }
  if (node->getNodeType() == AST::ArrayDeclaration) {
    return true;
  }
  return false;
}

bool ASTValidation::portExpectsListType(
    const std::vector<ASTNode> &portTypesList) {
  for (const auto &validType : portTypesList) {
    if (validType->getNodeType() == AST::Declaration) {
      auto constrainDecl = std::static_pointer_cast<DeclarationNode>(validType);
      if (constrainDecl->getEntityType() == "constrainedList") {
        return true;
      }
    } else if (validType->getNodeType() == AST::Entity) {
      auto entityNode = std::static_pointer_cast<EntityNode>(validType);
      if (entityNode->getName() == "_List" ||
          entityNode->getName() == "_ExplicitList" ||
          entityNode->getName() == "_GeneratorRange") {
        return true;
      }
    }
  }
  return false;
}

int ASTValidation::getCollectionSize(ASTNode node, const ScopeStack &scopeStack,
                                     ASTNode tree,
                                     const std::string &currentFramework) {
  if (!node) {
    return -1;
  }
  if (node->getNodeType() == AST::List) {
    return static_cast<int>(node->getChildren().size());
  }
  if (node->getNodeType() == AST::GeneratorRange) {
    auto genRange = std::static_pointer_cast<GeneratorRangeNode>(node);
    if (genRange->startIndex() && genRange->endIndex() &&
        genRange->startIndex()->getNodeType() == AST::Int &&
        genRange->endIndex()->getNodeType() == AST::Int) {
      int64_t start =
          std::static_pointer_cast<ValueNode>(genRange->startIndex())
              ->getIntValue();
      int64_t end = std::static_pointer_cast<ValueNode>(genRange->endIndex())
                        ->getIntValue();
      int64_t step = 1;
      if (genRange->stepIndex() &&
          genRange->stepIndex()->getNodeType() == AST::Int) {
        step = std::static_pointer_cast<ValueNode>(genRange->stepIndex())
                   ->getIntValue();
      }
      return static_cast<int>(ASTQuery::generatorRangeSize(start, end, step));
    }
    return -1; // dynamic or unknown
  }
  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    if (arrayNode->index()) {
      auto indices = arrayNode->index()->getChildren();
      if (!indices.empty()) {
        if (indices[0]->getNodeType() == AST::Range) {
          auto range = std::static_pointer_cast<RangeNode>(indices[0]);
          if (range->startIndex()->getNodeType() == AST::Int &&
              range->endIndex()->getNodeType() == AST::Int) {
            int start = std::static_pointer_cast<ValueNode>(range->startIndex())
                            ->getIntValue();
            int end = std::static_pointer_cast<ValueNode>(range->endIndex())
                          ->getIntValue();
            if (end >= start) {
              return (end - start) + 1; // inclusive range e.g. 0:8 -> 9 items
            }
          }
        } else if (indices[0]->getNodeType() == AST::GeneratorRange) {
          auto genRange =
              std::static_pointer_cast<GeneratorRangeNode>(indices[0]);
          if (genRange->startIndex()->getNodeType() == AST::Int &&
              genRange->endIndex()->getNodeType() == AST::Int) {
            int64_t start =
                std::static_pointer_cast<ValueNode>(genRange->startIndex())
                    ->getIntValue();
            int64_t end =
                std::static_pointer_cast<ValueNode>(genRange->endIndex())
                    ->getIntValue();
            int64_t stepVal = 1;
            if (genRange->stepIndex() &&
                genRange->stepIndex()->getNodeType() == AST::Int) {
              stepVal =
                  std::static_pointer_cast<ValueNode>(genRange->stepIndex())
                      ->getIntValue();
            }
            return static_cast<int>(
                ASTQuery::generatorRangeSize(start, end, stepVal));
          }
        }
      }
    }
    return -1; // dynamic or unknown
  }
  if (node->getNodeType() == AST::Entity) {
    auto entityNode = std::static_pointer_cast<EntityNode>(node);
    auto decl = findScopedDeclaration(
        entityNode->getName(), !entityNode->getNamespaceList().empty(),
        scopeStack, tree, entityNode->getNamespaceList(), currentFramework);
    if (decl && (decl->getNodeType() == AST::ArrayDeclaration ||
                 ASTQuery::isGenerator(decl))) {
      std::vector<LangError> errors;
      return ASTQuery::getEntityDeclaredSize(decl, scopeStack, tree, &errors);
    }
    return -1; // dynamic or unknown
  }
  return -1;
}

bool ASTValidation::matchesAllowedType(
    ASTNode element, const std::vector<std::string> &validTypes,
    ScopeStack scopeStack, ASTNode tree,
    std::vector<std::string> parentNamespace, std::string currentFramework) {
  if (!element) {
    return false;
  }
  auto matches = [&](const ASTNode &node) {
    return matchesAllowedType(node, validTypes, scopeStack, tree,
                              parentNamespace, currentFramework);
  };

  // A value folded from a named constant also matches as that constant
  if (auto resolvedFrom = element->getCompilerProperty("resolvedFrom")) {
    if (matches(resolvedFrom)) {
      return true;
    }
    // A resourceConfiguration the system turned into that constant (a
    // resource's configuration list) also matches as the configuration
    if (auto original = resolvedFrom->getCompilerProperty("resourceConfiguration");
        original && matches(original)) {
      return true;
    }
  }
  // The same for a name of such a constant that was not folded (a switch)
  if (element->getNodeType() == AST::Entity) {
    if (auto decl = findReferencedDecl(element, scopeStack, tree,
                                       parentNamespace, currentFramework)) {
      if (auto original = decl->getCompilerProperty("resourceConfiguration");
          original && matches(original)) {
        return true;
      }
    }
  }

  // 1. Wildcards: _Any matches any single value; _Entity any declared entity
  // that holds a value (single or bundle)
  if (contains(validTypes, "_Any") &&
      !isCollectionNode(element, scopeStack, tree, parentNamespace,
                        currentFramework)) {
    return true;
  }
  if (contains(validTypes, "_Entity")) {
    std::shared_ptr<DeclarationNode> decl;
    if (element->getNodeType() == AST::Entity) {
      decl = findReferencedDecl(element, scopeStack, tree, parentNamespace,
                                currentFramework);
    } else if (element->getNodeType() == AST::Declaration ||
               element->getNodeType() == AST::ArrayDeclaration) {
      decl = std::static_pointer_cast<DeclarationNode>(element);
    }
    if (decl &&
        (decl->getNodeType() == AST::Declaration ||
         decl->getNodeType() == AST::ArrayDeclaration) &&
        holdsValue(decl->getEntityType())) {
      return true;
    }
  }

  // 2. Literals, also as the value of a constant expression
  ASTNode evalElement = element;
  if (evalElement->getNodeType() == AST::Expression) {
    auto resolved = ASTFunctions::resolveConstant(evalElement, scopeStack, tree,
                                                  currentFramework);
    if (resolved) {
      evalElement = resolved;
    } else {
      // Not constant: every operand must match
      auto expr = std::static_pointer_cast<ExpressionNode>(evalElement);
      if (expr->isUnary()) {
        return matches(expr->getValue());
      }
      return matches(expr->getLeft()) && matches(expr->getRight());
    }
  }
  auto value = [&]() { return std::static_pointer_cast<ValueNode>(evalElement); };
  switch (evalElement->getNodeType()) {
  case AST::String:
    return contains(validTypes, "_StringLiteral") ||
           contains(validTypes, "\"" + value()->getStringValue() + "\"") ||
           contains(validTypes, value()->getStringValue());
  case AST::Int:
    return contains(validTypes, "_IntLiteral") ||
           contains(validTypes, std::to_string(value()->getIntValue())) ||
           matchesNumberName(static_cast<double>(value()->getIntValue()),
                             validTypes);
  case AST::Real:
    return contains(validTypes, "_RealLiteral") ||
           matchesNumberName(value()->toReal(), validTypes);
  case AST::Switch:
    return contains(validTypes, "_SwitchLiteral") ||
           contains(validTypes, value()->getSwitchValue() ? "on" : "off");
  case AST::None:
    return contains(validTypes, "_NoneLiteral") || contains(validTypes, "none");
  default:
    break;
  }

  switch (element->getNodeType()) {
  case AST::Stream:
    return contains(validTypes, "_StreamType");
  case AST::List:
    return contains(validTypes, "_List") ||
           contains(validTypes, "_ExplicitList") ||
           contains(validTypes, "_ListLiteral");
  case AST::GeneratorRange:
    return contains(validTypes, "_List") ||
           contains(validTypes, "_GeneratorRange");
  case AST::MemberAccess: {
    if (contains(validTypes, "_MemberAccess")) {
      return true;
    }
    auto member = resolveMemberAccess(element, scopeStack, tree,
                                      parentNamespace, currentFramework);
    if (member.value) {
      return matches(member.value);
    }
    if (member.found) {
      return memberTypesMatch(member.types, validTypes, scopeStack, tree,
                              parentNamespace, currentFramework) ||
             contains(member.types, "_Any") ||
             (contains(validTypes, "_PortProperty") &&
              isPortMember(element, scopeStack, tree, parentNamespace,
                           currentFramework));
    }
    if (member.entityFound) {
      return false; // the entity has no such property
    }
    // The entity isn't declared here (an undeclared name is reported where
    // it's checked as a name), so the type of the member is unknown: it
    // matches the kinds of values members hold
    static const char *memberAccessMatches[] = {
        "_IntLiteral",    "_RealLiteral", "_PortProperty", "_DomainDefinition",
        "_StringLiteral", "_Any"};
    for (const char *name : memberAccessMatches) {
      if (contains(validTypes, name)) {
        return true;
      }
    }
    // A typeClass in allowedTypes expands to its data types
    for (const auto &validType : validTypes) {
      if (DataTypes::isDataTypeName(validType) &&
          DataTypes::resolve(validType, tree).valid()) {
        return true;
      }
    }
    return false;
  }
  case AST::Declaration:
  case AST::ArrayDeclaration: {
    // 3. An inline declaration: its type, or a type it inherits from
    auto decl = std::static_pointer_cast<DeclarationNode>(element);
    // A constant named in allowedTypes, directly or through a typeClass of
    // constants, matches itself. A value folded from it carries the
    // constant as resolvedFrom and arrives here.
    if (decl->getEntityType() == "constant" &&
        contains(validTypes, decl->getName())) {
      return true;
    }
    return typeOrAncestorIn(resolveTypeDecl(decl, scopeStack, tree,
                                            parentNamespace, currentFramework),
                            validTypes, scopeStack, tree);
  }
  case AST::Entity:
  case AST::Array: {
    // 4. A name: the declaration itself, its type, or an inherited type. An
    // undeclared name matches when it is itself an allowed type name.
    auto decl = findReferencedDecl(element, scopeStack, tree, parentNamespace,
                                   currentFramework);
    if (!decl) {
      return contains(validTypes, ASTQuery::getNodeName(element));
    }
    return contains(validTypes, decl->getName()) ||
           typeOrAncestorIn(resolveTypeDecl(decl, scopeStack, tree,
                                            parentNamespace, currentFramework),
                            validTypes, scopeStack, tree);
  }
  default:
    return false;
  }
}

namespace {

// The typeProperty a type declares, or inherits, for a property name
ASTNode findTypeProperty(const std::shared_ptr<DeclarationNode> &typeDecl,
                         const std::string &propertyName,
                         const ScopeStack &scopeStack, const ASTNode &tree) {
  for (const ASTNode &node :
       ASTQuery::getPortsForTypeEntity(typeDecl, scopeStack, tree)) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto name =
        std::static_pointer_cast<DeclarationNode>(node)->getPropertyValue(
            "name");
    if (name && name->getNodeType() == AST::String &&
        std::static_pointer_cast<ValueNode>(name)->getStringValue() ==
            propertyName) {
      return node;
    }
  }
  return nullptr;
}

} // namespace

ASTValidation::MemberAccessTypes ASTValidation::resolveMemberAccess(
    ASTNode member, const ScopeStack &scopeStack, ASTNode tree,
    const std::vector<std::string> &parentNamespace,
    const std::string &currentFramework) {
  MemberAccessTypes result;
  // A property set to another member access is followed, a few times at most
  for (int depth = 0; depth < 8 && member &&
                      member->getNodeType() == AST::MemberAccess;
       depth++) {
    auto access = std::static_pointer_cast<MemberAccessNode>(member);
    std::vector<std::string> namespaces = access->getNamespaceList();
    namespaces.insert(namespaces.begin(), parentNamespace.begin(),
                      parentNamespace.end());
    // Through an alias, the members are the aliased entity's
    auto decl = followAliases(
        findScopedDeclaration(access->getEntity(),
                              !access->getNamespaceList().empty(), scopeStack,
                              tree, namespaces, currentFramework),
        scopeStack, tree, currentFramework);
    if (!decl) {
      return MemberAccessTypes();
    }
    const std::string &propertyName = access->getPropertyName();
    // A value the declaration gives, not a default the compiler filled in
    ASTNode value;
    for (const auto &property : decl->getProperties()) {
      if (property->getName() == propertyName &&
          !property->getCompilerProperty("defaultFilled") &&
          property->getValue() &&
          property->getValue()->getNodeType() != AST::None) {
        value = property->getValue();
      }
    }
    if (value && value->getNodeType() == AST::MemberAccess) {
      member = value;
      continue;
    }
    auto typeDecl = resolveTypeDecl(decl, scopeStack, tree, parentNamespace,
                                    currentFramework);
    auto allowed = typeDecl ? ASTQuery::getValidTypesForPort(
                                  typeDecl, propertyName, scopeStack, tree)
                            : std::vector<ASTNode>();
    result.entityFound = true;
    result.entity = decl;
    if (typeDecl) {
      result.property =
          findTypeProperty(typeDecl, propertyName, scopeStack, tree);
    }
    if (allowed.empty() && !value) {
      return result;
    }
    result.found = true;
    result.value = value;
    result.types = getValidTypeNames(allowed, scopeStack, tree,
                                     parentNamespace, currentFramework);
    return result;
  }
  return MemberAccessTypes();
}

bool ASTValidation::memberTypesMatch(
    const std::vector<std::string> &memberTypes,
    const std::vector<std::string> &validTypes, const ScopeStack &scopeStack,
    ASTNode tree, const std::vector<std::string> &parentNamespace,
    const std::string &currentFramework) {
  for (const auto &memberType : memberTypes) {
    if (memberType == "_NoneLiteral" || memberType == "none") {
      continue;
    }
    if (contains(validTypes, memberType)) {
      return true;
    }
    auto typeDecl = ASTQuery::findTypeDeclarationByName(
        memberType, scopeStack, tree, parentNamespace, currentFramework);
    if (typeOrAncestorIn(typeDecl, validTypes, scopeStack, tree)) {
      return true;
    }
  }
  return false;
}

// Pure-AST structural & semantic checks -------------------------------------

namespace {

std::string validationLocationOf(const ASTNode &node) {
  if (!node) {
    return "<unknown>:0";
  }
  std::string file = node->getFilename();
  auto slash = file.find_last_of("/\\");
  if (slash != std::string::npos) {
    file = file.substr(slash + 1);
  }
  return file + ":" + std::to_string(node->getLine());
}

void collectConstantWritesImpl(const ASTNode &node, const ASTNode &tree,
                               std::set<std::string> &hidden,
                               std::map<std::string, std::string> &written,
                               std::vector<LangError> &errors) {
  if (!node) {
    return;
  }

  auto writeTarget = [&](const ASTNode &target) {
    if (!target) {
      return;
    }
    std::vector<ASTNode> targets;
    if (target->getNodeType() == AST::List) {
      targets = target->getChildren();
    } else {
      targets.push_back(target);
    }
    for (const auto &member : targets) {
      if (!member) {
        continue;
      }
      if (member->getNodeType() == AST::Function) {
        collectConstantWritesImpl(member, tree, hidden, written, errors);
        continue;
      }
      if (member->getNodeType() != AST::Entity &&
          member->getNodeType() != AST::Array) {
        continue;
      }
      const std::string name = ASTQuery::getNodeName(member);
      if (!member->isRootQualified() && hidden.count(name) > 0) {
        continue;
      }
      auto decl = ASTQuery::findDeclarationForNode(member, {}, tree);
      if (!decl || decl->getEntityType() != "constant") {
        continue;
      }

      // Per-index tracking for constant array element writes when the index
      // is a constant integer literal; whole-array writes or dynamic indices
      // track the constant name itself.
      std::string writeKey = ASTQuery::getQualifiedName(member);
      if (writeKey.empty()) {
        writeKey = name;
      }
      if (member->getNodeType() == AST::Array) {
        auto arr = std::static_pointer_cast<ArrayNode>(member);
        if (arr->index() && arr->index()->getChildren().size() == 1) {
          std::vector<LangError> idxErrs;
          int64_t idxVal = ASTFunctions::evaluateConstInteger(
              arr->index()->getChildren()[0], {}, tree, &idxErrs);
          if (idxErrs.empty()) {
            writeKey += "[" + std::to_string(idxVal) + "]";
          }
        }
      }

      const std::string place = validationLocationOf(member);
      auto previous = written.find(writeKey);
      if (previous == written.end()) {
        // Also check if whole-array constant was already initialized
        auto wholePrev = (writeKey != name) ? written.find(name) : written.end();
        if (wholePrev != written.end()) {
          previous = wholePrev;
        } else {
          auto value = decl->getPropertyValue("value");
          if (value && value->getNodeType() != AST::None) {
            previous = written
                           .insert({writeKey,
                                    "its value at " + validationLocationOf(decl)})
                           .first;
          } else {
            written[writeKey] = "the stream at " + place;
            continue;
          }
        }
      }
      if (previous->second != "the stream at " + place) {
        LangError error;
        error.type = LangError::ConstantWrittenTwice;
        member->copyLocationTo(error);
        error.errorTokens.push_back(name);
        error.errorTokens.push_back(previous->second);
        errors.push_back(error);
      }
    }
  };

  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    std::set<std::string> inner = hidden;
    if (auto entities = decl->getPropertyValue("entities")) {
      for (const auto &ent : entities->getChildren()) {
        if (ent && (ent->getNodeType() == AST::Declaration ||
                    ent->getNodeType() == AST::ArrayDeclaration)) {
          inner.insert(
              std::static_pointer_cast<DeclarationNode>(ent)->getName());
        }
      }
    }
    for (const auto &property : decl->getProperties()) {
      collectConstantWritesImpl(property->getValue(), tree, inner, written,
                                errors);
    }
    return;
  }

  if (node->getNodeType() == AST::Stream) {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    collectConstantWritesImpl(stream->getLeft(), tree, hidden, written, errors);
    ASTNode right = stream->getRight();
    while (right) {
      ASTNode member = right;
      if (right->getNodeType() == AST::Stream) {
        auto rightStream = std::static_pointer_cast<StreamNode>(right);
        member = rightStream->getLeft();
        right = rightStream->getRight();
      } else {
        right = nullptr;
      }
      if (member && member->getNodeType() == AST::Function) {
        collectConstantWritesImpl(member, tree, hidden, written, errors);
      } else {
        writeTarget(member);
      }
    }
    return;
  }

  if (node->getNodeType() == AST::Function) {
    for (const auto &property :
         std::static_pointer_cast<FunctionNode>(node)->getProperties()) {
      collectConstantWritesImpl(property->getValue(), tree, hidden, written,
                                errors);
    }
    return;
  }

  for (const auto &child : node->getChildren()) {
    collectConstantWritesImpl(child, tree, hidden, written, errors);
  }
}

bool sameSymbolSignature(const ASTNode &a, const ASTNode &b) {
  if (frameworkOf(a) != frameworkOf(b)) {
    return false;
  }
  auto canonicalNamespace = [](const ASTNode &n) {
    std::vector<std::string> ns;
    if (auto nsProp = n->getCompilerProperty("namespaceTree")) {
      for (const auto &seg : nsProp->getChildren()) {
        if (seg && seg->getNodeType() == AST::String) {
          ns.push_back(
              std::static_pointer_cast<ValueNode>(seg)->getStringValue());
        }
      }
    } else {
      ns = n->getNamespaceList();
    }
    return ns;
  };
  if (canonicalNamespace(a) != canonicalNamespace(b)) {
    return false;
  }
  auto aAt = a->getCompilerProperty("_at");
  auto bAt = b->getCompilerProperty("_at");
  if (!aAt && !bAt) {
    return true;
  }
  if (!aAt || !bAt) {
    return false;
  }
  if (aAt->getNodeType() == AST::Int && bAt->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(aAt)->getIntValue() ==
           std::static_pointer_cast<ValueNode>(bAt)->getIntValue();
  }
  if (aAt->getNodeType() == AST::String && bAt->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(aAt)->getStringValue() ==
           std::static_pointer_cast<ValueNode>(bAt)->getStringValue();
  }
  return false;
}

void checkDeclarationsUnique(const std::vector<ASTNode> &nodes,
                             std::vector<LangError> &errors) {
  std::unordered_map<std::string, std::vector<ASTNode>> declsByName;
  for (const auto &node : nodes) {
    if (node && (node->getNodeType() == AST::Declaration ||
                 node->getNodeType() == AST::ArrayDeclaration)) {
      std::string name =
          std::static_pointer_cast<DeclarationNode>(node)->getName();
      if (!name.empty()) {
        declsByName[name].push_back(node);
      }
    }
  }
  for (const auto &[name, candidates] : declsByName) {
    if (candidates.size() <= 1) {
      continue;
    }
    for (size_t i = 0; i < candidates.size(); ++i) {
      for (size_t j = i + 1; j < candidates.size(); ++j) {
        if (sameSymbolSignature(candidates[i], candidates[j])) {
          LangError error;
          error.type = LangError::DuplicateSymbol;
          candidates[j]->copyLocationTo(error);
          error.errorTokens = {name, candidates[i]->getFilename(),
                               std::to_string(candidates[i]->getLine())};
          errors.push_back(error);
        }
      }
    }
  }
}

} // namespace

std::vector<LangError>
ASTValidation::findReactionMainInputs(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }
  std::function<void(const ASTNode &)> visit = [&](const ASTNode &node) {
    if (!node) {
      return;
    }
    if (node->getNodeType() == AST::Declaration ||
        node->getNodeType() == AST::ArrayDeclaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "reaction" ||
          decl->getEntityType() == "action") {
        if (auto mainIn = ASTQuery::getModuleMainInputPort(decl)) {
          LangError error;
          error.type = LangError::ReactionMainInput;
          decl->copyLocationTo(error);
          error.errorTokens = {decl->getEntityType() == "reaction" ? "Reaction"
                                                                   : "Action",
                               decl->getName(), mainIn->getName()};
          errors.push_back(error);
        }
      }
      if (auto entities = decl->getPropertyValue("entities")) {
        for (const auto &ent : entities->getChildren()) {
          visit(ent);
        }
      }
      return;
    }
    for (const auto &child : node->getChildren()) {
      visit(child);
    }
  };
  visit(tree);
  return errors;
}

std::vector<LangError>
ASTValidation::findInvalidConnectionProperties(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }

  std::map<std::string, std::shared_ptr<DeclarationNode>> blueprints;
  for (const auto &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "connection") {
      if (decl->getPropertyValue("sourceStreams") ||
          decl->getPropertyValue("destinationStreams") ||
          decl->getPropertyValue("sourceDomains") ||
          decl->getPropertyValue("destinationDomains") ||
          decl->getPropertyValue("sourceFramework") ||
          decl->getPropertyValue("destinationFramework") ||
          decl->getPropertyValue("sourceImports") ||
          decl->getPropertyValue("destinationImports") ||
          decl->getPropertyValue("sourceEntities") ||
          decl->getPropertyValue("destinationEntities")) {
        if (blueprints.find(decl->getName()) == blueprints.end()) {
          blueprints[decl->getName()] = decl;
        }
      }
    }
  }

  static const std::set<std::string> reservedProps = {
      "sourceFramework",    "destinationFramework", "sourceDomains",
      "destinationDomains", "sourceStreams",        "destinationStreams",
      "sourceImports",      "destinationImports",   "sourceEntities",
      "destinationEntities", "meta",                "label"};

  auto checkProps = [&](const std::string &connName,
                        const std::vector<std::shared_ptr<PropertyNode>> &props,
                        const std::shared_ptr<DeclarationNode> &bp) {
    for (const auto &prop : props) {
      const std::string &pName = prop->getName();
      if (reservedProps.count(pName)) {
        continue;
      }
      if (bp && !bp->getPropertyValue(pName)) {
        LangError err;
        err.type = LangError::InvalidPort;
        err.errorTokens = {connName, pName};
        prop->copyLocationTo(err);
        errors.push_back(err);
        continue;
      }
      if (pName == "port" || pName == "fifo") {
        ASTNode valNode = prop->getValue();
        if (valNode) {
          std::vector<LangError> evalErrs;
          int64_t val =
              ASTFunctions::evaluateConstInteger(valNode, {}, tree, &evalErrs);
          if (evalErrs.empty() && val < 0) {
            LangError err;
            err.type = LangError::ArrayIndexOutOfBounds;
            err.errorTokens = {pName, std::to_string(val)};
            prop->copyLocationTo(err);
            errors.push_back(err);
          }
        }
      }
    }
  };

  for (const auto &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() == "system") {
      auto conns = decl->getPropertyValue("connections");
      if (conns && conns->getNodeType() == AST::List) {
        for (const auto &item : conns->getChildren()) {
          if (!item) {
            continue;
          }
          if (item->getNodeType() == AST::Declaration) {
            auto itemDecl = std::static_pointer_cast<DeclarationNode>(item);
            auto bpIt = blueprints.find(itemDecl->getName());
            checkProps(itemDecl->getName(), itemDecl->getProperties(),
                       bpIt != blueprints.end() ? bpIt->second : nullptr);
          } else if (item->getNodeType() == AST::Function) {
            auto itemFunc = std::static_pointer_cast<FunctionNode>(item);
            auto bpIt = blueprints.find(itemFunc->getName());
            checkProps(itemFunc->getName(), itemFunc->getProperties(),
                       bpIt != blueprints.end() ? bpIt->second : nullptr);
          }
        }
      }
    } else if (decl->getEntityType() == "connection") {
      auto bpIt = blueprints.find(decl->getName());
      if (bpIt != blueprints.end() && bpIt->second != decl) {
        checkProps(decl->getName(), decl->getProperties(), bpIt->second);
      }
    }
  }

  return errors;
}

std::vector<LangError>
ASTValidation::findConstantRewrites(const ASTNode &tree) {
  std::vector<LangError> errors;
  if (!tree) {
    return errors;
  }
  std::set<std::string> hidden;
  std::map<std::string, std::string> written;
  collectConstantWritesImpl(tree, tree, hidden, written, errors);
  return errors;
}

void ASTValidation::validateSymbolUniqueness(const ScopeStack &scope,
                                             const ASTNode &tree,
                                             std::vector<LangError> &errors) {
  (void)tree;
  if (scope.empty()) {
    return;
  }
  const auto &scopeNodes = scope.back().second;
  checkDeclarationsUnique(scopeNodes, errors);

  for (const auto &node : scopeNodes) {
    if (!node || (node->getNodeType() != AST::Declaration &&
                  node->getNodeType() != AST::ArrayDeclaration)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (auto ports = decl->getPropertyValue("ports")) {
      checkDeclarationsUnique(ports->getChildren(), errors);
    }
    if (auto entities = decl->getPropertyValue("entities")) {
      ScopeStack childScope = scope;
      childScope.push_back({node, entities->getChildren()});
      validateSymbolUniqueness(childScope, tree, errors);
    }
  }
}

void ASTValidation::validatePlatform(const ASTNode &tree,
                                     std::vector<LangError> &errors) {
  if (!tree) {
    return;
  }
  auto systems = ASTQuery::getSystemNodes(tree);
  if (systems.empty()) {
    return;
  }
  for (size_t i = 1; i < systems.size(); i++) {
    const auto &dupNode = systems[i];
    LangError error;
    error.type = LangError::SystemRedefinition;
    dupNode->copyLocationTo(error);
    error.errorTokens.push_back(dupNode->platformName());
    errors.push_back(error);
  }
}

void ASTValidation::validateArrayIndices(const ASTNode &node,
                                         std::vector<LangError> &errors) {
  if (!node) {
    return;
  }
  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    auto indexList = arrayNode->index();
    if (indexList) {
      for (const auto &idx : indexList->getChildren()) {
        if (!idx) {
          continue;
        }
        auto t = idx->getNodeType();
        if (t != AST::Int && t != AST::Entity && t != AST::Array &&
            t != AST::MemberAccess && t != AST::Range &&
            t != AST::GeneratorRange && t != AST::Expression) {
          LangError error;
          error.type = LangError::InvalidIndexType;
          arrayNode->copyLocationTo(error);
          error.errorTokens.push_back(arrayNode->getName());
          errors.push_back(error);
        } else {
          validateArrayIndices(idx, errors);
        }
      }
    }
    return;
  }
  for (const ASTNode &child : node->getChildren()) {
    validateArrayIndices(child, errors);
  }
}

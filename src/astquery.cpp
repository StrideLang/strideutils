#include "stride/utils/astquery.h"
#include "stride/parser/strideparser.h"
#include "stride/utils/astfunctions.h"
#include "stride/utils/logger.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <map>
#include <set>
#include <iostream>
#include <iterator>
#include <sstream>
#include <functional>
#include <unordered_map>

using namespace strd;

namespace {
// A tree's declarations by name, as positions in its children in source order.
// Lookups still check every candidate as before; the index only skips the
// declarations that cannot match. It is rebuilt when the tree's children
// change (AST::getChildrenVersion). Names and typeName properties are set
// when a declaration is made and never change.
struct TreeIndex {
  std::weak_ptr<AST> owner;
  uint64_t version = 0;
  size_t size = 0;
  // By getName()
  std::unordered_map<std::string, std::vector<uint32_t>> byName;
  // By getName() and by a String typeName property: what
  // findTypeDeclarationByName can match
  std::unordered_map<std::string, std::vector<uint32_t>> byTypeName;
};

const std::vector<uint32_t> &noCandidates() {
  static const std::vector<uint32_t> none;
  return none;
}

const TreeIndex &treeIndex(const ASTNode &tree) {
  // One set of indexes per thread: queries never share one across threads
  thread_local std::unordered_map<const AST *, TreeIndex> indexes;
  const auto &children = tree->getChildren();
  auto found = indexes.find(tree.get());
  if (found != indexes.end()) {
    const TreeIndex &index = found->second;
    bool sameTree = !index.owner.expired() && !index.owner.owner_before(tree) &&
                    !tree.owner_before(index.owner);
    if (sameTree && index.version == tree->getChildrenVersion() &&
        index.size == children.size()) {
      return index;
    }
  }
  if (indexes.size() > 64) {
    for (auto it = indexes.begin(); it != indexes.end();) {
      it = it->second.owner.expired() ? indexes.erase(it) : std::next(it);
    }
  }
  TreeIndex &index = indexes[tree.get()];
  index = TreeIndex();
  index.owner = tree;
  index.version = tree->getChildrenVersion();
  index.size = children.size();
  for (uint32_t i = 0; i < children.size(); i++) {
    const ASTNode &node = children[i];
    if (!node || (node->getNodeType() != AST::Declaration &&
                  node->getNodeType() != AST::ArrayDeclaration)) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    std::string name = decl->getName();
    index.byName[name].push_back(i);
    index.byTypeName[name].push_back(i);
    ASTNode typeName = decl->getPropertyValue("typeName");
    if (typeName && typeName->getNodeType() == AST::String) {
      const std::string &value =
          std::static_pointer_cast<ValueNode>(typeName)->getStringValue();
      if (value != name) {
        index.byTypeName[value].push_back(i);
      }
    }
  }
  return index;
}

// Positions of the declarations in tree named `name` (without any @tag)
const std::vector<uint32_t> &declarationsNamed(const ASTNode &tree,
                                               const std::string &name) {
  const TreeIndex &index = treeIndex(tree);
  auto it = index.byName.find(name.substr(0, name.find('@')));
  return it == index.byName.end() ? noCandidates() : it->second;
}

// Positions of the declarations in tree that findTypeDeclarationByName could
// match for typeName
const std::vector<uint32_t> &typeDeclarationsNamed(const ASTNode &tree,
                                                   const std::string &typeName) {
  const TreeIndex &index = treeIndex(tree);
  auto it = index.byTypeName.find(typeName);
  return it == index.byTypeName.end() ? noCandidates() : it->second;
}

bool declMatchesNameAndAt(const std::string &objectName,
                          const std::shared_ptr<DeclarationNode> &decl,
                          bool matchAnyAtIfUnspecified = false) {
  if (!decl) {
    return false;
  }
  size_t atPos = objectName.find('@');
  if (atPos != std::string::npos) {
    std::string nameWithoutAt = objectName.substr(0, atPos);
    std::string atTag = objectName.substr(atPos + 1);
    if (decl->getName() == nameWithoutAt) {
      auto atProp = decl->getCompilerProperty("_at");
      if (atProp) {
        if (atProp->getNodeType() == AST::String) {
          auto valNode = std::static_pointer_cast<ValueNode>(atProp);
          if (valNode->getStringValue() == atTag) {
            return true;
          }
        } else if (atProp->getNodeType() == AST::Int) {
          auto valNode = std::static_pointer_cast<ValueNode>(atProp);
          if (std::to_string(valNode->getIntValue()) == atTag) {
            return true;
          }
        }
      }
    }
    return false;
  }
  if (decl->getName() == objectName) {
    auto atProp = decl->getCompilerProperty("_at");
    if (!atProp || matchAnyAtIfUnspecified) {
      return true;
    }
  }
  return false;
}

// Splits `A::B::Name`: appends A and B to `scopes` and returns Name.
std::string splitQualifiedName(const std::string &name,
                               std::vector<std::string> &scopes) {
  std::string baseName = name;
  size_t pos = 0;
  while ((pos = baseName.find("::")) != std::string::npos) {
    scopes.push_back(baseName.substr(0, pos));
    baseName = baseName.substr(pos + 2);
  }
  return baseName;
}

bool isDeclaration(const ASTNode &node) {
  return node->getNodeType() == AST::Declaration ||
         node->getNodeType() == AST::ArrayDeclaration;
}

std::string frameworkOf(const ASTNode &node) {
  ASTNode frameworkNode = node->getCompilerProperty("framework");
  if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
  }
  return std::string();
}
} // namespace

std::vector<StreamEntityDescriptor>
ASTQuery::getContainedStreamEntities(std::shared_ptr<DeclarationNode> decl,
                                   const ScopeStack &scope, ASTNode tree) {
  std::vector<StreamEntityDescriptor> descriptors;
  if (!decl) {
    return descriptors;
  }

  std::set<std::string> collectedProps;

  auto collectStreamsFromValue =
      [](ASTNode propVal) -> std::vector<std::shared_ptr<StreamNode>> {
    std::vector<std::shared_ptr<StreamNode>> streams;
    if (!propVal) {
      return streams;
    }
    if (propVal->getNodeType() == AST::Stream) {
      streams.push_back(std::static_pointer_cast<StreamNode>(propVal));
    } else if (propVal->getNodeType() == AST::List) {
      for (const auto &c : propVal->getChildren()) {
        if (c && c->getNodeType() == AST::Stream) {
          streams.push_back(std::static_pointer_cast<StreamNode>(c));
        }
      }
    }
    return streams;
  };

  auto isStreamTypeRef = [](const ASTNode &node) -> bool {
    if (!node)
      return false;
    if (node->getNodeType() == AST::Entity) {
      const std::string &name =
          std::static_pointer_cast<EntityNode>(node)->getName();
      return name == "_StreamType" || name == "_Stream" || name == "stream";
    }
    if (node->getNodeType() == AST::Declaration) {
      const std::string &name =
          std::static_pointer_cast<DeclarationNode>(node)->getName();
      return name == "_StreamType" || name == "_Stream" || name == "stream";
    }
    if (node->getNodeType() == AST::String) {
      const std::string &val =
          std::static_pointer_cast<ValueNode>(node)->getStringValue();
      return val == "_StreamType" || val == "_Stream" || val == "stream";
    }
    return false;
  };

  auto checkTypeItem = [&](const ASTNode &typeItem) -> bool {
    if (!typeItem)
      return false;
    if (isStreamTypeRef(typeItem)) {
      return true;
    }
    if (typeItem->getNodeType() == AST::Declaration) {
      auto d = std::static_pointer_cast<DeclarationNode>(typeItem);
      auto isStreamEntityNode = d->getPropertyValue("isStreamEntity");
      if (isStreamEntityNode &&
          isStreamEntityNode->getNodeType() == AST::Switch) {
        if (std::static_pointer_cast<ValueNode>(isStreamEntityNode)
                ->getSwitchValue()) {
          return true;
        }
      }
      for (const char *listPropName : {"allowed", "allowedTypes", "types"}) {
        auto listProp = d->getPropertyValue(listPropName);
        if (listProp) {
          if (listProp->getNodeType() == AST::List) {
            for (const auto &c : listProp->getChildren()) {
              if (isStreamTypeRef(c))
                return true;
            }
          } else if (isStreamTypeRef(listProp)) {
            return true;
          }
        }
      }
    }
    return false;
  };

  // 1. Schema reflection
  std::vector<ASTNode> portList;
  auto typeDecl = ASTQuery::findTypeDeclaration(decl, scope, tree);
  if (typeDecl) {
    portList = ASTQuery::getPortsForTypeEntity(typeDecl, scope, tree);
  }
  if (portList.empty()) {
    portList = ASTQuery::getPortsForType(decl->getEntityType(), scope, tree);
  }

  for (const ASTNode &portNode : portList) {
    if (portNode->getNodeType() != AST::Declaration) {
      continue;
    }
    auto propDef = std::static_pointer_cast<DeclarationNode>(portNode);
    auto nameVal = propDef->getPropertyValue("name");
    if (!nameVal || nameVal->getNodeType() != AST::String) {
      continue;
    }
    std::string propName =
        std::static_pointer_cast<ValueNode>(nameVal)->getStringValue();

    if (collectedProps.count(propName)) {
      continue;
    }

    bool isStreamContainer = false;

    // Check isStreamEntity: on
    auto isStreamEntityNode = propDef->getPropertyValue("isStreamEntity");
    if (isStreamEntityNode && isStreamEntityNode->getNodeType() == AST::Switch) {
      isStreamContainer = std::static_pointer_cast<ValueNode>(isStreamEntityNode)
                              ->getSwitchValue();
    }

    // Check types / allowedTypes
    if (!isStreamContainer) {
      auto typesVal = propDef->getPropertyValue("allowedTypes");
      if (!typesVal) {
        typesVal = propDef->getPropertyValue("types");
      }
      if (typesVal) {
        if (typesVal->getNodeType() == AST::List) {
          for (const auto &typeItem : typesVal->getChildren()) {
            if (checkTypeItem(typeItem)) {
              isStreamContainer = true;
              break;
            }
          }
        } else {
          if (checkTypeItem(typesVal)) {
            isStreamContainer = true;
          }
        }
      }
    }

    if (isStreamContainer) {
      std::string executionStage;
      auto stageProp = propDef->getPropertyValue("executionStage");
      if (stageProp && stageProp->getNodeType() == AST::String) {
        executionStage =
            std::static_pointer_cast<ValueNode>(stageProp)->getStringValue();
      } else if (propName == "streams") {
        executionStage = "default";
      } else {
        executionStage = propName;
      }

      ASTNode propVal = decl->getPropertyValue(propName);
      auto streams = collectStreamsFromValue(propVal);
      if (!streams.empty()) {
        descriptors.push_back({propName, std::move(streams), executionStage});
      }
      collectedProps.insert(propName);
    }
  }

  // 2. Structural fallback:
  // If no schema was available or if properties holding streams were not
  // defined in schema, inspect decl->getProperties(). Any property whose value
  // is an AST::Stream or a ListNode of AST::Streams is automatically collected.
  if (portList.empty() || collectedProps.empty()) {
    for (const auto &prop : decl->getProperties()) {
      if (!prop)
        continue;
      std::string propName = prop->getName();
      if (propName == "entities")
        continue;
      if (collectedProps.count(propName))
        continue;

      auto streams = collectStreamsFromValue(prop->getValue());
      if (!streams.empty()) {
        std::string executionStage =
            (propName == "streams") ? "default" : propName;
        descriptors.push_back({propName, std::move(streams), executionStage});
        collectedProps.insert(propName);
      }
    }
  }

  // 3. Nested container traversal:
  // If an entity contains child declarations that are stream containers (e.g.
  // state.transitions containing transition objects), collect those
  // hierarchically.
  for (const auto &prop : decl->getProperties()) {
    if (!prop)
      continue;
    std::string propName = prop->getName();
    if (propName == "entities")
      continue; // child blocks are scoped separately
    if (propName == "streams")
      continue;
    ASTNode propVal = prop->getValue();
    if (!propVal)
      continue;

    if (propVal->getNodeType() == AST::Declaration ||
        propVal->getNodeType() == AST::ArrayDeclaration) {
      auto childDecl = std::static_pointer_cast<DeclarationNode>(propVal);
      auto childBlocks = getContainedStreamEntities(childDecl, scope, tree);
      descriptors.insert(descriptors.end(), childBlocks.begin(),
                         childBlocks.end());
    } else if (propVal->getNodeType() == AST::List) {
      for (const auto &item : propVal->getChildren()) {
        if (item && (item->getNodeType() == AST::Declaration ||
                     item->getNodeType() == AST::ArrayDeclaration)) {
          auto childDecl = std::static_pointer_cast<DeclarationNode>(item);
          auto childBlocks = getContainedStreamEntities(childDecl, scope, tree);
          descriptors.insert(descriptors.end(), childBlocks.begin(),
                             childBlocks.end());
        }
      }
    }
  }

  return descriptors;
}

std::vector<std::shared_ptr<SystemNode>>
ASTQuery::getSystemNodes(ASTNode tree) {
  //  Q_ASSERT(m_tree);
  std::vector<std::shared_ptr<SystemNode>> platformNodes;
  if (!tree) {
    return platformNodes;
  }
  for (const ASTNode &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Platform) {
      platformNodes.push_back(std::static_pointer_cast<SystemNode>(node));
    }
  }
  return platformNodes;
}

std::string ASTQuery::getImportPath(std::shared_ptr<ImportNode> import) {
  std::string path;
  for (const auto &segment : import->getNamespaceList()) {
    path += segment + "::";
  }
  return path + import->importName();
}

std::vector<std::shared_ptr<ImportNode>>
ASTQuery::getImportNodes(ASTNode tree) {
  std::vector<std::shared_ptr<ImportNode>> importList;
  if (!tree) {
    return importList;
  }
  for (const ASTNode &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Import) {
      std::shared_ptr<ImportNode> import =
          std::static_pointer_cast<ImportNode>(node);
      bool imported = false;
      for (const auto &importNode : importList) {
        if ((getImportPath(std::static_pointer_cast<ImportNode>(importNode)) ==
             getImportPath(import)) &&
            (std::static_pointer_cast<ImportNode>(importNode)->importAlias() ==
             import->importAlias())) {
          imported = true;
          break;
        }
      }
      if (!imported) {
        importList.push_back(import);
      }
    }
  }
  return importList;
}

std::vector<std::shared_ptr<PackageNode>>
ASTQuery::getPackageNodes(ASTNode tree) {
  std::vector<std::shared_ptr<PackageNode>> packageList;
  if (!tree) {
    return packageList;
  }
  for (const ASTNode &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Package) {
      packageList.push_back(std::static_pointer_cast<PackageNode>(node));
    }
  }
  return packageList;
}

std::shared_ptr<DeclarationNode> ASTQuery::findDeclarationWithType(
    std::string objectName, std::string type, const ScopeStack &scopeStack,
    ASTNode tree, std::vector<std::string> namespaces, std::string framework) {
  auto decls = ASTQuery::findAllDeclarations(objectName, scopeStack, tree,
                                             namespaces, framework);
  for (const auto &decl : decls) {
    if (decl && decl->getEntityType() == type) {
      return decl;
    }
  }
  return nullptr;
}

std::vector<std::shared_ptr<DeclarationNode>> ASTQuery::findAllDeclarations(
    std::string objectName, const ScopeStack &scopeStack, ASTNode tree,
    std::vector<std::string> namespaces, std::string currentFramework) {
  std::vector<std::shared_ptr<DeclarationNode>> decls;
  std::vector<std::string> scopesList = namespaces;
  objectName = splitQualifiedName(objectName, scopesList);

  auto add = [&](const std::shared_ptr<DeclarationNode> &decl) {
    if (std::find(decls.begin(), decls.end(), decl) == decls.end()) {
      decls.push_back(decl);
    }
  };
  // Scopes, innermost first. A declaration from a framework also matches
  // when qualified as seen from inside its own framework.
  for (auto subScopeIt = scopeStack.rbegin(); subScopeIt != scopeStack.rend();
       subScopeIt++) {
    for (const ASTNode &scopeNode : subScopeIt->second) {
      if (!isDeclaration(scopeNode)) {
        continue;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(scopeNode);
      if (!declMatchesNameAndAt(objectName, decl, true)) {
        continue;
      }
      if (ASTQuery::namespaceMatch(scopesList, decl, currentFramework)) {
        add(decl);
      } else {
        ASTNode frameworkNode = decl->getCompilerProperty("framework");
        if (frameworkNode && frameworkNode->getNodeType() == AST::String &&
            ASTQuery::namespaceMatch(scopesList, decl, frameworkOf(decl))) {
          add(decl);
        }
      }
    }
  }
  if (tree) {
    const auto &children = tree->getChildren();
    for (uint32_t i : declarationsNamed(tree, objectName)) {
      auto decl = std::static_pointer_cast<DeclarationNode>(children[i]);
      if (declMatchesNameAndAt(objectName, decl, true) &&
          ASTQuery::namespaceMatch(scopesList, decl, currentFramework)) {
        add(decl);
      }
    }
  }
  return decls;
}

std::shared_ptr<DeclarationNode>
ASTQuery::findTypeDeclaration(std::shared_ptr<DeclarationNode> entityDecl,
                              const ScopeStack &scope, ASTNode tree,
                              std::string currentFramework) {
  if (!entityDecl) {
    return nullptr;
  }
  std::string typeName = entityDecl->getEntityType();
  return ASTQuery::findTypeDeclarationByName(
      typeName, scope, tree, entityDecl->getNamespaceList(), currentFramework);
}

std::shared_ptr<DeclarationNode> ASTQuery::findTypeDeclarationByName(
    std::string typeName, const ScopeStack &scope, ASTNode tree,
    std::vector<std::string> namespaces, std::string currentFramework) {
  std::vector<std::string> scopesList = namespaces;
  typeName = splitQualifiedName(typeName, scopesList);

  auto getDecl = [&](ASTNode scopeMember, std::string typeName,
                     std::vector<std::string> namespaces)
      -> std::shared_ptr<DeclarationNode> {
    std::shared_ptr<DeclarationNode> declarationNode =
        std::static_pointer_cast<DeclarationNode>(scopeMember);
    if (declarationNode->getEntityType() == "type" ||
        declarationNode->getEntityType() == "platformEntity") {
      ASTNode valueNode = declarationNode->getPropertyValue("typeName");
      if (valueNode && valueNode->getNodeType() == AST::String) {
        auto value = std::static_pointer_cast<ValueNode>(valueNode);
        if (typeName == value->getStringValue()) {
          if (ASTQuery::namespaceMatch(namespaces, declarationNode,
                                       currentFramework)) {
            return declarationNode;
          }
        }
      }
    } else if (declarationNode->getEntityType() == "platformModule") {
      if (typeName == declarationNode->getName()) {
        if (ASTQuery::namespaceMatch(namespaces, declarationNode,
                                     currentFramework)) {
          return declarationNode;
        }
      }
    }
    return nullptr;
  };
  // The tree first, then the scopes from the outermost
  if (tree) {
    const auto &children = tree->getChildren();
    for (uint32_t i : typeDeclarationsNamed(tree, typeName)) {
      if (auto decl = getDecl(children[i], typeName, namespaces)) {
        return decl;
      }
    }
  }
  for (const auto &subScope : scope) {
    for (const auto &scopeMember : subScope.second) {
      if (isDeclaration(scopeMember)) {
        if (auto decl = getDecl(scopeMember, typeName, namespaces)) {
          return decl;
        }
      }
    }
  }
  return nullptr;
}

std::string ASTQuery::getNodeName(ASTNode node) {
  if (!node) {
    return std::string();
  }
  if (node->getNodeType() == AST::Entity) {
    EntityNode *name = static_cast<EntityNode *>(node.get());
    std::string n = name->getName();
    auto atProp = node->getCompilerProperty("_at");
    if (atProp) {
      if (atProp->getNodeType() == AST::String) {
        n += "@" + std::static_pointer_cast<ValueNode>(atProp)->getStringValue();
      } else if (atProp->getNodeType() == AST::Int) {
        n += "@" + std::to_string(std::static_pointer_cast<ValueNode>(atProp)->getIntValue());
      }
    }
    return n;
  } else if (node->getNodeType() == AST::Array) {
    // Arrays have no `_at`: the parser rejects Arr[i]@Domain
    return static_cast<ArrayNode *>(node.get())->getName();
  } else if (node->getNodeType() == AST::Function) {
    FunctionNode *func = static_cast<FunctionNode *>(node.get());
    std::string n = func->getName();
    auto atProp = node->getCompilerProperty("_at");
    if (atProp) {
      if (atProp->getNodeType() == AST::String) {
        n += "@" + std::static_pointer_cast<ValueNode>(atProp)->getStringValue();
      } else if (atProp->getNodeType() == AST::Int) {
        n += "@" + std::to_string(std::static_pointer_cast<ValueNode>(atProp)->getIntValue());
      }
    }
    return n;
  } else if (node->getNodeType() == AST::List) {
    std::string listCommonName;
    for (const auto &elem : node->getChildren()) {
      auto elemName = getNodeName(elem);
      if (listCommonName.size() == 0) {
        listCommonName = elemName;
      } else if (elemName != listCommonName) {
        return std::string();
      }
    }
    return listCommonName;
  } else if (node->getNodeType() == AST::Declaration ||
             node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    std::string n = decl->getName();
    auto atProp = node->getCompilerProperty("_at");
    if (atProp) {
      if (atProp->getNodeType() == AST::String) {
        n += "@" + std::static_pointer_cast<ValueNode>(atProp)->getStringValue();
      } else if (atProp->getNodeType() == AST::Int) {
        n += "@" + std::to_string(std::static_pointer_cast<ValueNode>(atProp)->getIntValue());
      }
    }
    return n;
  } else if (node->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->isUnary()) {
      return getNodeName(expr->getValue());
    } else {
      return getNodeName(expr->getLeft());
    }
  } else {
  }
  return std::string();
}

int ASTQuery::getNodeSize(ASTNode node, const ScopeStack &scopeStack,
                          ASTNode tree) {
  int size = 1;
  if (node->getNodeType() == AST::Array) {
    auto arrayNode = std::static_pointer_cast<ArrayNode>(node);
    std::vector<LangError> errors;
    size = getArraySize(arrayNode, scopeStack, tree, &errors);
    if (errors.size() > 0) {
      return -1;
    }
    assert(errors.size() == 0);
    return size;
  } else if (node->getNodeType() == AST::Expression) {
    ExpressionNode *expr = static_cast<ExpressionNode *>(node.get());
    if (expr->isUnary()) {
      return getNodeSize(expr->getValue(), scopeStack, tree);
    } else {
      int leftSize = getNodeSize(expr->getLeft(), scopeStack, tree);
      int rightSize = getNodeSize(expr->getLeft(), scopeStack, tree);
      if (leftSize == rightSize) {
        return leftSize;
      } else {
        return -1;
      }
    }
  } else if (node->getNodeType() == AST::Entity) {
    EntityNode *entityNode = static_cast<EntityNode *>(node.get());
    std::shared_ptr<DeclarationNode> decl = ASTQuery::findDeclarationByName(
        entityNode->getName(), scopeStack, tree, entityNode->getNamespaceList());
    if (!decl) {
      size = -1; // Entity not declared
    } else if (decl->getNodeType() == AST::ArrayDeclaration) {
      std::vector<LangError> errors;
      size = getEntityDeclaredSize(decl, {}, tree, &errors);
    } else if (decl->getNodeType() == AST::Declaration) {
      if (isGenerator(decl)) {
        std::vector<LangError> errors;
        size = getEntityDeclaredSize(decl, {}, tree, &errors);
      } else {
        size = 1;
      }
    } else {
      assert(0 == 1);
    }
  } else if (node->getNodeType() == AST::Function) {
    std::vector<std::shared_ptr<PropertyNode>> properties =
        static_cast<FunctionNode *>(node.get())->getProperties();
    std::vector<LangError> errors;
    size = getLargestPropertySize(properties, {}, tree, &errors);
  } else if (node->getNodeType() == AST::List) {
    size = node->getChildren().size();
  } else if (node->getNodeType() == AST::Stream) {
    StreamNode *st = static_cast<StreamNode *>(node.get());
    size = getNodeSize(st->getLeft(), scopeStack, tree);
  }

  return size;
}

int ASTQuery::getArraySize(std::shared_ptr<ArrayNode> arrayNode,
                           const ScopeStack &scope, ASTNode tree,
                           std::vector<LangError> *errors) {
  std::shared_ptr<ListNode> indexList = arrayNode->index();
  int size = 0;
  std::vector<ASTNode> listExprs = indexList->getChildren();
  std::string type;

  for (const ASTNode &expr : listExprs) {
    switch (expr->getNodeType()) {
    case AST::Int:
      size += 1; // FIXME looks wrong
      break;
    case AST::Range:
      size += ASTFunctions::evaluateConstInteger(
                  static_cast<RangeNode *>(expr.get())->endIndex(), scope, tree,
                  errors) -
              ASTFunctions::evaluateConstInteger(
                  static_cast<RangeNode *>(expr.get())->startIndex(), scope,
                  tree, errors) +
              1;
      break;
    case AST::GeneratorRange:
      size += ASTFunctions::evaluateConstInteger(
                  static_cast<GeneratorRangeNode *>(expr.get())->endIndex(),
                  scope, tree, errors) -
              ASTFunctions::evaluateConstInteger(
                  static_cast<GeneratorRangeNode *>(expr.get())->startIndex(),
                  scope, tree, errors) +
              1;
      break;
    case AST::Expression:
      type = ASTQuery::getNodeSize(expr, scope, tree);
      if (type == "_IntLiteral" || type == DataTypes::Int) {
        size += 1;
      } else {
        LOG_ERROR() << arrayNode->getName() << ": size "
                    << expr->toText() << " is not an integer" << std::endl;
      }
      break;
    case AST::Entity:
      size += 1;
      break;

    case AST::MemberAccess:
      size = -2;
      return size;
    default:
      break;
    }
  }

  return size;
}

bool ASTQuery::isGenerator(std::shared_ptr<DeclarationNode> decl) {
  if (!decl)
    return false;
  auto isGenProp = decl->getCompilerProperty("_isGenerator");
  return isGenProp && isGenProp->getNodeType() == AST::Switch &&
         std::static_pointer_cast<ValueNode>(isGenProp)->getSwitchValue();
}

int64_t ASTQuery::generatorRangeSize(int64_t start, int64_t end,
                                     int64_t step) {
  if (step > 0 && end >= start) {
    return (end - start) / step + 1;
  }
  if (step < 0 && end <= start) {
    return (start - end) / (-step) + 1;
  }
  return 0;
}

int ASTQuery::getEntityDeclaredSize(std::shared_ptr<DeclarationNode> entityDecl,
                                    const ScopeStack &scope, ASTNode tree,
                                    std::vector<LangError> *errors) {
  if (entityDecl->getNodeType() == AST::Declaration) {
    if (isGenerator(entityDecl)) {
      auto rangeProp = entityDecl->getCompilerProperty("_generatorRange");
      if (rangeProp) {
        if (rangeProp->getNodeType() == AST::GeneratorRange) {
          auto genNode =
              std::static_pointer_cast<GeneratorRangeNode>(rangeProp);
          ASTNode start = genNode->startIndex();
          ASTNode end = genNode->endIndex();
          ASTNode step = genNode->stepIndex();
          int startIndex =
              ASTFunctions::evaluateConstInteger(start, scope, tree, errors);
          int endIndex =
              ASTFunctions::evaluateConstInteger(end, scope, tree, errors);
          int stepVal = 1;
          if (step) {
            stepVal =
                ASTFunctions::evaluateConstInteger(step, scope, tree, errors);
          }
          return static_cast<int>(
              generatorRangeSize(startIndex, endIndex, stepVal));
        } else if (rangeProp->getNodeType() == AST::Range) {
          auto rNode = std::static_pointer_cast<RangeNode>(rangeProp);
          ASTNode start = rNode->startIndex();
          ASTNode end = rNode->endIndex();
          int startIndex =
              ASTFunctions::evaluateConstInteger(start, scope, tree, errors);
          int endIndex =
              ASTFunctions::evaluateConstInteger(end, scope, tree, errors);
          if (endIndex >= startIndex) {
            return endIndex - startIndex + 1;
          }
          return 0;
        } else if (rangeProp->getNodeType() == AST::List) {
          return static_cast<int>(rangeProp->getChildren().size());
        } else if (rangeProp->getNodeType() == AST::Entity) {
          auto name =
              std::static_pointer_cast<EntityNode>(rangeProp)->getName();
          auto resolvedDecl = ASTQuery::findDeclarationByName(
              name, scope, tree, entityDecl->getNamespaceList());
          if (resolvedDecl) {
            return getEntityDeclaredSize(resolvedDecl, scope, tree, errors);
          }
        }
      }
      return -1;
    }
    if (entityDecl->getEntityType() == "buffer") {
      auto decl = std::static_pointer_cast<DeclarationNode>(entityDecl);
      for (const char *propName : {"frameSize", "capacity", "size"}) {
        auto sizeNode = decl->getPropertyValue(propName);
        if (sizeNode && sizeNode->getNodeType() != AST::None) {
          auto size =
              ASTFunctions::evaluateConstInteger(sizeNode, scope, tree, errors);
          if (size > 0) {
            return size;
          }
        }
      }
      return -1;
    } else {
      return 1;
    }
  }
  int size = -1;
  assert(entityDecl->getNodeType() == AST::ArrayDeclaration);
  ArrayNode *arrayNode =
      static_cast<ArrayNode *>(entityDecl->getArrayIndex().get());
  if (arrayNode->getNodeType() == AST::Array) {
    size = 0;
    auto indexList = arrayNode->index();
    std::vector<ASTNode> indexExps = indexList->getChildren();
    for (const ASTNode &exp : indexExps) {
      if (exp->getNodeType() == AST::Range) {
        RangeNode *range = static_cast<RangeNode *>(exp.get());
        ASTNode start = range->startIndex();
        int startIndex, endIndex;
        startIndex =
            ASTFunctions::evaluateConstInteger(start, scope, tree, errors);
        ASTNode end = range->endIndex();
        endIndex = ASTFunctions::evaluateConstInteger(end, scope, tree, errors);
        if (endIndex >= startIndex) {
          size += endIndex - startIndex + 1;
        }

      } else if (exp->getNodeType() == AST::GeneratorRange) {
        GeneratorRangeNode *genRange =
            static_cast<GeneratorRangeNode *>(exp.get());
        ASTNode start = genRange->startIndex();
        ASTNode end = genRange->endIndex();
        ASTNode step = genRange->stepIndex();
        int startIndex =
            ASTFunctions::evaluateConstInteger(start, scope, tree, errors);
        int endIndex =
            ASTFunctions::evaluateConstInteger(end, scope, tree, errors);
        int stepVal = 1;
        if (step) {
          stepVal =
              ASTFunctions::evaluateConstInteger(step, scope, tree, errors);
        }
        if (stepVal > 0 && endIndex >= startIndex) {
          size += (endIndex - startIndex) / stepVal + 1;
        }

      } else if (exp->getNodeType() == AST::MemberAccess) {
        // An array's size (Squares.size) is known now; a port's size
        // (OutputPort.size) comes from the call's connection
        std::vector<LangError> memberErrors;
        const int64_t memberSize =
            ASTFunctions::evaluateConstInteger(exp, scope, tree, &memberErrors);
        if (!memberErrors.empty()) {
          return -2;
        }
        size += static_cast<int>(memberSize);
      } else {
        std::vector<LangError> internalErrors;
        size += ASTFunctions::evaluateConstInteger(exp, scope, tree,
                                                   &internalErrors);
        if (internalErrors.size() > 0) {
          if (errors) {
            LangError error;
            error.type = LangError::InvalidIndexType;
            exp->copyLocationTo(error);
            error.errorTokens.push_back(arrayNode->getName());
            errors->push_back(error);
          }
        }
      }
    }
  }
  return size;
}

std::shared_ptr<DeclarationNode> ASTQuery::synthesizeArrayDeclarationElement(
    std::shared_ptr<DeclarationNode> arrayDeclaration, uint64_t index,
    const ScopeStack &scope, ASTNode tree) {
  if (arrayDeclaration->getNodeType() != AST::ArrayDeclaration) {
    return nullptr;
  }

  std::shared_ptr<DeclarationNode> newDecl = std::make_shared<DeclarationNode>(
      arrayDeclaration->getName(), arrayDeclaration->getEntityType(), nullptr,
      arrayDeclaration->getFilename().c_str(), arrayDeclaration->getLine(),
      arrayDeclaration->getColumn());
  arrayDeclaration->copyLocationTo(newDecl);
  for (const auto &prop : arrayDeclaration->getProperties()) {
    auto value = prop->getValue();
    // TODO support more complex scenarios, e.g. entities that reference lists,
    // array ranges, etc.
    if (value->getNodeType() == AST::List) {
      if (value->getChildren().size() > index) {
        newDecl->setPropertyValue(prop->getName(),
                                  value->getChildren()[index]->deepCopy());
      } else {
        newDecl->setPropertyValue(prop->getName(), value->deepCopy());
      }
    } else {
      newDecl->setPropertyValue(prop->getName(), prop->getValue()->deepCopy());
    }
  }

  return newDecl;
}

int ASTQuery::getLargestPropertySize(
    std::vector<std::shared_ptr<PropertyNode>> &properties, const ScopeStack &scope,
    ASTNode tree, std::vector<LangError> *errors) {
  int maxSize = 1;
  for (const auto &property : properties) {
    ASTNode value = property->getValue();
    if (value->getNodeType() == AST::Entity) {
      EntityNode *name = static_cast<EntityNode *>(value.get());
      std::shared_ptr<DeclarationNode> entityDecl =
          ASTQuery::findDeclarationByName(name->getName(), scope, tree, name->getNamespaceList());
      if (entityDecl) {
        if (entityDecl->getNodeType() == AST::Declaration) {
          if (maxSize < 1) {
            maxSize = 1;
          }
        } else if (entityDecl->getNodeType() == AST::ArrayDeclaration) {
          ASTNode index = entityDecl->getArrayIndex()->index();
          int newSize =
              ASTFunctions::evaluateConstInteger(index, {}, tree, errors);
          if (newSize > maxSize) {
            maxSize = newSize;
          }
        }
      }
    } else if (value->getNodeType() == AST::List) {
      ListNode *list = static_cast<ListNode *>(value.get());
      int newSize = list->getChildren().size();
      if (newSize > maxSize) {
        maxSize = newSize;
      }

    } else if (value->getNodeType() == AST::Int ||
               value->getNodeType() == AST::Real ||
               value->getNodeType() == AST::String) {
      if (maxSize < 1) {
        maxSize = 1;
      }
    }
  }
  return maxSize;
}

std::vector<std::shared_ptr<DeclarationNode>>
ASTQuery::getInheritedTypes(std::shared_ptr<DeclarationNode> entityTypeDecl,
                            const ScopeStack &scope, ASTNode tree) {
  std::vector<std::shared_ptr<DeclarationNode>> inheritedTypes;
  if (!entityTypeDecl) {
    return {};
  }
  ASTNode inherits = entityTypeDecl->getPropertyValue("inherits");
  if (inherits) {
    if (inherits->getNodeType() == AST::List) {
      for (const ASTNode &inheritsFromName : inherits->getChildren()) {
        if (inheritsFromName->getNodeType() == AST::String) {
          assert(0 == 1); // Disallowed
        } else if (inheritsFromName->getNodeType() == AST::Entity) {
          auto inheritsEntity =
              std::static_pointer_cast<EntityNode>(inheritsFromName);
          std::shared_ptr<DeclarationNode> inheritedDeclaration =
              ASTQuery::findDeclarationByName(inheritsEntity->getName(), scope,
                                              tree, inheritsEntity->getNamespaceList());
          if (inheritedDeclaration) {
            inheritedTypes.push_back(inheritedDeclaration);
            auto parentTypes =
                ASTQuery::getInheritedTypes(inheritedDeclaration, scope, tree);
            inheritedTypes.insert(inheritedTypes.end(), parentTypes.begin(),
                                  parentTypes.end());
          }
        }
      }
    } else if (inherits->getNodeType() == AST::String) {
      // String inherits is for framework inheritance, not type inheritance.
    } else if (inherits->getNodeType() == AST::Entity) {
      auto inheritsEntity = std::static_pointer_cast<EntityNode>(inherits);
      std::shared_ptr<DeclarationNode> inheritedDeclaration =
          ASTQuery::findDeclarationByName(inheritsEntity->getName(), scope,
                                          tree, inheritsEntity->getNamespaceList());
      if (inheritedDeclaration) {
        inheritedTypes.push_back(inheritedDeclaration);
        auto parentTypes =
            ASTQuery::getInheritedTypes(inheritedDeclaration, scope, tree);
        inheritedTypes.insert(inheritedTypes.end(), parentTypes.begin(),
                              parentTypes.end());
      }
    } else if (inherits->getNodeType() == AST::None) {
      // No inherits property, do nothing
    } else {
      LOG_WARNING() << entityTypeDecl->getName()
                    << ": inherits must name a type, not "
                    << inherits->toText() << std::endl;
    }
  }
  return inheritedTypes;
}

bool ASTQuery::isFinalType(std::shared_ptr<DeclarationNode> typeDecl) {
  if (!typeDecl) {
    return false;
  }
  auto finalProp = typeDecl->getPropertyValue("final");
  if (finalProp && finalProp->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(finalProp)->getSwitchValue();
  }
  return false;
}

std::vector<ASTNode>
ASTQuery::getInheritedPorts(std::shared_ptr<DeclarationNode> entityDecl,
                            const ScopeStack &scope, ASTNode tree) {
  std::vector<ASTNode> inheritedProperties;
  auto inheritedTypes = ASTQuery::getInheritedTypes(entityDecl, scope, tree);
  //  std::vector<std::string> inheritedName;
  for (const auto &typeDeclaration : inheritedTypes) {
    auto inheritedFromType =
        getPortsForTypeEntity(typeDeclaration, scope, tree);
    for (const ASTNode &property : inheritedFromType) {
      if (std::find(inheritedProperties.begin(), inheritedProperties.end(),
                    property) == inheritedProperties.end()) {
        inheritedProperties.push_back(property);
      }
      //      if (property->getNodeType() == AST::Declaration) {
      //        inheritedName.push_back(
      //            std::static_pointer_cast<DeclarationNode>(property)->getName());
      //      }
    }
  }
  return inheritedProperties;
}

std::vector<ASTNode>
ASTQuery::getPortsForType(std::string typeName, const ScopeStack &scope, ASTNode tree,
                          std::vector<std::string> namespaces,
                          std::string framework) {
  std::vector<ASTNode> portList;

  std::shared_ptr<DeclarationNode> typeDecl =
      ASTQuery::findTypeDeclarationByName(typeName, scope, tree, namespaces,
                                          framework);

  if (typeDecl) {
    if (typeDecl->getEntityType() == "type" ||
        typeDecl->getEntityType() == "platformModule" ||
        typeDecl->getEntityType() == "platformEntity") {
      ValueNode *name = static_cast<ValueNode *>(
          typeDecl->getPropertyValue("typeName").get());
      if (name) {
        assert(name->getNodeType() == AST::String);
        assert(name->getStringValue() == typeName);
        auto newPortList =
            ASTQuery::getPortsForTypeEntity(typeDecl, scope, tree);
        portList.insert(portList.end(), newPortList.begin(), newPortList.end());
      } else {
        LOG_ERROR()
            << "ASTQuery::getModulePortsForType type missing typeName port."
            << std::endl;
      }
    }

    //        QVector<ASTNode > inheritedProperties =
    //        getInheritedPorts(typeDecl, scope, tree); portList <<
    //        inheritedProperties;
  }

  return portList;
}

bool ASTQuery::isPublicProperty(std::shared_ptr<DeclarationNode> decl,
                                const std::string &property, const ScopeStack &scope,
                                ASTNode tree) {
  if (!decl) {
    return true;
  }
  for (const auto &port :
       ASTQuery::getPortsForType(decl->getEntityType(), scope, tree)) {
    if (!port || port->getNodeType() != AST::Declaration) {
      continue;
    }
    auto portDecl = std::static_pointer_cast<DeclarationNode>(port);
    auto nameNode = portDecl->getPropertyValue("name");
    if (!nameNode || nameNode->getNodeType() != AST::String ||
        std::static_pointer_cast<ValueNode>(nameNode)->getStringValue() !=
            property) {
      continue;
    }
    auto publicNode = portDecl->getPropertyValue("public");
    return !publicNode || publicNode->getNodeType() != AST::Switch ||
           std::static_pointer_cast<ValueNode>(publicNode)->getSwitchValue();
  }
  return true;
}

bool ASTQuery::isWriteableProperty(std::shared_ptr<DeclarationNode> decl,
                                   const std::string &property, const ScopeStack &scope,
                                   ASTNode tree) {
  if (!decl) {
    return true;
  }
  for (const auto &port :
       ASTQuery::getPortsForType(decl->getEntityType(), scope, tree)) {
    if (!port || port->getNodeType() != AST::Declaration) {
      continue;
    }
    auto portDecl = std::static_pointer_cast<DeclarationNode>(port);
    auto nameNode = portDecl->getPropertyValue("name");
    if (!nameNode || nameNode->getNodeType() != AST::String ||
        std::static_pointer_cast<ValueNode>(nameNode)->getStringValue() !=
            property) {
      continue;
    }
    auto writeableNode = portDecl->getPropertyValue("writeable");
    return !writeableNode || writeableNode->getNodeType() != AST::Switch ||
           std::static_pointer_cast<ValueNode>(writeableNode)->getSwitchValue();
  }
  return true;
}

std::vector<std::shared_ptr<DeclarationNode>>
ASTQuery::getScopeProviders(std::shared_ptr<DeclarationNode> decl,
                            const ScopeStack &scope, ASTNode tree,
                            std::string currentFramework,
                            std::shared_ptr<DeclarationNode> typeDeclaration) {
  std::vector<std::shared_ptr<DeclarationNode>> providers;
  if (!decl) {
    return providers;
  }
  if (!typeDeclaration) {
    typeDeclaration = findTypeDeclaration(decl, scope, tree, currentFramework);
  }
  if (!typeDeclaration) {
    return providers;
  }
  for (const auto &typeProperty :
       getPortsForTypeEntity(typeDeclaration, scope, tree)) {
    if (!typeProperty || typeProperty->getNodeType() != AST::Declaration) {
      continue;
    }
    auto propertyDecl = std::static_pointer_cast<DeclarationNode>(typeProperty);
    auto provides = propertyDecl->getPropertyValue("providesScope");
    auto nameNode = propertyDecl->getPropertyValue("name");
    if (!provides || provides->getNodeType() != AST::Switch ||
        !std::static_pointer_cast<ValueNode>(provides)->getSwitchValue() ||
        !nameNode || nameNode->getNodeType() != AST::String) {
      continue;
    }
    auto value = decl->getPropertyValue(
        std::static_pointer_cast<ValueNode>(nameNode)->getStringValue());
    if (!value || value->getNodeType() == AST::None) {
      continue;
    }
    if (auto provider = findDeclarationForNode(value, scope, tree)) {
      providers.push_back(provider);
    }
  }
  return providers;
}

std::vector<ASTNode>
ASTQuery::getPortsForTypeEntity(std::shared_ptr<DeclarationNode> entityDecl,
                                const ScopeStack &scope, ASTNode tree) {
  ASTNode portsValue = entityDecl->getPropertyValue("properties");
  std::vector<ASTNode> outList;
  if (portsValue && portsValue->getNodeType() != AST::None) {
    assert(portsValue->getNodeType() == AST::List);
    ListNode *portList = static_cast<ListNode *>(portsValue.get());
    for (const ASTNode &port : portList->getChildren()) {
      outList.push_back(port);
    }
  }

  auto inherited = ASTQuery::getInheritedPorts(entityDecl, scope, tree);
  outList.insert(outList.end(), inherited.begin(), inherited.end());
  return outList;
}

std::vector<ASTNode>
ASTQuery::getValidTypesForPort(std::shared_ptr<DeclarationNode> typeDeclaration,
                               std::string portName, const ScopeStack &scope,
                               ASTNode tree) {
  std::vector<ASTNode> validTypes;
  auto portList = ASTQuery::getPortsForTypeEntity(typeDeclaration, scope, tree);
  for (const ASTNode &node : portList) {
    DeclarationNode *portNode = static_cast<DeclarationNode *>(node.get());
    ValueNode *name =
        static_cast<ValueNode *>(portNode->getPropertyValue("name").get());
    if (name && name->getNodeType() == AST::String) {
      assert(name->getNodeType() == AST::String);
      if (name->getStringValue() == portName) {
        ASTNode typesPort = portNode->getPropertyValue("allowedTypes");
        if (!typesPort || typesPort->getNodeType() == AST::None) {
          typesPort = portNode->getPropertyValue("types");
        }
        if (typesPort) {
          if (typesPort->getNodeType() == AST::List) {
            for (const ASTNode &type : typesPort->getChildren()) {
              validTypes.push_back(type);
            }
          } else {
            validTypes.push_back(typesPort);
          }
        } else {
          LOG_ERROR() << "Expecting allowedTypes or types for port " << portName
                      << std::endl;
        }
      }
    } else {
      LOG_ERROR() << "Expecting string literal for name" << std::endl;
    }
  }
  return validTypes;
}

std::shared_ptr<DeclarationNode>
ASTQuery::findTypeClass(std::string name, ASTNode tree,
                        std::string currentFramework) {
  if (!tree) {
    return nullptr;
  }
  // Framework type classes overlay the dummy one in the library, which has no
  // framework.
  std::shared_ptr<DeclarationNode> frameworkClass;
  std::shared_ptr<DeclarationNode> libraryClass;
  for (const ASTNode &node : tree->getChildren()) {
    if (node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getEntityType() != "typeClass" || decl->getName() != name) {
      continue;
    }
    std::string framework;
    auto frameworkNode = decl->getCompilerProperty("framework");
    if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
      framework =
          std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
    }
    if (framework.empty()) {
      if (!libraryClass) {
        libraryClass = decl;
      }
    } else if (framework == currentFramework) {
      return decl;
    } else if (!frameworkClass) {
      frameworkClass = decl;
    }
  }
  return frameworkClass ? frameworkClass : libraryClass;
}

std::vector<std::string>
ASTQuery::getDataTypeClassNames(std::shared_ptr<DeclarationNode> decl,
                                ASTNode tree) {
  std::vector<std::string> names;
  auto typeDecl = ASTQuery::findTypeDeclaration(decl, {}, tree);
  if (!typeDecl) {
    return names;
  }
  for (const auto &allowedType :
       ASTQuery::getValidTypesForPort(typeDecl, "type", {}, tree)) {
    if (allowedType->getNodeType() == AST::Entity) {
      auto name = ASTQuery::getNodeName(allowedType);
      if (name != "_NoneLiteral") {
        names.push_back(name);
      }
    } else if (allowedType->getNodeType() == AST::Declaration) {
      auto constrainDecl =
          std::static_pointer_cast<DeclarationNode>(allowedType);
      if (constrainDecl->getEntityType() == "constrainedEntity" ||
          constrainDecl->getEntityType() == "constrainedList") {
        auto allowedNode = constrainDecl->getPropertyValue("allowed");
        if (allowedNode) {
          std::vector<ASTNode> allowedList;
          if (allowedNode->getNodeType() == AST::List) {
            allowedList = allowedNode->getChildren();
          } else {
            allowedList.push_back(allowedNode);
          }
          for (const auto &elem : allowedList) {
            if (elem->getNodeType() == AST::Entity) {
              auto name = ASTQuery::getNodeName(elem);
              if (name != "_NoneLiteral") {
                names.push_back(name);
              }
            }
          }
        }
      }
    }
  }
  return names;
}

bool ASTQuery::isRated(std::shared_ptr<DeclarationNode> decl, ASTNode tree) {
  auto typeDecl = ASTQuery::findTypeDeclaration(decl, {}, tree);
  if (!typeDecl) {
    return decl->getPropertyValue("rate") != nullptr;
  }
  if (typeDecl->getName() == "_Rated") {
    return true;
  }
  for (const auto &inherited :
       ASTQuery::getInheritedTypes(typeDecl, {}, tree)) {
    if (inherited->getName() == "_Rated") {
      return true;
    }
  }
  return false;
}

bool ASTQuery::isTypeClassMember(std::shared_ptr<DeclarationNode> typeClass,
                                 std::string typeName) {
  auto typesNode = typeClass->getPropertyValue("types");
  if (!typesNode) {
    return false;
  }
  for (const auto &member : typesNode->getChildren()) {
    if (ASTQuery::getNodeName(member) == typeName) {
      return true;
    }
  }
  return false;
}

std::vector<ASTNode>
ASTQuery::getModuleEntities(std::shared_ptr<DeclarationNode> moduleDecl) {
  std::vector<ASTNode> blocks;
  if (!moduleDecl)
    return blocks;

  ASTNode blocksNode = moduleDecl->getPropertyValue("entities");
  if (blocksNode) {
    if (blocksNode->getNodeType() == AST::Declaration ||
        blocksNode->getNodeType() == AST::ArrayDeclaration) {
      blocks.push_back(blocksNode);
    } else if (blocksNode->getNodeType() == AST::List) {
      for (const ASTNode &node : blocksNode->getChildren()) {
        if (node->getNodeType() == AST::Declaration ||
            node->getNodeType() == AST::ArrayDeclaration) {
          blocks.push_back(node);
        }
      }
    }
  }

  auto genVarProp = moduleDecl->getCompilerProperty("_generatorVar");
  if (genVarProp && genVarProp->getNodeType() == AST::String) {
    std::string genVarName =
        std::static_pointer_cast<ValueNode>(genVarProp)->getStringValue();
    std::string filename = moduleDecl->getFilename();
    int line = moduleDecl->getLine();
    int column = moduleDecl->getColumn();
    auto genDecl = std::make_shared<DeclarationNode>(
        genVarName, "signal", nullptr, filename.c_str(), line, column);
    moduleDecl->copyLocationTo(genDecl);
    auto entityType = std::make_shared<EntityNode>(DataTypes::Int, filename.c_str(), line, column);
    moduleDecl->copyLocationTo(entityType);
    auto propNode = std::make_shared<PropertyNode>("type", entityType, filename.c_str(), line, column);
    moduleDecl->copyLocationTo(propNode);
    genDecl->addProperty(propNode);
    blocks.push_back(genDecl);
  }

  return blocks;
}

std::vector<ASTNode>
ASTQuery::getCallableMembers(std::shared_ptr<DeclarationNode> callableDecl) {
  std::vector<ASTNode> members = getModuleEntities(callableDecl);
  if (!callableDecl) {
    return members;
  }
  if (ASTNode ports = callableDecl->getPropertyValue("ports")) {
    for (const ASTNode &port : ports->getChildren()) {
      members.push_back(port);
    }
  }
  return members;
}

std::vector<ASTNode>
ASTQuery::getStateMachineEntities(std::shared_ptr<DeclarationNode> stateDecl) {
  std::vector<ASTNode> blocks;

  auto addPropBlocks = [&](const std::string &propName) {
    ASTNode propNode = stateDecl->getPropertyValue(propName);
    if (propNode) {
      if (propNode->getNodeType() == AST::Declaration ||
          propNode->getNodeType() == AST::ArrayDeclaration) {
        blocks.push_back(propNode);
      } else if (propNode->getNodeType() == AST::List) {
        for (const ASTNode &node : propNode->getChildren()) {
          if (node->getNodeType() == AST::Declaration ||
              node->getNodeType() == AST::ArrayDeclaration) {
            blocks.push_back(node);
          }
        }
      }
    }
  };

  addPropBlocks("entities");
  addPropBlocks("states");
  addPropBlocks("transitions");

  return blocks;
}

std::shared_ptr<DeclarationNode>
ASTQuery::getModuleMainOutputPort(std::shared_ptr<DeclarationNode> moduleDecl) {
  ListNode *ports =
      static_cast<ListNode *>(moduleDecl->getPropertyValue("ports").get());
  if (ports) {
    if (ports->getNodeType() == AST::List) {
      for (const ASTNode &port : ports->getChildren()) {
        std::shared_ptr<DeclarationNode> portBlock =
            std::static_pointer_cast<DeclarationNode>(port);
        if (portBlock->getEntityType() == "mainOutputPort") {
          return portBlock;
        }
      }
    } else if (ports->getNodeType() == AST::None) {
      // If port list is None, then ignore
    } else {
      LOG_ERROR() << moduleDecl->getName()
                << ": ports must be a list or none" << std::endl;
    }
  }
  return nullptr;
}

std::shared_ptr<DeclarationNode>
ASTQuery::getModuleMainInputPort(std::shared_ptr<DeclarationNode> moduleDecl) {
  ListNode *ports =
      static_cast<ListNode *>(moduleDecl->getPropertyValue("ports").get());
  if (ports) {
    if (ports->getNodeType() == AST::List) {
      for (const ASTNode &port : ports->getChildren()) {
        std::shared_ptr<DeclarationNode> portBlock =
            std::static_pointer_cast<DeclarationNode>(port);
        if (portBlock->getEntityType() == "mainInputPort") {
          return portBlock;
        }
      }
    } else if (ports->getNodeType() == AST::None) {
      // If port list is None, then ignore
    } else {
      LOG_ERROR() << moduleDecl->getName()
                << ": ports must be a list or none" << std::endl;
    }
  }
  return nullptr;
}

std::vector<std::shared_ptr<DeclarationNode>>
strd::ASTQuery::getModulePropertyOutputPorts(
    std::shared_ptr<DeclarationNode> moduleDecl) {
  std::vector<std::shared_ptr<DeclarationNode>> portBlocks;
  ListNode *ports =
      static_cast<ListNode *>(moduleDecl->getPropertyValue("ports").get());
  if (ports) {
    if (ports->getNodeType() == AST::List) {
      for (const ASTNode &port : ports->getChildren()) {
        std::shared_ptr<DeclarationNode> portBlock =
            std::static_pointer_cast<DeclarationNode>(port);
        if (portBlock->getEntityType() == "propertyOutputPort" ||
            portBlock->getEntityType() == "secondaryOutputPort") {
          portBlocks.push_back(portBlock);
        }
      }
    } else if (ports->getNodeType() == AST::None) {
      // If port list is None, then ignore
    } else {
      LOG_ERROR() << moduleDecl->getName()
                << ": ports must be a list or none" << std::endl;
    }
  }
  return portBlocks;
}

std::vector<std::shared_ptr<DeclarationNode>>
strd::ASTQuery::getModulePropertyInputPorts(
    std::shared_ptr<DeclarationNode> moduleDecl) {
  std::vector<std::shared_ptr<DeclarationNode>> portBlocks;
  ListNode *ports =
      static_cast<ListNode *>(moduleDecl->getPropertyValue("ports").get());
  if (ports) {
    if (ports->getNodeType() == AST::List) {
      for (const ASTNode &port : ports->getChildren()) {
        std::shared_ptr<DeclarationNode> portBlock =
            std::static_pointer_cast<DeclarationNode>(port);
        if (portBlock->getEntityType() == "propertyInputPort" ||
            portBlock->getEntityType() == "secondaryInputPort") {
          portBlocks.push_back(portBlock);
        }
      }
    } else if (ports->getNodeType() == AST::None) {
      // If port list is None, then ignore
    } else {
      LOG_ERROR() << moduleDecl->getName()
                << ": ports must be a list or none" << std::endl;
    }
  }
  return portBlocks;
}

std::shared_ptr<DeclarationNode>
ASTQuery::getModulePort(std::shared_ptr<DeclarationNode> moduleDecl,
                        std::string name) {
  ListNode *ports =
      static_cast<ListNode *>(moduleDecl->getPropertyValue("ports").get());
  if (ports->getNodeType() == AST::List) {
    for (const ASTNode &port : ports->getChildren()) {
      std::shared_ptr<DeclarationNode> portBlock =
          std::static_pointer_cast<DeclarationNode>(port);
      if (portBlock->getName() == name) {
        if (portBlock->getEntityType() == "mainInputPort" ||
            portBlock->getEntityType() == "mainOutputPort" ||
            portBlock->getEntityType() == "propertyInputPort" ||
            portBlock->getEntityType() == "propertyOutputPort") {
          return portBlock;
        } else {
          LOG_WARNING() << moduleDecl->getName() << ": " << name
                        << " is a " << portBlock->getEntityType()
                        << ", not a port"
                      << std::endl;
        }
      }
    }
  } else if (ports->getNodeType() == AST::None) {
    // If port list is None, then ignore
  } else {
    LOG_ERROR() << moduleDecl->getName()
                << ": ports must be a list or none" << std::endl;
  }
  return nullptr;
}

std::vector<std::string>
ASTQuery::getModulePortNames(std::shared_ptr<DeclarationNode> entityDeclaration,
                             const ScopeStack &scope, ASTNode tree) {
  std::vector<std::string> portNames;
  if (!entityDeclaration)
    return portNames;

  auto typeDecl = ASTQuery::findTypeDeclaration(entityDeclaration, scope, tree);
  if (!typeDecl) {
    typeDecl = ASTQuery::findTypeDeclarationByName(
        entityDeclaration->getEntityType(), scope, tree);
  }
  bool isCodeGen = isCodeGenerator(typeDecl, scope, tree) ||
                   isCodeGenerator(entityDeclaration, scope, tree);

  if (isCodeGen || entityDeclaration->getEntityType() == "platformModule") {
    auto portsList = std::static_pointer_cast<ListNode>(
        entityDeclaration->getPropertyValue("ports"));
    if (portsList && portsList->getNodeType() == AST::List) {
      for (const ASTNode &portDeclaration : portsList->getChildren()) {
        if (portDeclaration->getNodeType() == AST::Declaration) {
          auto port =
              std::static_pointer_cast<DeclarationNode>(portDeclaration);
          ASTNode nameProperty = port->getPropertyValue("name");
          if (nameProperty) {
            assert(nameProperty->getNodeType() == AST::String);
            if (nameProperty->getNodeType() == AST::String) {
              portNames.push_back(static_cast<ValueNode *>(nameProperty.get())
                                      ->getStringValue());
            }
          }
        }
      }
    }
  }
  return portNames;
}

ASTNode ASTQuery::getMemberFromArrayConst(
    std::shared_ptr<DeclarationNode> entityDecl, int index, ASTNode tree,
    ScopeStack scopeStack, std::vector<LangError> *errors) {
  ASTNode out = nullptr;
  if (entityDecl) {
    auto ports = entityDecl->getProperties();
    for (const std::shared_ptr<PropertyNode> &port : ports) {
      if (port->getName() == "value" || port->getName() == "default") {
        ASTNode value = port->getValue();
        if (value && value->getNodeType() == AST::List) {
          auto listNode = static_cast<ListNode *>(value.get());
          if (index >= 0 && index < (int)listNode->getChildren().size()) {
            return listNode->getChildren()[index];
          } else if (index >= 1 &&
                     index <= (int)listNode->getChildren().size()) {
            return listNode->getChildren()[index - 1];
          }
          return nullptr;
        } else if (value && value->getNodeType() == AST::Array) {
          auto decl = ASTQuery::findDeclarationForNode(entityDecl, scopeStack, tree);
          auto indexList = std::static_pointer_cast<ArrayNode>(value);
          if (indexList->getChildren().size() == 1) {
            auto previousErrors = errors ? errors->size() : 0;
            auto indexVal = ASTFunctions::evaluateConstInteger(
                indexList->getChildren()[0], scopeStack, tree, errors);
            if (!errors || previousErrors == errors->size()) {
              return getMemberFromArrayConst(decl, indexVal, tree, scopeStack,
                                             errors);
            }
          }
        }
      }
    }
  }
  return out;
}

ASTNode ASTQuery::getValueFromConstEntity(DeclarationNode *entityDecl) {
  ASTNode out = nullptr;
  if (entityDecl->getEntityType() == "constant") {
    auto ports = entityDecl->getProperties();
    for (const std::shared_ptr<PropertyNode> &port : ports) {
      if (port->getName() == "value") {
        return port->getValue();
      }
    }
  } else {
    // Should something else be done?
  }
  return out;
}

ASTNode ASTQuery::getMemberFromList(ListNode *node, int index,
                                    std::vector<LangError> *errors) {
  if (index < 1 || index > (int)node->getChildren().size()) {
    LangError error;
    error.type = LangError::ArrayIndexOutOfBounds;
    node->copyLocationTo(error);
    error.errorTokens.push_back(std::to_string(index));
    errors->push_back(error);
    return nullptr;
  }
  return node->getChildren()[index - 1];
}

std::shared_ptr<PropertyNode> ASTQuery::findPropertyByName(
    std::vector<std::shared_ptr<PropertyNode>> properties,
    std::string propertyName) {
  for (auto property : properties) {
    if (property->getName() == propertyName) {
      return property;
    }
  }
  std::string alias;
  if (propertyName == "entities") {
    alias = "entities";
  } else if (propertyName == "entities") {
    alias = "entities";
  } else if (propertyName == "entity") {
    alias = "entity";
  } else if (propertyName == "entity") {
    alias = "entity";
  }
  if (!alias.empty()) {
    for (auto property : properties) {
      if (property->getName() == alias) {
        return property;
      }
    }
  }
  return nullptr;
}

namespace {
bool nodeContainsPosition(const ASTNode &node, int line, int column) {
  if (!node) {
    return false;
  }
  int startLine = node->getLine();
  if (startLine <= 0) {
    return false;
  }
  int endLine = node->getEndLine();
  if (endLine <= 0) {
    if (line != startLine) {
      return false;
    }
    int startCol = node->getColumn();
    return startCol <= 0 || column >= startCol;
  }
  if (line < startLine || line > endLine) {
    return false;
  }
  if (line == startLine) {
    int startCol = node->getColumn();
    if (startCol > 0 && column < startCol) {
      return false;
    }
  }
  if (line == endLine) {
    int endCol = node->getEndColumn();
    if (endCol > 0 && column > endCol) {
      return false;
    }
  }
  return true;
}
} // namespace

ASTNode ASTQuery::findNodeAt(ASTNode tree, int line, int column) {
  if (!tree) {
    return nullptr;
  }
  if (tree->getLine() > 0 && !nodeContainsPosition(tree, line, column)) {
    return nullptr;
  }

  // Check children for a tighter match
  for (const auto &child : tree->getChildren()) {
    if (nodeContainsPosition(child, line, column)) {
      auto deeper = findNodeAt(child, line, column);
      if (deeper) {
        return deeper;
      }
      return child;
    }
  }

  // If this node is a DeclarationNode, also check its properties
  if (tree->getNodeType() == AST::Declaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(tree);
    for (const auto &prop : decl->getProperties()) {
      if (nodeContainsPosition(prop, line, column)) {
        auto deeper = findNodeAt(prop, line, column);
        if (deeper) {
          return deeper;
        }
        return prop;
      }
    }
  }

  return (tree->getLine() > 0) ? tree : nullptr;
}

ScopeStack ASTQuery::getEnclosingScopeAt(ASTNode tree, int line, int column) {
  ScopeStack scope;
  if (!tree) {
    return scope;
  }
  scope.push_back({nullptr, tree->getChildren()});

  std::function<void(const ASTNode &)> traverse = [&](const ASTNode &node) {
    if (!node) {
      return;
    }
    for (const auto &child : node->getChildren()) {
      if (child && child->getNodeType() == AST::Declaration &&
          nodeContainsPosition(child, line, column)) {
        auto decl = std::static_pointer_cast<DeclarationNode>(child);
        auto blocks = decl->getPropertyValue("entities");
        if (blocks && blocks->getNodeType() == AST::List) {
          scope.push_back({decl, blocks->getChildren()});
        } else {
          scope.push_back({decl, decl->getChildren()});
        }
        traverse(child);
        break;
      }
    }
  };

  traverse(tree);
  return scope;
}

std::vector<std::shared_ptr<DeclarationNode>>
ASTQuery::getAllAllowedProperties(std::shared_ptr<DeclarationNode> entityOrTypeDecl,
                                  const ScopeStack &scope, ASTNode tree) {
  std::vector<std::shared_ptr<DeclarationNode>> result;
  if (!entityOrTypeDecl) {
    return result;
  }
  std::shared_ptr<DeclarationNode> typeDecl = entityOrTypeDecl;
  if (entityOrTypeDecl->getEntityType() != "type") {
    typeDecl = findTypeDeclaration(entityOrTypeDecl, scope, tree);
  }
  if (!typeDecl) {
    return result;
  }
  auto ports = getPortsForTypeEntity(typeDecl, scope, tree);
  for (const auto &p : ports) {
    if (p && p->getNodeType() == AST::Declaration) {
      result.push_back(std::static_pointer_cast<DeclarationNode>(p));
    }
  }
  return result;
}

std::shared_ptr<DeclarationNode>
ASTQuery::findPropertyDeclaration(std::shared_ptr<DeclarationNode> entityOrTypeDecl,
                                  const std::string &propertyName,
                                  const ScopeStack &scope, ASTNode tree) {
  auto allProps = getAllAllowedProperties(entityOrTypeDecl, scope, tree);
  for (const auto &propDecl : allProps) {
    auto nameProp = propDecl->getPropertyValue("name");
    if (nameProp && nameProp->getNodeType() == AST::String) {
      if (std::static_pointer_cast<ValueNode>(nameProp)->getStringValue() ==
          propertyName) {
        return propDecl;
      }
    }
  }
  return nullptr;
}

bool ASTQuery::isCodeGenerator(std::shared_ptr<DeclarationNode> typeDecl,
                               const ScopeStack &scope, ASTNode tree) {
  if (typeDecl) {
    auto cached = typeDecl->getCompilerProperty("_cache_isCodeGenerator");
    if (cached && cached->getNodeType() == AST::Switch) {
      return std::static_pointer_cast<ValueNode>(cached)->getSwitchValue();
    }
    auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
    for (const auto &inheritsNode : inheritsNodes) {
      if (inheritsNode->getName() == "_CodeGenerator") {
        typeDecl->setCompilerProperty(
            "_cache_isCodeGenerator",
            std::make_shared<ValueNode>(true, __FILE__, __LINE__));
        return true;
      }
    }
    typeDecl->setCompilerProperty(
        "_cache_isCodeGenerator",
        std::make_shared<ValueNode>(false, __FILE__, __LINE__));
  }
  return false;
}

bool ASTQuery::isConstant(std::shared_ptr<DeclarationNode> decl,
                          const ScopeStack &scope, ASTNode tree) {
  if (decl) {
    if (decl->getEntityType() == "constant") {
      return true;
    } else if (decl->getEntityType() != "type") {
      auto typeDecl = findTypeDeclaration(decl, scope, tree);
      if (typeDecl) {
        auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
        for (const auto &inheritsNode : inheritsNodes) {
          if (inheritsNode->getName() == "_Constant" ||
              inheritsNode->getEntityType() == "constant") {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool ASTQuery::isDomainMember(std::shared_ptr<DeclarationNode> typeDecl,
                              const ScopeStack &scope, ASTNode tree) {
  if (typeDecl) {
    auto cached = typeDecl->getCompilerProperty("_cache_isDomainMember");
    if (cached && cached->getNodeType() == AST::Switch) {
      return std::static_pointer_cast<ValueNode>(cached)->getSwitchValue();
    }
    auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
    for (const auto &inheritsNode : inheritsNodes) {
      if (inheritsNode->getName() == "_DomainMember") {
        typeDecl->setCompilerProperty(
            "_cache_isDomainMember",
            std::make_shared<ValueNode>(true, __FILE__, __LINE__));
        return true;
      }
    }
    typeDecl->setCompilerProperty(
        "_cache_isDomainMember",
        std::make_shared<ValueNode>(false, __FILE__, __LINE__));
  }
  return false;
}

bool ASTQuery::isCallable(std::shared_ptr<DeclarationNode> typeDecl,
                          const ScopeStack &scope, ASTNode tree) {
  if (typeDecl) {
    auto cached = typeDecl->getCompilerProperty("_cache_isCallable");
    if (cached && cached->getNodeType() == AST::Switch) {
      return std::static_pointer_cast<ValueNode>(cached)->getSwitchValue();
    }
    auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
    for (const auto &inheritsNode : inheritsNodes) {
      if (inheritsNode->getName() == "_Callable") {
        typeDecl->setCompilerProperty(
            "_cache_isCallable",
            std::make_shared<ValueNode>(true, __FILE__, __LINE__));
        return true;
      }
    }
    typeDecl->setCompilerProperty(
        "_cache_isCallable",
        std::make_shared<ValueNode>(false, __FILE__, __LINE__));
  }
  return false;
}

bool ASTQuery::isStronglyTyped(std::shared_ptr<DeclarationNode> typeDecl,
                               const ScopeStack &scope, ASTNode tree) {
  if (!typeDecl)
    return false;

  std::string objType = typeDecl->getEntityType();
  if (objType == "platformModule" || objType == "external") {
    auto inputs = typeDecl->getPropertyValue("inputs");
    auto outputs = typeDecl->getPropertyValue("outputs");
    return inputs != nullptr && outputs != nullptr;
  }

  // For standard modules, check all entities/blocks.
  auto blocksList = typeDecl->getPropertyValue("entities");
  if (blocksList && blocksList->getNodeType() == AST::List) {
    for (const auto &blockNode : blocksList->getChildren()) {
      auto entityDecl = std::static_pointer_cast<DeclarationNode>(blockNode);
      if (entityDecl && entityDecl->getEntityType() == "signal") {
        // Ports declare no type. Blocks typed from a port (Port.type) are
        // generic, as their type depends on the connection.
        auto typeNode = entityDecl->getPropertyValue("type");
        if (!typeNode || typeNode->getNodeType() == AST::None ||
            typeNode->getNodeType() == AST::MemberAccess) {
          return false;
        }
      }
    }
  }

  return true;
}

bool ASTQuery::isInputPort(std::shared_ptr<DeclarationNode> entityDecl,
                           std::shared_ptr<DeclarationNode> funcDecl,
                           const ScopeStack &scope, ASTNode tree) {
  if (!entityDecl || !funcDecl)
    return false;
  auto mainInputPort = ASTQuery::getModuleMainInputPort(funcDecl);
  if (mainInputPort) {
    auto mainInputEntityNode = mainInputPort->getPropertyValue("entity");
    if (mainInputEntityNode &&
        mainInputEntityNode->getNodeType() == AST::Entity) {
      if (std::static_pointer_cast<EntityNode>(mainInputEntityNode)
              ->getName() == entityDecl->getName()) {
        return true;
      }
    }
  }

  auto propertyInputPorts = ASTQuery::getModulePropertyInputPorts(funcDecl);
  for (const auto &port : propertyInputPorts) {
    auto propertyInputEntityNode = port->getPropertyValue("entity");
    if (propertyInputEntityNode &&
        propertyInputEntityNode->getNodeType() == AST::Entity) {
      if (std::static_pointer_cast<EntityNode>(propertyInputEntityNode)
              ->getName() == entityDecl->getName()) {
        return true;
      }
    }
  }
  return false;
}

bool ASTQuery::isOutputPort(std::shared_ptr<DeclarationNode> entityDecl,
                            std::shared_ptr<DeclarationNode> funcDecl,
                            const ScopeStack &scope, ASTNode tree) {
  if (!entityDecl || !funcDecl)
    return false;
  auto mainOutputPort = ASTQuery::getModuleMainOutputPort(funcDecl);
  if (mainOutputPort) {
    auto mainOutputEntityNode = mainOutputPort->getPropertyValue("entity");
    if (mainOutputEntityNode &&
        mainOutputEntityNode->getNodeType() == AST::Entity) {
      if (std::static_pointer_cast<EntityNode>(mainOutputEntityNode)
              ->getName() == entityDecl->getName()) {
        return true;
      }
    }
  }

  auto propertyOutputPorts = ASTQuery::getModulePropertyOutputPorts(funcDecl);
  for (const auto &port : propertyOutputPorts) {
    auto propertyOutputEntityNode = port->getPropertyValue("entity");
    if (propertyOutputEntityNode &&
        propertyOutputEntityNode->getNodeType() == AST::Entity) {
      if (std::static_pointer_cast<EntityNode>(propertyOutputEntityNode)
              ->getName() == entityDecl->getName()) {
        return true;
      }
    }
  }
  return false;
}

bool ASTQuery::isPortEntity(std::shared_ptr<DeclarationNode> entityDecl,
                            std::shared_ptr<DeclarationNode> funcDecl,
                            const ScopeStack &scope, ASTNode tree) {
  return isInputPort(entityDecl, funcDecl, scope, tree) ||
         isOutputPort(entityDecl, funcDecl, scope, tree);
}

bool ASTQuery::isStatelessGenerator(std::shared_ptr<DeclarationNode> typeDecl,
                                    const ScopeStack &scope, ASTNode tree) {
  if (typeDecl && typeDecl->getEntityType() == "type") {
    if (typeDecl->getName() == "_Loop" || typeDecl->getName() == "_Reaction") {
      return isCodeGenerator(typeDecl, scope, tree);
    }
    auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
    for (const auto &inheritsNode : inheritsNodes) {
      if (inheritsNode->getName() == "_Reaction" ||
          inheritsNode->getName() == "_Loop") {
        return isCodeGenerator(typeDecl, scope, tree);
      }
    }
  }
  return false;
}

bool ASTQuery::isStateNode(std::shared_ptr<DeclarationNode> typeDecl,
                           const ScopeStack &scope, ASTNode tree) {
  if (!typeDecl)
    return false;

  if (typeDecl->getEntityType() == "state" ||
      typeDecl->getName() == "_StateType") {
    return true;
  }

  std::shared_ptr<DeclarationNode> schemaDecl = typeDecl;
  if (typeDecl->getEntityType() != "type") {
    schemaDecl = ASTQuery::findTypeDeclaration(typeDecl, scope, tree);
  }

  if (schemaDecl) {
    if (schemaDecl->getName() == "_StateType")
      return true;
    auto inherited = getInheritedTypes(schemaDecl, scope, tree);
    for (const auto &parent : inherited) {
      if (parent->getName() == "_StateType") {
        return true;
      }
    }
  }
  return false;
}

bool ASTQuery::isTransitionNode(std::shared_ptr<DeclarationNode> typeDecl,
                                const ScopeStack &scope, ASTNode tree) {
  if (!typeDecl)
    return false;

  if (typeDecl->getEntityType() == "transition" ||
      typeDecl->getName() == "_TransitionType") {
    return true;
  }

  std::shared_ptr<DeclarationNode> schemaDecl = typeDecl;
  if (typeDecl->getEntityType() != "type") {
    schemaDecl = ASTQuery::findTypeDeclaration(typeDecl, scope, tree);
  }

  if (schemaDecl) {
    if (schemaDecl->getName() == "_TransitionType")
      return true;
    auto inherited = getInheritedTypes(schemaDecl, scope, tree);
    for (const auto &parent : inherited) {
      if (parent->getName() == "_TransitionType") {
        return true;
      }
    }
  }
  return false;
}

bool ASTQuery::isDomainDefinition(std::shared_ptr<DeclarationNode> typeDecl,
                                  const ScopeStack &scope, ASTNode tree) {
  if (typeDecl && typeDecl->getEntityType() == "type") {
    if (typeDecl->getName() == "_DomainDefinition") {
      return true;
    }
    auto inheritsNodes = ASTQuery::getInheritedTypes(typeDecl, scope, tree);
    for (const auto &inheritsNode : inheritsNodes) {
      if (inheritsNode->getName() == "_DomainDefinition") {
        return true;
      }
    }
  }
  return false;
}

bool ASTQuery::isModuleNode(ASTNode node, const ScopeStack &scope,
                            ASTNode tree) {
  if (!node) {
    return false;
  }
  if (node->getNodeType() == AST::Declaration ||
      node->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    return decl->getEntityType() == "module";
  }
  if (tree) {
    auto decl = ASTQuery::findDeclarationForNode(node, scope, tree);
    if (decl) {
      return decl->getEntityType() == "module";
    }
  }
  return false;
}

std::shared_ptr<DeclarationNode>
ASTQuery::findDeclarationForNode(ASTNode node, const ScopeStack &scopeStack,
                                 ASTNode tree, std::string framework) {
  if (!node) {
    return nullptr;
  }
  return findDeclarationByName(
      getNodeName(node), node->isRootQualified() ? ScopeStack{} : scopeStack,
      tree, node->getNamespaceList(), framework);
}

std::vector<std::shared_ptr<DeclarationNode>>
ASTQuery::findAllDeclarationsForNode(ASTNode node, const ScopeStack &scopeStack,
                                     ASTNode tree,
                                     std::string currentFramework) {
  if (!node) {
    return {};
  }
  return findAllDeclarations(
      getNodeName(node), node->isRootQualified() ? ScopeStack{} : scopeStack,
      tree, node->getNamespaceList(), currentFramework);
}

bool ASTQuery::namespaceMatch(std::vector<std::string> scopeList,
                              std::shared_ptr<DeclarationNode> decl,
                              std::string currentFramework) {
  if (scopeList.size() == 1 && scopeList[0].size() == 0) {
    scopeList.clear();
  }
  auto declScopesNode = decl->getCompilerProperty("namespaceTree");

  std::string framework = frameworkOf(decl);
  std::vector<std::string> namespaceTree;
  // Add import namespaces
  if (declScopesNode) {
    for (const auto &node : declScopesNode->getChildren()) {
      assert(node->getNodeType() == AST::String);

      namespaceTree.push_back(
          std::static_pointer_cast<ValueNode>(node)->getStringValue());
    }
  }
  // Remove namespace if calling from within the same framework
  if (framework == currentFramework && namespaceTree.size() > 0 &&
      namespaceTree.at(0) == currentFramework) {
    namespaceTree.erase(namespaceTree.begin());
  }
  // From outside its framework, a declaration is qualified by it
  if (framework.size() > 0 && framework != currentFramework) {
    if (namespaceTree.size() == 0 || framework != namespaceTree.at(0)) {
      namespaceTree.insert(namespaceTree.begin(), framework);
    }
  }
  if (namespaceTree.size() != scopeList.size()) {
    return false;
  }

  for (size_t i = 0; i < namespaceTree.size(); i++) {
    if (namespaceTree[i] != scopeList[i]) {
      return false;
    }
  }

  return true;
}

std::shared_ptr<DeclarationNode> ASTQuery::findDeclarationByName(
    std::string objectName, const ScopeStack &scopeStack, ASTNode tree,
    std::vector<std::string> namespaces, std::string framework) {
  std::vector<std::string> scopesList = namespaces;
  objectName = splitQualifiedName(objectName, scopesList);

  // Scopes innermost first, then the tree. In the tree, a lookup inside a
  // framework only finds that framework's declarations.
  auto searchScopesAndTree = [&](bool matchAnyAtIfUnspecified)
      -> std::shared_ptr<DeclarationNode> {
    auto matches = [&](const ASTNode &node) {
      return isDeclaration(node) &&
             declMatchesNameAndAt(
                 objectName, std::static_pointer_cast<DeclarationNode>(node),
                 matchAnyAtIfUnspecified) &&
             ASTQuery::namespaceMatch(
                 scopesList, std::static_pointer_cast<DeclarationNode>(node),
                 framework);
    };
    for (auto subScopeIt = scopeStack.rbegin(); subScopeIt != scopeStack.rend();
         subScopeIt++) {
      for (const ASTNode &scopeNode : subScopeIt->second) {
        if (matches(scopeNode)) {
          return std::static_pointer_cast<DeclarationNode>(scopeNode);
        }
      }
    }
    if (tree) {
      const auto &children = tree->getChildren();
      for (uint32_t i : declarationsNamed(tree, objectName)) {
        const ASTNode &node = children[i];
        if (matches(node) &&
            (framework.empty() || frameworkOf(node) == framework)) {
          return std::static_pointer_cast<DeclarationNode>(node);
        }
      }
    }
    return nullptr;
  };

  auto decl = searchScopesAndTree(false);
  if (!decl && objectName.find('@') == std::string::npos) {
    decl = searchScopesAndTree(true);
  }
  if (!decl && framework.size() > 0) {
    // If not found try to find in root namespace, keeping the qualifier
    // (objectName has had it split off into scopesList)
    return findDeclarationByName(objectName, scopeStack, tree, scopesList);
  }
  return decl;
}

// ---------------------------------------------------------------------------
// DataTypes

const std::string DataTypes::Real = "Real";
const std::string DataTypes::Int = "Int";
const std::string DataTypes::UInt = "UInt";
const std::string DataTypes::Size = "Size";
const std::string DataTypes::Switch = "Switch";
const std::string DataTypes::String = "String";

bool DataTypes::isDataTypeName(const std::string &name) {
  return !name.empty() && name[0] != '_';
}

DataTypes::Info DataTypes::builtin(const std::string &name) {
  struct Builtin {
    const char *canonical;
    Kind kind;
    int bits;
    bool isSigned;
  };
  static const std::map<std::string, Builtin> builtins = {
      {"Int8", {"Int8", Kind::Integer, 8, true}},
      {"Int16", {"Int16", Kind::Integer, 16, true}},
      {"Int32", {"Int32", Kind::Integer, 32, true}},
      {"Int64", {"Int64", Kind::Integer, 64, true}},
      {"UInt8", {"UInt8", Kind::Integer, 8, false}},
      {"UInt16", {"UInt16", Kind::Integer, 16, false}},
      {"UInt32", {"UInt32", Kind::Integer, 32, false}},
      {"UInt64", {"UInt64", Kind::Integer, 64, false}},
      {"Float32", {"Float32", Kind::Float, 32, true}},
      {"Float64", {"Float64", Kind::Float, 64, true}},
      {"Switch", {"Switch", Kind::Switch, 1, false}},
      {"String", {"String", Kind::String, 0, false}},
      {"Int", {"Int32", Kind::Integer, 32, true}},
      {"UInt", {"UInt32", Kind::Integer, 32, false}},
      {"Real", {"Float64", Kind::Float, 64, true}},
      {"Size", {"UInt64", Kind::Integer, 64, false}},
  };
  Info info;
  info.name = name;
  auto it = builtins.find(name);
  if (it != builtins.end()) {
    info.canonical = it->second.canonical;
    info.kind = it->second.kind;
    info.bits = it->second.bits;
    info.isSigned = it->second.isSigned;
  }
  return info;
}

std::shared_ptr<DeclarationNode>
DataTypes::findDeclaration(const std::string &name, ASTNode tree,
                           const std::string &currentFramework) {
  if (!tree) {
    return nullptr;
  }
  // Framework data types overlay the dummy ones in the library, which have no
  // framework.
  std::shared_ptr<DeclarationNode> frameworkType;
  std::shared_ptr<DeclarationNode> libraryType;
  for (const ASTNode &node : tree->getChildren()) {
    if (node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if ((decl->getEntityType() != "frameworkDataType" &&
         decl->getEntityType() != "alias") ||
        decl->getName() != name) {
      continue;
    }
    std::string framework;
    auto frameworkNode = decl->getCompilerProperty("framework");
    if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
      framework =
          std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
    }
    if (framework.empty()) {
      if (!libraryType) {
        libraryType = decl;
      }
    } else if (framework == currentFramework) {
      return decl;
    } else if (!frameworkType) {
      frameworkType = decl;
    }
  }
  return frameworkType ? frameworkType : libraryType;
}

DataTypes::Info DataTypes::resolve(const std::string &name, ASTNode tree,
                                   const std::string &currentFramework) {
  Info info;
  info.name = name;
  std::string current = name;
  std::set<std::string> visited;
  while (true) {
    auto decl = findDeclaration(current, tree, currentFramework);
    if (!decl) {
      auto fallback = builtin(current);
      fallback.name = name;
      return fallback;
    }
    if (!visited.insert(current).second) {
      return info; // Alias cycle. ASTValidation reports it.
    }
    if (decl->getEntityType() == "alias") {
      auto entity = decl->getPropertyValue("entity");
      if (!entity || entity->getNodeType() != AST::Entity) {
        return info; // Not an alias of a data type
      }
      current = ASTQuery::getNodeName(entity);
      continue;
    }
    auto kindNode = decl->getPropertyValue("kind");
    if (!kindNode || kindNode->getNodeType() != AST::String) {
      // Library dummies have no kind. Use the builtin description.
      auto fallback = builtin(current);
      fallback.name = name;
      return fallback;
    }
    auto kind = std::static_pointer_cast<ValueNode>(kindNode)->getStringValue();
    info.canonical = current;
    if (kind == "integer") {
      info.kind = Kind::Integer;
    } else if (kind == "float") {
      info.kind = Kind::Float;
    } else if (kind == "switch") {
      info.kind = Kind::Switch;
      info.bits = 1;
    } else if (kind == "string") {
      info.kind = Kind::String;
    }
    auto bitsNode = decl->getPropertyValue("bits");
    if (bitsNode && bitsNode->getNodeType() == AST::Int) {
      info.bits = static_cast<int>(
          std::static_pointer_cast<ValueNode>(bitsNode)->getIntValue());
    }
    // The name sets the sign: UInt8..UInt64 are unsigned
    if (info.kind == Kind::Integer) {
      info.isSigned = current.rfind("UInt", 0) != 0;
    }
    if (info.kind == Kind::Switch || info.kind == Kind::String) {
      info.isSigned = false;
    }
    return info;
  }
}

std::string DataTypes::fixedTypeName(Kind kind, int bits, bool isSigned) {
  if (kind == Kind::Float) {
    return "Float" + std::to_string(bits);
  }
  if (kind == Kind::Integer) {
    return (isSigned ? "Int" : "UInt") + std::to_string(bits);
  }
  return std::string();
}

std::string DataTypes::promote(const std::string &a, const std::string &b,
                               ASTNode tree) {
  if (a == b) {
    return a;
  }
  auto infoA = resolve(a, tree);
  auto infoB = resolve(b, tree);
  if (!infoA.isNumeric() || !infoB.isNumeric()) {
    return std::string();
  }
  if (infoA.canonical == infoB.canonical) {
    return a;
  }
  if (infoA.isFloat() != infoB.isFloat()) {
    return infoA.isFloat() ? a : b;
  }
  if (infoA.isFloat() || infoA.isSigned == infoB.isSigned) {
    if (infoA.bits == infoB.bits) {
      return a;
    }
    return infoA.bits > infoB.bits ? a : b;
  }
  // Signed and unsigned: a signed type that can hold the unsigned values
  const auto &signedInfo = infoA.isSigned ? infoA : infoB;
  const auto &unsignedInfo = infoA.isSigned ? infoB : infoA;
  if (signedInfo.bits > unsignedInfo.bits) {
    return infoA.isSigned ? a : b;
  }
  int bits = std::min(64, std::max(2 * unsignedInfo.bits, signedInfo.bits));
  return fixedTypeName(Kind::Integer, bits, true);
}

namespace {
// Integers up to this many bits convert to the float type exactly
int floatMantissaBits(int floatBits) { return floatBits == 32 ? 24 : 53; }
} // namespace

std::string DataTypes::conversionRisk(const std::string &from,
                                      const std::string &to, ASTNode tree) {
  auto infoFrom = resolve(from, tree);
  auto infoTo = resolve(to, tree);
  if (!infoFrom.isNumeric() || !infoTo.isNumeric() ||
      infoFrom.canonical == infoTo.canonical) {
    return std::string();
  }
  if (infoFrom.isFloat() && infoTo.isInteger()) {
    return "truncates the fractional part, and values outside the range of " +
           to + " overflow";
  }
  if (infoFrom.isFloat() && infoTo.isFloat()) {
    if (infoTo.bits < infoFrom.bits) {
      return "loses precision and range";
    }
    return std::string();
  }
  if (infoFrom.isInteger() && infoTo.isFloat()) {
    int valueBits = infoFrom.bits - (infoFrom.isSigned ? 1 : 0);
    if (valueBits > floatMantissaBits(infoTo.bits)) {
      return "rounds integers larger than 2^" +
             std::to_string(floatMantissaBits(infoTo.bits));
    }
    return std::string();
  }
  // Integer to integer
  if (infoFrom.isSigned && !infoTo.isSigned) {
    if (infoTo.bits < infoFrom.bits) {
      return "wraps negative values and values above the maximum of " + to;
    }
    return "wraps negative values";
  }
  if (!infoFrom.isSigned && infoTo.isSigned && infoTo.bits <= infoFrom.bits) {
    return "wraps values above the maximum of " + to + " to negative values";
  }
  if (infoTo.bits < infoFrom.bits) {
    return "wraps values outside the range of " + to;
  }
  return std::string();
}

std::string DataTypes::promotionRisk(const std::string &a,
                                     const std::string &b, ASTNode tree) {
  auto promoted = promote(a, b, tree);
  if (promoted.empty()) {
    return std::string();
  }
  for (const auto &operand : {a, b}) {
    auto risk = conversionRisk(operand, promoted, tree);
    if (!risk.empty()) {
      return "mixes " + a + " and " + b + ". It " + risk + " of the " +
             operand + " operand";
    }
  }
  return std::string();
}

bool DataTypes::implicitlyConvertible(const std::string &from,
                                      const std::string &to, ASTNode tree) {
  if (from == to) {
    return true;
  }
  auto infoFrom = resolve(from, tree);
  auto infoTo = resolve(to, tree);
  if (!infoFrom.valid() || !infoTo.valid()) {
    return false;
  }
  if (infoFrom.canonical == infoTo.canonical) {
    return true;
  }
  if (!infoFrom.isNumeric() || !infoTo.isNumeric()) {
    return false;
  }
  if (infoTo.isFloat()) {
    return infoFrom.isInteger() || infoTo.bits >= infoFrom.bits;
  }
  if (infoFrom.isFloat()) {
    return false;
  }
  if (infoFrom.isSigned && !infoTo.isSigned) {
    return false;
  }
  if (!infoFrom.isSigned && infoTo.isSigned) {
    return infoTo.bits > infoFrom.bits;
  }
  return infoTo.bits >= infoFrom.bits;
}

std::string DataTypes::literalType(const ValueNode &literal) {
  auto type = literal.getLiteralType();
  if (!type.empty()) {
    return type;
  }
  return literal.getNodeType() == AST::Real ? Real : Int;
}

bool DataTypes::literalFits(const ValueNode &literal, const Info &to) {
  if (to.isFloat()) {
    return true; // Literals are written for the type they go to
  }
  if (!to.isInteger()) {
    return false;
  }
  if (literal.getNodeType() == AST::Int && literal.hasUnsignedSuffix()) {
    auto value = static_cast<uint64_t>(literal.getIntValue());
    uint64_t maximum = to.isSigned      ? (uint64_t(1) << (to.bits - 1)) - 1
                       : to.bits == 64 ? UINT64_MAX
                                       : (uint64_t(1) << to.bits) - 1;
    return value <= maximum;
  }
  double real = literal.getNodeType() == AST::Int
                    ? static_cast<double>(literal.getIntValue())
                    : literal.getRealValue();
  if (literal.getNodeType() == AST::Real && real != std::trunc(real)) {
    return false;
  }
  double minimum = to.isSigned ? -std::ldexp(1.0, to.bits - 1) : 0.0;
  double maximum = to.isSigned ? std::ldexp(1.0, to.bits - 1) - 1
                               : std::ldexp(1.0, to.bits) - 1;
  return real >= minimum && real <= maximum;
}

std::string DataTypes::widenedType(const std::string &type,
                                   const std::string &destination,
                                   ASTNode tree) {
  auto info = resolve(type, tree);
  auto destinationInfo = resolve(destination, tree);
  if (!info.isNumeric() || !destinationInfo.isNumeric() ||
      info.canonical == destinationInfo.canonical) {
    return type;
  }
  if (info.isInteger() && destinationInfo.isFloat()) {
    return info.bits < 64 ? fixedTypeName(Kind::Integer, 64, true) : type;
  }
  if (implicitlyConvertible(type, destination, tree)) {
    return destination;
  }
  return type;
}

bool DataTypes::untypedLiteralTakes(const ValueNode &literal,
                                    const std::string &type, ASTNode tree) {
  if (!literal.getLiteralSuffix().empty() ||
      (literal.getNodeType() != AST::Int &&
       literal.getNodeType() != AST::Real)) {
    return false;
  }
  auto info = resolve(type, tree);
  if (literal.getNodeType() == AST::Real) {
    return info.isFloat();
  }
  return info.isNumeric() && literalFits(literal, info);
}


// Generic name, text, property, and traversal helpers -----------------------

std::string ASTQuery::getQualifiedName(const ASTNode &node) {
  if (!node) {
    return {};
  }
  std::string base = getNodeName(node);
  if (base.empty()) {
    return {};
  }
  std::string prefix;
  for (const auto &ns : node->getNamespaceList()) {
    if (!ns.empty()) {
      prefix += ns + "::";
    }
  }
  return prefix + base;
}

std::string ASTQuery::valueText(const ASTNode &node) {
  if (!node) {
    return {};
  }
  switch (node->getNodeType()) {
  case AST::String:
    return std::static_pointer_cast<ValueNode>(node)->getStringValue();
  case AST::Int:
  case AST::Real:
    return std::static_pointer_cast<ValueNode>(node)->toString();
  case AST::Switch:
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue() ? "on"
                                                                       : "off";
  case AST::Declaration:
  case AST::ArrayDeclaration:
    return std::static_pointer_cast<DeclarationNode>(node)->getName();
  case AST::Entity:
  case AST::Array:
  case AST::Function:
    return getNodeName(node);
  default:
    return {};
  }
}

std::string ASTQuery::stringProperty(const ASTNode &node,
                                     const std::string &name,
                                     const std::string &defaultValue) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return defaultValue;
  }
  auto prop = std::static_pointer_cast<DeclarationNode>(node)->getPropertyValue(
      name);
  auto text = valueText(prop);
  return text.empty() ? defaultValue : text;
}

std::optional<int64_t> ASTQuery::intProperty(const ASTNode &node,
                                             const std::string &name) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return std::nullopt;
  }
  auto prop = std::static_pointer_cast<DeclarationNode>(node)->getPropertyValue(
      name);
  if (prop && prop->getNodeType() == AST::Int) {
    return std::static_pointer_cast<ValueNode>(prop)->getIntValue();
  }
  return std::nullopt;
}

std::optional<bool> ASTQuery::switchProperty(const ASTNode &node,
                                             const std::string &name) {
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return std::nullopt;
  }
  auto prop = std::static_pointer_cast<DeclarationNode>(node)->getPropertyValue(
      name);
  if (prop && prop->getNodeType() == AST::Switch) {
    return std::static_pointer_cast<ValueNode>(prop)->getSwitchValue();
  }
  return std::nullopt;
}

std::vector<std::string> ASTQuery::nameListProperty(const ASTNode &node,
                                                    const std::string &name) {
  std::vector<std::string> names;
  if (!node || (node->getNodeType() != AST::Declaration &&
                node->getNodeType() != AST::ArrayDeclaration)) {
    return names;
  }
  auto value =
      std::static_pointer_cast<DeclarationNode>(node)->getPropertyValue(name);
  if (!value || value->getNodeType() == AST::None) {
    return names;
  }
  if (value->getNodeType() == AST::List) {
    for (const auto &item : value->getChildren()) {
      auto text = valueText(item);
      if (!text.empty()) {
        names.push_back(text);
      }
    }
  } else {
    auto text = valueText(value);
    if (!text.empty()) {
      names.push_back(text);
    }
  }
  return names;
}

std::shared_ptr<DeclarationNode>
ASTQuery::asAnonymousRecord(const ASTNode &node) {
  if (!node || node->getNodeType() != AST::Declaration) {
    return nullptr;
  }
  auto decl = std::static_pointer_cast<DeclarationNode>(node);
  const auto &name = decl->getName();
  // Anonymous records (untyped `{ ... }` or typed `gpioCapabilities { ... }`)
  // have an empty name or a synthesized `___Anonymous___<n>` name.
  if (name.empty() || name.rfind("___Anonymous___", 0) == 0) {
    return decl;
  }
  return nullptr;
}

ASTNode ASTQuery::recordValue(const ASTNode &record, const std::string &key) {
  auto decl = asAnonymousRecord(record);
  return decl ? decl->getPropertyValue(key) : nullptr;
}

std::vector<ASTNode>
ASTQuery::getStreamNodes(const std::shared_ptr<StreamNode> &stream) {
  std::vector<ASTNode> nodes;
  if (!stream) {
    return nodes;
  }
  StreamNodeIterator it(stream);
  while (it.hasNext()) {
    nodes.push_back(it.next());
  }
  return nodes;
}

void ASTQuery::forEachScopedNode(
    const ASTNode &root,
    const std::function<void(const ASTNode &, const ScopeStack &)> &fn,
    ScopeStack scope) {
  if (!root || !fn) {
    return;
  }
  auto visitDecl = [&](const std::shared_ptr<DeclarationNode> &decl,
                       auto &selfRef) -> void {
    fn(decl, scope);
    auto entitiesNode = decl->getPropertyValue("entities");
    std::vector<ASTNode> entityChildren =
        entitiesNode ? entitiesNode->getChildren() : std::vector<ASTNode>{};
    scope.push_back({decl, entityChildren});
    struct ScopePopGuard {
      ScopeStack &s;
      ~ScopePopGuard() { s.pop_back(); }
    } popGuard{scope};

    if (entitiesNode) {
      for (const auto &ent : entitiesNode->getChildren()) {
        if (!ent) {
          continue;
        }
        if (ent->getNodeType() == AST::Declaration ||
            ent->getNodeType() == AST::ArrayDeclaration) {
          selfRef(std::static_pointer_cast<DeclarationNode>(ent), selfRef);
        } else {
          fn(ent, scope);
        }
      }
    }
    auto streamBlocks = getContainedStreamEntities(decl, scope, nullptr);
    for (const auto &sb : streamBlocks) {
      for (const auto &st : sb.streams) {
        if (st) {
          fn(st, scope);
        }
      }
    }
  };

  if (root->getNodeType() == AST::Declaration ||
      root->getNodeType() == AST::ArrayDeclaration) {
    visitDecl(std::static_pointer_cast<DeclarationNode>(root), visitDecl);
    return;
  }

  for (const auto &child : root->getChildren()) {
    if (!child) {
      continue;
    }
    if (child->getNodeType() == AST::Declaration ||
        child->getNodeType() == AST::ArrayDeclaration) {
      visitDecl(std::static_pointer_cast<DeclarationNode>(child), visitDecl);
    } else {
      fn(child, scope);
    }
  }
}

std::shared_ptr<DeclarationNode> ASTQuery::findDeclarationInTreeOrImports(
    const std::string &name, const ASTNode &tree,
    const std::map<std::string, std::vector<ASTNode>> &importTrees,
    const std::vector<std::string> &namespaces,
    const std::string &framework) {
  if (tree) {
    if (auto found = findDeclarationByName(name, ScopeStack(), tree, namespaces,
                                           framework)) {
      return found;
    }
  }
  for (const auto &[ns, nodes] : importTrees) {
    ScopeStack importScope;
    importScope.push_back({nullptr, nodes});
    if (auto found = findDeclarationByName(name, importScope, nullptr,
                                           namespaces, framework)) {
      return found;
    }
  }
  return nullptr;
}

std::vector<ASTNode> ASTQuery::getReferencedEntities(const ASTNode &node) {
  std::vector<ASTNode> refs;
  if (!node) {
    return refs;
  }
  switch (node->getNodeType()) {
  case AST::Entity:
    refs.push_back(node);
    break;
  case AST::Array: {
    refs.push_back(node);
    auto arr = std::static_pointer_cast<ArrayNode>(node);
    if (arr->index()) {
      for (const auto &idxChild : arr->index()->getChildren()) {
        auto sub = getReferencedEntities(idxChild);
        refs.insert(refs.end(), sub.begin(), sub.end());
      }
    }
    break;
  }
  case AST::MemberAccess: {
    auto ma = std::static_pointer_cast<MemberAccessNode>(node);
    if (!ma->getEntity().empty()) {
      refs.push_back(node);
    }
    break;
  }
  case AST::List:
  case AST::Expression:
    for (const auto &child : node->getChildren()) {
      auto sub = getReferencedEntities(child);
      refs.insert(refs.end(), sub.begin(), sub.end());
    }
    break;
  default:
    break;
  }
  return refs;
}

// Pure AST domain, instance, port, and storage queries ----------------------

std::shared_ptr<DeclarationNode>
ASTQuery::findDomainDeclaration(const std::string &domainName,
                                const std::string &framework,
                                const ASTNode &tree) {
  if (!tree) {
    return nullptr;
  }
  std::string targetName = domainName;
  std::string targetFramework = framework;
  auto separatorIndex = targetName.find("::");
  if (separatorIndex != std::string::npos) {
    std::string prefixFw = targetName.substr(0, separatorIndex);
    targetName = targetName.substr(separatorIndex + 2);
    if (!targetFramework.empty() && prefixFw != targetFramework) {
      LOG_ERROR() << "Domain framework mismatch: '" << prefixFw << "' vs '"
                  << targetFramework << "'" << std::endl;
      return nullptr;
    }
    if (targetFramework.empty()) {
      targetFramework = prefixFw;
    }
  }

  for (const ASTNode &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    // The name first: this runs on every call into a program, and isDomain
    // has to look through each declaration's properties
    if (decl->getName() != targetName || !ASTQuery::isDomain(decl)) {
      continue;
    }
    auto domainDeclFramework = decl->getCompilerProperty("framework");
    if (domainDeclFramework &&
        domainDeclFramework->getNodeType() == AST::String) {
      if (targetFramework ==
          std::static_pointer_cast<ValueNode>(domainDeclFramework)
              ->getStringValue()) {
        return decl;
      }
    }
    if (targetFramework.empty()) {
      return decl;
    }
  }
  return nullptr;
}

std::shared_ptr<DeclarationNode>
ASTQuery::findDomainDeclaration(const std::string &domainId,
                                const ASTNode &tree) {
  if (!tree) {
    return nullptr;
  }
  std::string domainFramework;
  std::string domainName = domainId;
  auto separatorIndex = domainName.find("::");
  if (separatorIndex != std::string::npos) {
    domainFramework = domainName.substr(0, separatorIndex);
    domainName = domainName.substr(separatorIndex + 2);
  }
  auto trimmedDomain = domainName.substr(0, domainName.find(':'));
  return findDomainDeclaration(trimmedDomain, domainFramework, tree);
}

namespace {
std::string formatDomainIdFromDecl(
    const std::shared_ptr<DeclarationNode> &domainDeclaration,
    const ASTNode &domainNode, const ScopeStack &scopeStack,
    const ASTNode &tree) {
  if (!domainDeclaration) {
    return {};
  }
  std::string name;
  if (ASTQuery::isDomain(domainDeclaration)) {
    name = domainDeclaration->getName();
  } else if (domainDeclaration->getEntityType() == "PlatformDomain") {
    auto domainNameNode = domainDeclaration->getPropertyValue("value");
    return ASTQuery::getDomainIdentifier(domainNameNode, scopeStack, tree);
  }
  auto frameworkNode = domainDeclaration->getCompilerProperty("framework");
  if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
    std::string frameworkName =
        std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
    if (!frameworkName.empty()) {
      name = frameworkName + "::" + name;
    }
  }
  if (domainNode) {
    auto domainInstanceIndex = domainNode->getCompilerProperty("domainInstance");
    if (domainInstanceIndex &&
        domainInstanceIndex->getNodeType() == AST::Int) {
      int index = static_cast<int>(
          std::static_pointer_cast<ValueNode>(domainInstanceIndex)
              ->getIntValue());
      name += ":" + std::to_string(index);
    }
  }
  return name;
}
} // namespace

std::string ASTQuery::getDomainIdentifier(const ASTNode &domain,
                                          const ScopeStack &scopeStack,
                                          const ASTNode &tree) {
  if (!domain) {
    return {};
  }
  if (domain->getNodeType() == AST::Entity) {
    auto domainBlock = std::static_pointer_cast<EntityNode>(domain);
    std::string framework;
    if (domainBlock->getScopeLevels() > 0) {
      framework = domainBlock->getNamespaceList()[0];
    }
    auto domainDeclaration =
        findDomainDeclaration(domainBlock->getName(), framework, tree);
    return formatDomainIdFromDecl(domainDeclaration, domain, scopeStack, tree);
  }
  if (domain->getNodeType() == AST::Array) {
    auto domainDeclaration = findDeclarationForNode(domain, scopeStack, tree);
    return formatDomainIdFromDecl(domainDeclaration, domain, scopeStack, tree);
  }
  if (domain->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(domain)->getStringValue();
  }
  if (domain->getNodeType() == AST::MemberAccess) {
    auto memberAccess = std::static_pointer_cast<MemberAccessNode>(domain);
    return memberAccess->getEntity() + "_" + memberAccess->getPropertyName();
  }
  return {};
}

std::string ASTQuery::getParentDomain(const std::string &domainId,
                                      const ASTNode &tree) {
  std::string parentDomainId;
  auto domainDeclaration = findDomainDeclaration(domainId, tree);
  if (domainDeclaration) {
    std::string rootNs;
    if (auto fwProp = domainDeclaration->getCompilerProperty("framework");
        fwProp && fwProp->getNodeType() == AST::String) {
      rootNs = std::static_pointer_cast<ValueNode>(fwProp)->getStringValue();
    }
    auto parentDomain = domainDeclaration->getPropertyValue("parentDomain");
    if (parentDomain && parentDomain->getNodeType() != AST::None) {
      auto parentDomainCopy = parentDomain->deepCopy();
      if (parentDomainCopy->getScopeLevels() == 0 && !rootNs.empty()) {
        parentDomainCopy->setRootScope(rootNs);
      }
      parentDomainId = getDomainIdentifier(parentDomainCopy, {}, tree);
      if (parentDomainId == "none") {
        parentDomainId.clear();
      }
    }
  }
  return parentDomainId;
}

std::string ASTQuery::getCommonAncestorDomain(const std::string &domainId1,
                                              const std::string &domainId2,
                                              const ASTNode &tree) {
  if (domainId1.empty() || domainId2.empty()) {
    return {};
  }
  if (domainId1 == domainId2) {
    return domainId1;
  }

  auto collectAncestors = [&](const std::string &startId) {
    std::vector<std::string> ancestors;
    std::set<std::string> visited;
    std::string current = startId;
    while (!current.empty() && visited.insert(current).second) {
      ancestors.push_back(current);
      current = getParentDomain(current, tree);
    }
    return ancestors;
  };

  auto parents1 = collectAncestors(domainId1);
  auto parents2 = collectAncestors(domainId2);
  for (const auto &d1 : parents1) {
    for (const auto &d2 : parents2) {
      if (d1 == d2) {
        return d1;
      }
    }
  }
  return {};
}

bool ASTQuery::isDomain(const std::shared_ptr<DeclarationNode> &decl) {
  return decl && (decl->getEntityType() == "_domainDefinition" ||
                  decl->getCompilerProperty("isDomain"));
}

bool ASTQuery::isOneShotDomain(const std::shared_ptr<DeclarationNode> &decl) {
  if (!isDomain(decl)) {
    return false;
  }
  auto rate = decl->getPropertyValue("rate");
  return rate &&
         (rate->getNodeType() == AST::Int ||
          rate->getNodeType() == AST::Real) &&
         std::static_pointer_cast<ValueNode>(rate)->toReal() < 0.0;
}

std::string ASTQuery::getRootDomainName(const ASTNode &tree) {
  if (tree) {
    if (auto name = tree->getCompilerProperty("rootDomain");
        name && name->getNodeType() == AST::String) {
      return std::static_pointer_cast<ValueNode>(name)->getStringValue();
    }
  }
  return "RootDomain"; // a tree no framework was loaded for
}

double ASTQuery::getDomainDefaultRate(
    const std::shared_ptr<DeclarationNode> &domainDecl) {
  if (!domainDecl ||
      (!ASTQuery::isDomain(domainDecl))) {
    return -1.0;
  }
  auto ratePort = domainDecl->getPropertyValue("rate");
  if (ratePort && (ratePort->getNodeType() == AST::Real ||
                   ratePort->getNodeType() == AST::Int)) {
    return std::static_pointer_cast<ValueNode>(ratePort)->toReal();
  }
  return -1.0;
}

std::string ASTQuery::getFrameworkForDomain(std::string domainName,
                                            const ASTNode &tree) {
  if (!tree) {
    return {};
  }
  std::string domainFramework;
  auto separatorIndex = domainName.find("::");
  if (separatorIndex != std::string::npos) {
    domainFramework = domainName.substr(0, separatorIndex);
    domainName = domainName.substr(separatorIndex + 2);
  }
  auto colonIndex = domainName.find(':');
  if (colonIndex != std::string::npos) {
    domainName = domainName.substr(0, colonIndex);
  }

  for (const ASTNode &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (decl->getName() != domainName || !ASTQuery::isDomain(decl)) {
      continue;
    }
    ASTNode frameworkNameValue = decl->getPropertyValue("framework");
    if (frameworkNameValue &&
        frameworkNameValue->getNodeType() == AST::String) {
      std::string fwStr =
          std::static_pointer_cast<ValueNode>(frameworkNameValue)
              ->getStringValue();
      if (domainFramework.empty() || domainFramework == fwStr) {
        return fwStr;
      }
    } else if (frameworkNameValue &&
               frameworkNameValue->getNodeType() == AST::Entity) {
      std::string importFramework;
      if (auto declImportFramework = decl->getCompilerProperty("framework");
          declImportFramework &&
          declImportFramework->getNodeType() == AST::String) {
        importFramework =
            std::static_pointer_cast<ValueNode>(declImportFramework)
                ->getStringValue();
      }
      auto fwDeclaration =
          findDeclarationForNode(frameworkNameValue, {}, tree, importFramework);
      if (fwDeclaration &&
          fwDeclaration->getEntityType() == "_frameworkDescription") {
        ASTNode fwNameProp = fwDeclaration->getPropertyValue("frameworkName");
        if (fwNameProp && fwNameProp->getNodeType() == AST::String) {
          std::string resolvedFwName =
              std::static_pointer_cast<ValueNode>(fwNameProp)->getStringValue();
          if (!domainFramework.empty() && domainFramework != resolvedFwName &&
              domainFramework != importFramework) {
            continue;
          }
          return resolvedFwName;
        }
      }
    }
  }
  return {};
}

std::vector<ASTNode>
ASTQuery::getDomainIOEntityDeclarations(const ASTNode &tree) {
  std::vector<ASTNode> decls;
  if (!tree) {
    return decls;
  }
  for (const auto &node : tree->getChildren()) {
    if (!node || node->getNodeType() != AST::Declaration) {
      continue;
    }
    auto decl = std::static_pointer_cast<DeclarationNode>(node);
    if (!ASTQuery::isDomain(decl)) {
      continue;
    }
    for (const char *portListName : {"inputs", "outputs"}) {
      auto ioNode = decl->getPropertyValue(portListName);
      if (!ioNode) {
        continue;
      }
      for (const auto &entry : ioNode->getChildren()) {
        if (entry && (entry->getNodeType() == AST::Declaration ||
                      entry->getNodeType() == AST::ArrayDeclaration)) {
          auto ioDecl = std::static_pointer_cast<DeclarationNode>(entry);
          const auto &et = ioDecl->getEntityType();
          if (et == "signal" || et == "switch" || et == "string") {
            decls.push_back(entry);
          } else {
            LOG_ERROR() << "Unexpected declaration for domain " << portListName
                        << ": " << AST::toText(entry) << std::endl;
          }
        }
      }
    }
  }
  return decls;
}

std::shared_ptr<DeclarationNode>
ASTQuery::getDeclaration(const ASTNode &node) {
  if (!node || node->getNodeType() == AST::Int ||
      node->getNodeType() == AST::Real || node->getNodeType() == AST::String) {
    return nullptr;
  }
  auto declProp = node->getCompilerProperty("declaration");
  if (declProp && (declProp->getNodeType() == AST::Declaration ||
                   declProp->getNodeType() == AST::ArrayDeclaration)) {
    return std::static_pointer_cast<DeclarationNode>(declProp);
  }
  return nullptr;
}

ASTNode ASTQuery::getInstance(const ASTNode &entity,
                              const ScopeStack &scopeStack,
                              const ASTNode &tree) {
  if (!entity) {
    return nullptr;
  }
  switch (entity->getNodeType()) {
  case AST::List:
  case AST::Function:
  case AST::Int:
  case AST::Real:
  case AST::String:
    return entity;
  case AST::Declaration:
  case AST::ArrayDeclaration: {
    auto decl = std::static_pointer_cast<DeclarationNode>(entity);
    const auto &et = decl->getEntityType();
    if (et == "signal" || et == "switch" || et == "trigger" || et == "string" ||
        et == "iterator" || et == "sequence" || et == "reaction" ||
        et == "_domainDefinition" || isConstant(decl, scopeStack, tree)) {
      return entity;
    }
    LOG_DEBUG() << "Unexpected declaration in getInstance(): "
                << decl->getName() << std::endl;
    return nullptr;
  }
  default: {
    auto decl = getDeclaration(entity);
    if (!decl) {
      decl = findDeclarationForNode(entity, scopeStack, tree);
    }
    if (decl) {
      auto typeDecl = findTypeDeclaration(decl, scopeStack, tree);
      if (typeDecl && typeDecl->getEntityType() == "platformEntity") {
        return entity;
      }
      return decl;
    }
    return entity;
  }
  }
}

std::vector<std::shared_ptr<MemberAccessNode>>
ASTQuery::getUsedMemberAccesses(const std::shared_ptr<DeclarationNode> &funcDecl) {
  std::vector<std::shared_ptr<MemberAccessNode>> used;
  if (!funcDecl) {
    return used;
  }

  auto addUniqueAccess = [&](const std::shared_ptr<MemberAccessNode> &access) {
    bool known = std::any_of(used.begin(), used.end(), [&](const auto &u) {
      return u->getEntity() == access->getEntity() &&
             u->getPropertyName() == access->getPropertyName();
    });
    if (!known) {
      used.push_back(access);
    }
  };

  auto blocksNode = funcDecl->getPropertyValue("entities");
  if (blocksNode) {
    for (const auto &node : blocksNode->getChildren()) {
      if (node && node->getNodeType() == AST::Declaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(node);
        // OwnPort.rate in a nested callable is about its own port, not one of
        // this callable
        auto ports = decl->getPropertyValue("ports");
        for (const auto &access : getUsedMemberAccesses(decl)) {
          const auto isOwnPort = [&](const ASTNode &port) {
            return port && getNodeName(port) == access->getEntity();
          };
          if (ports && ports->getNodeType() == AST::List) {
            const auto &children = ports->getChildren();
            if (std::any_of(children.begin(), children.end(), isOwnPort)) {
              continue;
            }
          }
          addUniqueAccess(access);
        }
      }
    }
  }

  auto streamBlocks = getContainedStreamEntities(funcDecl, {}, nullptr);
  for (const auto &block : streamBlocks) {
    for (const auto &stream : block.streams) {
      for (const auto &node : getStreamNodes(stream)) {
        for (const auto &access : getUsedMemberAccessesInNode(node)) {
          addUniqueAccess(access);
        }
      }
    }
  }

  if (blocksNode) {
    for (const auto &node : blocksNode->getChildren()) {
      if (!node) {
        continue;
      }
      if (node->getNodeType() == AST::ArrayDeclaration) {
        auto index =
            std::static_pointer_cast<DeclarationNode>(node)->getArrayIndex();
        if (index) {
          for (const auto &access : getUsedMemberAccessesInNode(index)) {
            addUniqueAccess(access);
          }
        }
      }
      if (node->getNodeType() == AST::Declaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(node);
        if (decl->getEntityType() == "iterator" ||
            decl->getEntityType() == "sequence") {
          for (const auto &prop : decl->getProperties()) {
            if (prop && prop->getValue() && prop->getName() != "domain" &&
                prop->getName() != "type") {
              for (const auto &access :
                   getUsedMemberAccessesInNode(prop->getValue())) {
                addUniqueAccess(access);
              }
            }
          }
        }
      }
    }
  }
  return used;
}

std::vector<std::shared_ptr<MemberAccessNode>>
ASTQuery::getUsedMemberAccessesInNode(const ASTNode &node) {
  std::vector<std::shared_ptr<MemberAccessNode>> used;
  if (!node) {
    return used;
  }
  if (node->getNodeType() == AST::MemberAccess) {
    used.push_back(std::static_pointer_cast<MemberAccessNode>(node));
  } else if (node->getNodeType() == AST::List ||
             node->getNodeType() == AST::Expression) {
    for (const auto &elem : node->getChildren()) {
      auto newUsed = getUsedMemberAccessesInNode(elem);
      used.insert(used.end(), newUsed.begin(), newUsed.end());
    }
  } else if (node->getNodeType() == AST::Array) {
    auto index = std::static_pointer_cast<ArrayNode>(node)->index();
    if (index) {
      for (const auto &indexNode : index->getChildren()) {
        auto newUsed = getUsedMemberAccessesInNode(indexNode);
        used.insert(used.end(), newUsed.begin(), newUsed.end());
      }
    }
  }
  return used;
}

std::vector<ASTNode>
ASTQuery::getUsedEntitiesInNode(const ASTNode &node) {
  std::vector<ASTNode> used;
  if (!node) {
    return used;
  }
  if (node->getNodeType() == AST::Entity || node->getNodeType() == AST::Array) {
    used.push_back(node);
    if (node->getNodeType() == AST::Array) {
      auto index = std::static_pointer_cast<ArrayNode>(node)->index();
      if (index) {
        for (const auto &indexNode : index->getChildren()) {
          auto newUsed = getUsedEntitiesInNode(indexNode);
          used.insert(used.end(), newUsed.begin(), newUsed.end());
        }
      }
    }
  } else if (node->getNodeType() == AST::List ||
             node->getNodeType() == AST::Expression) {
    for (const auto &elem : node->getChildren()) {
      auto newUsed = getUsedEntitiesInNode(elem);
      used.insert(used.end(), newUsed.begin(), newUsed.end());
    }
  }
  return used;
}

std::vector<ASTNode> ASTQuery::getUsedEntitiesInStreams(
    const std::shared_ptr<DeclarationNode> &funcDecl) {
  std::vector<ASTNode> used;
  if (!funcDecl) {
    return used;
  }
  auto streamBlocks = getContainedStreamEntities(funcDecl, {}, nullptr);
  for (const auto &block : streamBlocks) {
    for (const auto &stream : block.streams) {
      for (const auto &node : getStreamNodes(stream)) {
        auto newUsed = getUsedEntitiesInNode(node);
        used.insert(used.end(), newUsed.begin(), newUsed.end());
      }
    }
  }
  auto blocksNode = funcDecl->getPropertyValue("entities");
  if (blocksNode && blocksNode->getNodeType() == AST::List) {
    for (const auto &block : blocksNode->getChildren()) {
      if (block && block->getNodeType() == AST::Declaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(block);
        if (decl->getEntityType() == "iterator" ||
            decl->getEntityType() == "sequence") {
          used.push_back(std::make_shared<EntityNode>(
              decl->getName(), decl->getFilename().c_str(), decl->getLine()));
          for (const auto &prop : decl->getProperties()) {
            if (!prop || !prop->getValue()) {
              continue;
            }
            const auto &propName = prop->getName();
            if (propName == "domain" || propName == "type" ||
                propName == "inherits" || propName == "meta" ||
                propName == "ports" || propName == "rate" ||
                propName == "inputName" || propName == "outputName") {
              continue;
            }
            auto newUsed = getUsedEntitiesInNode(prop->getValue());
            used.insert(used.end(), newUsed.begin(), newUsed.end());
          }
        }
      }
    }
  }
  return used;
}

bool ASTQuery::isStorageEntity(const std::shared_ptr<DeclarationNode> &decl) {
  return decl && decl->getEntityType() == "buffer";
}

std::string ASTQuery::getStorageElementDataType(
    const std::shared_ptr<DeclarationNode> &decl) {
  if (!decl) {
    return DataTypes::Real;
  }
  auto typeProp = decl->getPropertyValue("type");
  if (typeProp && typeProp->getNodeType() == AST::Entity) {
    return std::static_pointer_cast<EntityNode>(typeProp)->getName();
  }
  if (typeProp && typeProp->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(typeProp)->getStringValue();
  }
  return DataTypes::Real;
}

bool ASTQuery::isOutputTypeFromOutputPort(
    const std::shared_ptr<DeclarationNode> &funcDecl) {
  auto outputPort = getModuleMainOutputPort(funcDecl);
  if (!outputPort) {
    return false;
  }
  auto outputEntityNode = outputPort->getPropertyValue("entity");
  if (!outputEntityNode) {
    return false;
  }
  auto entityDecl = findDeclarationForNode(
      outputEntityNode, {}, funcDecl->getPropertyValue("entities"));
  if (!entityDecl) {
    return false;
  }
  auto typeNode = entityDecl->getPropertyValue("type");
  return typeNode && typeNode->getNodeType() == AST::MemberAccess &&
         std::static_pointer_cast<MemberAccessNode>(typeNode)->getEntity() ==
             outputPort->getName();
}

ASTNode ASTQuery::getDataTypeForSignalDeclaration(
    const std::shared_ptr<DeclarationNode> &decl) {
  if (!decl || decl->getEntityType() != "signal") {
    return nullptr;
  }
  auto typeNode = decl->getPropertyValue("type");
  if (!typeNode) {
    return nullptr;
  }
  if (typeNode->getNodeType() == AST::Entity ||
      typeNode->getNodeType() == AST::MemberAccess) {
    return typeNode;
  }
  if (typeNode->getNodeType() == AST::None) {
    return nullptr;
  }
  LOG_ERROR() << "Unsupported signal type node. Treating as 'none'."
              << std::endl;
  return nullptr;
}

std::vector<ASTNode> ASTQuery::getPortsInSubtree(const ASTNode &root,
                                                 const ScopeStack &scopeStack,
                                                 const ASTNode &tree) {
  std::vector<ASTNode> ports;
  if (!root) {
    return ports;
  }
  if (root->getNodeType() == AST::Declaration ||
      root->getNodeType() == AST::ArrayDeclaration) {
    auto decl = std::static_pointer_cast<DeclarationNode>(root);
    if (auto portsNode = decl->getPropertyValue("ports")) {
      for (const ASTNode &port : portsNode->getChildren()) {
        ports.push_back(port);
      }
    }
  } else if (root->getNodeType() == AST::List) {
    for (const ASTNode &element : root->getChildren()) {
      auto sub = getPortsInSubtree(element, scopeStack, tree);
      ports.insert(ports.end(), sub.begin(), sub.end());
    }
  } else if (root->getNodeType() == AST::Entity ||
             root->getNodeType() == AST::Array) {
    if (auto declaration = findDeclarationForNode(root, scopeStack, tree)) {
      ports = getPortsInSubtree(declaration, scopeStack, tree);
    }
  } else {
    for (const ASTNode &child : root->getChildren()) {
      auto sub = getPortsInSubtree(child, scopeStack, tree);
      ports.insert(ports.end(), sub.begin(), sub.end());
    }
  }
  return ports;
}

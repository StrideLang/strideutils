#include "stride/utils/astfunctions.h"
#include "stride/utils/astquery.h"
#include "stride/utils/astruntime.h"
#include "stride/utils/cachemanager.h"
#include "stride/utils/logger.h"
#include "stride/utils/stridelibrary.h"

#include "stride/parser/entitynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/functionnode.h"
#include "stride/parser/memberaccessnode.h"
#include "stride/parser/streamnode.h"
#include "stride/parser/valuenode.h"

#include <algorithm>
#include <cassert>
#include <filesystem>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <vector>

#if defined(_WIN32)
// Declared here: windows.h defines macros (ERROR, ...) that break the logger
extern "C" __declspec(dllimport) unsigned long __stdcall GetModuleFileNameW(
    void *module, wchar_t *filename, unsigned long size);
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

using namespace strd;

namespace {
// The folder of the running executable, or empty
std::filesystem::path executableFolder() {
#if defined(_WIN32)
  std::wstring path(260, L'\0');
  unsigned long size = 0;
  // A full buffer means the path was cut: try a larger one
  while ((size = GetModuleFileNameW(nullptr, path.data(),
                                    static_cast<unsigned long>(path.size()))) ==
             path.size() &&
         path.size() < 32768) {
    path.resize(path.size() * 2);
  }
  path.resize(size);
  return size ? std::filesystem::path(path).parent_path()
              : std::filesystem::path();
#elif defined(__APPLE__)
  uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) != 0) {
    return {};
  }
  std::error_code ec;
  auto resolved = std::filesystem::canonical(path.c_str(), ec);
  return ec ? std::filesystem::path() : resolved.parent_path();
#else
  std::error_code ec;
  auto resolved = std::filesystem::read_symlink("/proc/self/exe", ec);
  return ec ? std::filesystem::path() : resolved.parent_path();
#endif
}

// Where each user keeps it when it is installed apart from the program
std::filesystem::path userFolder() {
  auto env = [](const char *name) -> std::string {
    const char *value = getenv(name);
    return value ? value : "";
  };
#if defined(_WIN32)
  const std::string base = env("LOCALAPPDATA");
  return base.empty() ? std::filesystem::path()
                      : std::filesystem::path(base) / "Stride" / "strideroot";
#elif defined(__APPLE__)
  const std::string home = env("HOME");
  return home.empty() ? std::filesystem::path()
                      : std::filesystem::path(home) / "Library" /
                            "Application Support" / "Stride" / "strideroot";
#else
  const std::string data = env("XDG_DATA_HOME");
  if (!data.empty()) {
    return std::filesystem::path(data) / "stride" / "strideroot";
  }
  const std::string home = env("HOME");
  return home.empty() ? std::filesystem::path()
                      : std::filesystem::path(home) / ".local" / "share" /
                            "stride" / "strideroot";
#endif
}

bool isStrideRoot(const std::filesystem::path &path) {
  std::error_code ec;
  return !path.empty() &&
         std::filesystem::is_directory(path / "library", ec);
}

#if !defined(STRIDE_OFFICIAL_RELEASE)
bool isDevelopmentGitWorktree(const std::filesystem::path &path) {
  std::error_code ec;
  return std::filesystem::exists(path / ".git", ec) ||
         std::filesystem::exists(path / ".." / ".git", ec) ||
         std::filesystem::exists(path / ".." / ".." / ".git", ec);
}
#endif

std::string findStrideRoot() {
  std::vector<std::filesystem::path> candidates;
  // Next to the program, as an installed or packaged program has it
  const auto exe = executableFolder();
  if (!exe.empty()) {
    candidates.push_back(exe / "strideroot");
    candidates.push_back(exe / ".." / "share" / "stride" / "strideroot");
#if !defined(STRIDE_OFFICIAL_RELEASE)
    // Upward build tree discovery is restricted to developer builds with STRIDE_DEV active:
    const char *strideDev = getenv("STRIDE_DEV");
    if (strideDev && std::string(strideDev) != "0") {
      std::vector<std::filesystem::path> devCandidates = {
        exe / ".." / "strideroot",
        exe / ".." / ".." / "strideroot",
        exe / ".." / ".." / ".." / "strideroot",
        exe / ".." / ".." / ".." / ".." / "strideroot"
      };
      for (const auto &cand : devCandidates) {
        if (isDevelopmentGitWorktree(cand)) {
          candidates.push_back(cand);
        }
      }
    }
#endif
  }
  candidates.push_back(userFolder());
#ifdef STRIDEROOT_DEFAULT
  // The checkout the program was built with (set when configuring)
  candidates.push_back(STRIDEROOT_DEFAULT);
#endif

  std::error_code ec;
#if !defined(STRIDE_OFFICIAL_RELEASE)
  // Beside the repositories, from where tests are run (developer builds with STRIDE_DEV only)
  const char *strideDev = getenv("STRIDE_DEV");
  if (strideDev && std::string(strideDev) != "0") {
    candidates.push_back(std::filesystem::current_path(ec) / ".." / ".." /
                         ".." / "Stride" / "strideroot");
  }
#endif

  for (const auto &candidate : candidates) {
    if (isStrideRoot(candidate)) {
      auto found = std::filesystem::canonical(candidate, ec);
      return (ec ? candidate : found).string();
    }
  }
  std::string tried;
  for (const auto &candidate : candidates) {
    if (!candidate.empty()) {
      tried += "\n    " + candidate.string();
    }
  }
  LOG_ERROR() << "Can't find strideroot: set STRIDEROOT to its folder, or "
                 "put it in one of these places:"
              << tried << std::endl;
  return std::string();
}
// Errors are optional for the const evaluators: callers that only want a
// value pass nullptr.
void addError(std::vector<LangError> *errors, const LangError &error) {
  if (errors) {
    errors->push_back(error);
  }
}

LangError invalidTypeError(const ASTNode &node, const std::string &token) {
  LangError error;
  error.type = LangError::InvalidType;
  if (node) {
    error.lineNumber = node->getLine();
  }
  error.errorTokens.push_back(token);
  return error;
}

// `Ns::Name` as written, for UndeclaredSymbol errors.
template <typename NamedNode> std::string writtenName(NamedNode &node) {
  std::string name;
  for (unsigned int i = 0; i < node.getScopeLevels(); i++) {
    name += node.getScopeAt(i) + "::";
  }
  return name + node.getName();
}

LangError undeclaredError(const ASTNode &node, const std::string &name) {
  LangError error;
  error.type = LangError::UndeclaredSymbol;
  error.lineNumber = node->getLine();
  error.errorTokens.push_back(name);
  return error;
}

// Looks up the element of a constant array that `Arr[i]` refers to. Returns
// false when the index is not a single value or Arr is not a constant array;
// `element` may still be null when the index is out of range.
bool constArrayElement(ArrayNode *arrayNode, ScopeStack &scope, ASTNode tree,
                       std::vector<LangError> *errors, ASTNode &element) {
  ListNode *indexList = arrayNode->index().get();
  if (!indexList || indexList->size() != 1) {
    return false;
  }
  int64_t index = ASTFunctions::evaluateConstInteger(
      indexList->getChildren().at(0), scope, tree, errors);
  auto declaration = ASTQuery::findDeclarationByName(
      arrayNode->getName(), scope, tree, arrayNode->getNamespaceList());
  if (!declaration || declaration->getNodeType() != AST::ArrayDeclaration) {
    return false;
  }
  element = ASTQuery::getMemberFromArrayConst(
      declaration, static_cast<int>(index), tree, scope, errors);
  return true;
}

} // namespace

std::string ASTFunctions::getDefaultStrideRoot() {
#if !defined(STRIDE_OFFICIAL_RELEASE)
  const char *strideDev = getenv("STRIDE_DEV");
  if (strideDev && std::string(strideDev) != "0") {
    static const std::string devFound = findStrideRoot();
    if (!devFound.empty()) {
      return devFound;
    }
  }
#endif
  auto strideroot = getenv("STRIDEROOT");
  if (strideroot) {
    return std::string(strideroot);
  }
  // Looked for once: the places do not change while the program runs
  static const std::string found = findStrideRoot();
  return found;
}

namespace {

std::string stringProperty(const ASTNode &node, const char *name) {
  auto value = node ? node->getCompilerProperty(name) : nullptr;
  if (value && value->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(value)->getStringValue();
  }
  return std::string();
}

std::vector<std::string> namespaceTreeOf(const ASTNode &node) {
  std::vector<std::string> segments;
  if (auto tree = node->getCompilerProperty("namespaceTree")) {
    for (const auto &segment : tree->getChildren()) {
      if (segment->getNodeType() == AST::String) {
        segments.push_back(
            std::static_pointer_cast<ValueNode>(segment)->getStringValue());
      }
    }
  }
  return segments;
}

std::vector<std::string> splitPath(const std::string &path) {
  std::vector<std::string> segments;
  size_t start = 0;
  while (start < path.size()) {
    size_t pos = path.find("::", start);
    if (pos == std::string::npos) {
      segments.push_back(path.substr(start));
      break;
    }
    segments.push_back(path.substr(start, pos - start));
    start = pos + 2;
  }
  return segments;
}

std::string joinPath(const std::vector<std::string> &segments) {
  std::string path;
  for (const auto &segment : segments) {
    path += (path.empty() ? "" : "::") + segment;
  }
  return path;
}

// Library declarations whose bodies insertRequiredObjectsForNode is walking,
// innermost last. Calls are resolved as seen from the innermost one.
std::vector<std::shared_ptr<DeclarationNode>> &contextStack() {
  static thread_local std::vector<std::shared_ptr<DeclarationNode>> stack;
  return stack;
}

struct ContextGuard {
  bool pushed = false;
  explicit ContextGuard(const std::shared_ptr<DeclarationNode> &decl) {
    if (decl && decl->getCompilerProperty("_sourcePath")) {
      contextStack().push_back(decl);
      pushed = true;
    }
  }
  ~ContextGuard() {
    if (pushed) {
      contextStack().pop_back();
    }
  }
};

std::shared_ptr<DeclarationNode> currentContext() {
  return contextStack().empty() ? nullptr : contextStack().back();
}

// The namespace a declaration was declared in, as a lookup qualifier: its
// namespaceTree without a leading framework segment.
std::vector<std::string> declaredNamespace(const ASTNode &decl,
                                           const std::string &framework) {
  auto segments = namespaceTreeOf(decl);
  if (!segments.empty() && segments.front() == framework) {
    segments.erase(segments.begin());
  }
  return segments;
}

} // namespace

void ASTFunctions::tagSourceFile(ASTNode fileTree,
                                 const std::string &sourcePath) {
  if (!fileTree) {
    return;
  }
  std::shared_ptr<ListNode> imports;
  for (const auto &import : ASTQuery::getImportNodes(fileTree)) {
    if (!import->importAlias().empty()) {
      if (!imports) {
        imports = std::make_shared<ListNode>(__FILE__, __LINE__);
      }
      imports->addChild(std::make_shared<ValueNode>(
          import->importAlias() + "=" + ASTQuery::getImportPath(import),
          __FILE__, __LINE__));
    }
  }
  std::string package;
  auto packageNodes = ASTQuery::getPackageNodes(fileTree);
  if (!packageNodes.empty()) {
    package = joinPath(packageNodes[0]->packageSegments());
  }
  for (const auto &child : fileTree->getChildren()) {
    if (child->getNodeType() != AST::Declaration &&
        child->getNodeType() != AST::ArrayDeclaration) {
      continue;
    }
    child->setCompilerProperty(
        "_sourcePath",
        std::make_shared<ValueNode>(sourcePath, __FILE__, __LINE__));
    if (!package.empty()) {
      child->setCompilerProperty(
          "_package", std::make_shared<ValueNode>(package, __FILE__, __LINE__));
    }
    if (imports) {
      child->setCompilerProperty("_imports", imports);
    }
  }
}

void ASTFunctions::prefixSourcePath(ASTNode decl, const std::string &prefix) {
  if (prefix.empty() || !decl || !decl->getCompilerProperty("_sourcePath")) {
    return;
  }
  auto path = stringProperty(decl, "_sourcePath");
  decl->setCompilerProperty(
      "_sourcePath", std::make_shared<ValueNode>(
                         path.empty() ? prefix : prefix + "::" + path,
                         __FILE__, __LINE__));
}

void ASTFunctions::checkPackageLocation(ASTNode decl) {
  auto package = stringProperty(decl, "_package");
  auto sourcePath = stringProperty(decl, "_sourcePath");
  if (package.empty() || sourcePath.empty()) {
    return;
  }
  auto lastSeparator = sourcePath.rfind("::");
  std::string directory = lastSeparator == std::string::npos
                              ? std::string()
                              : sourcePath.substr(0, lastSeparator);
  if (package == sourcePath || package == directory) {
    return;
  }
  static std::set<std::string> warned;
  if (warned.insert(sourcePath).second) {
    LOG_WARNING() << "package " << package << " in " << decl->getFilename()
                  << " matches neither its location (" << sourcePath
                  << ") nor its directory ("
                  << (directory.empty() ? "library root" : directory) << ")"
                  << std::endl;
  }
}

bool ASTFunctions::canonicalizeQualifier(
    ASTNode node, std::shared_ptr<DeclarationNode> context, ASTNode tree,
    const std::map<std::string, std::vector<ASTNode>> &objects) {
  std::string name;
  if (node->getNodeType() == AST::Function) {
    name = std::static_pointer_cast<FunctionNode>(node)->getName();
  } else if (node->getNodeType() == AST::Entity) {
    name = std::static_pointer_cast<EntityNode>(node)->getName();
  } else if (node->getNodeType() == AST::Array) {
    name = std::static_pointer_cast<ArrayNode>(node)->getName();
  } else {
    return false;
  }

  // The declaration named `name` whose package (namespaceTree) is `target`.
  // Declarations already inserted into the tree have left `objects`, so the
  // tree is searched too.
  auto find = [&](const std::vector<std::string> &target)
      -> std::shared_ptr<DeclarationNode> {
    auto matches = [&](const ASTNode &member)
        -> std::shared_ptr<DeclarationNode> {
      if (member->getNodeType() != AST::Declaration &&
          member->getNodeType() != AST::ArrayDeclaration) {
        return nullptr;
      }
      auto decl = std::static_pointer_cast<DeclarationNode>(member);
      if (decl->getName() != name) {
        return nullptr;
      }
      return namespaceTreeOf(decl) == target ? decl : nullptr;
    };
    if (tree) {
      for (const auto &member : tree->getChildren()) {
        if (auto decl = matches(member)) {
          return decl;
        }
      }
    }
    for (const auto &group : objects) {
      for (const auto &member : group.second) {
        if (auto decl = matches(member)) {
          return decl;
        }
      }
    }
    return nullptr;
  };

  auto qualifier = node->getNamespaceList();
  // STRIDE_DEBUG_NAMES=1 logs every resolution (name, qualifier, context).
  static const bool debugNames = std::getenv("STRIDE_DEBUG_NAMES") != nullptr;
  struct DebugLog {
    bool on;
    ASTNode node;
    std::string name, context, before;
    ~DebugLog() {
      if (on) {
        std::cerr << "[names] " << before << (before.empty() ? "" : "::")
                  << name << " in "
                  << (context.empty() ? "<no context>" : context) << " -> "
                  << joinPath(node->getNamespaceList()) << std::endl;
      }
    }
  } debugLog{debugNames, node, name,
             context ? context->getName() + " (" + joinPath(namespaceTreeOf(context)) + ")"
                     : std::string(),
             joinPath(qualifier)};
  if (node->isRootQualified()) {
    return find(qualifier) != nullptr;
  }
  if (!qualifier.empty()) {
    std::map<std::string, std::string> imports;
    if (context) {
      if (auto list = context->getCompilerProperty("_imports")) {
        for (const auto &entry : list->getChildren()) {
          auto text = std::static_pointer_cast<ValueNode>(entry)->getStringValue();
          auto eq = text.find('=');
          if (eq != std::string::npos) {
            imports[text.substr(0, eq)] = text.substr(eq + 1);
          }
        }
      }
    } else if (tree) {
      for (const auto &import : ASTQuery::getImportNodes(tree)) {
        if (!import->importAlias().empty()) {
          imports[import->importAlias()] = ASTQuery::getImportPath(import);
        }
      }
    }
    // An alias expands to its import path; anything else is a full path
    // (D1: `import A::B` is reached as `A::B::X`).
    auto target = qualifier;
    auto alias = imports.find(qualifier[0]);
    if (alias != imports.end()) {
      target = splitPath(alias->second);
      target.insert(target.end(), qualifier.begin() + 1, qualifier.end());
    }
    auto decl = find(target);
    if (!decl) {
      return false;
    }
    auto canonical = namespaceTreeOf(decl);
    if (canonical == qualifier) {
      return false;
    }
    node->setNamespaceList(canonical);
    return true;
  }

  // An unqualified name inside a packaged library declaration: a declaration
  // of the same package comes before the root namespace, unless the context
  // declares the name itself (a module's own blocks).
  if (!context) {
    return false;
  }
  auto package = namespaceTreeOf(context);
  if (package.empty() || !find(package)) {
    return false;
  }
  if (node->getNodeType() != AST::Function) {
    std::function<bool(const ASTNode &)> declaresName =
        [&](const ASTNode &n) -> bool {
      if (!n) {
        return false;
      }
      if (n->getNodeType() == AST::Declaration ||
          n->getNodeType() == AST::ArrayDeclaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(n);
        if (decl != context && decl->getName() == name) {
          return true;
        }
        for (const auto &property : decl->getProperties()) {
          if (declaresName(property->getValue())) {
            return true;
          }
        }
        return false;
      }
      for (const auto &child : n->getChildren()) {
        if (declaresName(child)) {
          return true;
        }
      }
      return false;
    };
    if (declaresName(context)) {
      return false;
    }
  }
  node->setNamespaceList(package);
  return true;
}

void ASTFunctions::insertRequiredObjects(
    ASTNode tree, std::map<std::string, std::vector<ASTNode>> externalNodes,
    ScopeStack *platformScope) {
  auto children = tree->getChildren();
  std::set<const void *> processedNodes;
  for (const ASTNode &object : children) {
    insertRequiredObjectsForNode(object, externalNodes, tree, platformScope, "",
                                 &processedNodes);
  }
}

std::vector<std::filesystem::directory_entry>
ASTFunctions::sortedDirectoryEntries(const std::filesystem::path &path) {
  std::vector<std::pair<std::string, std::filesystem::directory_entry>> named;
  std::error_code ec;
  for (std::filesystem::directory_iterator it(path, ec), end; !ec && it != end;
       it.increment(ec)) {
    std::string name = it->path().filename().generic_string();
    for (char &c : name) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    named.emplace_back(name, *it);
  }
  std::sort(named.begin(), named.end(), [](const auto &a, const auto &b) {
    return a.first != b.first ? a.first < b.first
                              : a.second.path() < b.second.path();
  });
  std::vector<std::filesystem::directory_entry> entries;
  for (auto &entry : named) {
    entries.push_back(std::move(entry.second));
  }
  return entries;
}

std::vector<ASTNode> ASTFunctions::loadAllInDirectory(std::string path) {
  std::vector<ASTNode> nodes;

  if (!std::filesystem::exists(path) || !std::filesystem::is_directory(path))
    return {};

  if (CacheManager::instance().loadCachedDirectory(path, nodes)) {
    return nodes;
  }

  for (auto const &dir_entry : sortedDirectoryEntries(path)) {
    if (dir_entry.is_regular_file() &&
        std::filesystem::path(dir_entry).extension() == ".stride") {
      std::string stem = dir_entry.path().stem().string();
      if (stem.empty() || !std::isupper(static_cast<unsigned char>(stem[0]))) {
        continue; // Only import files starting with a capital letter
      }
      std::string fileName = dir_entry.path().string();
      auto newTree = AST::parseFile(fileName.c_str(), nullptr);
      if (newTree) {
        // Relative to `path`; callers prefix the rest of the import path.
        tagSourceFile(newTree, stem);
        auto packageNodes = ASTQuery::getPackageNodes(newTree);
        std::vector<std::string> pkgSegs;
        if (!packageNodes.empty()) {
          pkgSegs = packageNodes[0]->packageSegments();
        }
        for (const auto &child : newTree->getChildren()) {
          if (child->getNodeType() == AST::Declaration ||
              child->getNodeType() == AST::ArrayDeclaration) {
            if (!pkgSegs.empty() &&
                !child->getCompilerProperty("namespaceTree")) {
              for (const auto &seg : pkgSegs) {
                child->appendToPropertyValue(
                    "namespaceTree",
                    std::make_shared<ValueNode>(seg, __FILE__, __LINE__));
              }
            }
            nodes.push_back(child);
          }
        }
      } else {
        LOG_ERROR() << "ERROR importing tree: " << dir_entry << " in " << path
                    << std::endl;
        std::vector<LangError> errors = AST::getParseErrors();
        for (LangError error : errors) {
          LOG_ERROR() << error.getErrorText();
        }
      }
    } else if (dir_entry.is_directory()) {
      std::string dirName = dir_entry.path().filename().string();
      if (!dirName.empty() &&
          std::isupper(static_cast<unsigned char>(dirName[0]))) {
        auto subNodes = loadAllInDirectory(dir_entry.path().string());
        for (const auto &subNode : subNodes) {
          if (subNode->getNodeType() == AST::Declaration ||
              subNode->getNodeType() == AST::ArrayDeclaration) {
            if (!subNode->getCompilerProperty("namespaceTree")) {
              subNode->appendToPropertyValue(
                  "namespaceTree",
                  std::make_shared<ValueNode>(dirName, __FILE__, __LINE__));
            }
            prefixSourcePath(subNode, dirName);
            nodes.push_back(subNode);
          }
        }
      }
    }
  }

  if (!nodes.empty()) {
    CacheManager::instance().saveCachedDirectory(path, nodes);
  }

  return nodes;
}

bool ASTFunctions::preprocess(ASTNode tree, ScopeStack *platformScope,
                              std::vector<std::string> importPaths,
                              std::string strideroot) {
  bool ok = true;

  if (!tree) {
    return false;
  }

  if (tree->getCompilerProperty("preprocessed")) {
    return true;
  }

  // TODO insert external objects

  StrideLibrary library;
  { // Process Imports
    std::vector<std::shared_ptr<ImportNode>> importList;
    for (const ASTNode &node : tree->getChildren()) {
      if (node->getNodeType() == AST::Import) {
        std::shared_ptr<ImportNode> import =
            std::static_pointer_cast<ImportNode>(node);
        bool imported = false;
        for (const auto &importNode : importList) {
          if ((ASTQuery::getImportPath(importNode) ==
               ASTQuery::getImportPath(import)) &&
              (std::static_pointer_cast<ImportNode>(importNode)
                   ->importAlias() == import->importAlias())) {
            imported = true;
            break;
          }
        }
        if (!imported) {
          importList.push_back(import);
        }
      }
    }

    std::filesystem::path filePath = tree->getFilename();
    filePath.remove_filename();
    importPaths.push_back(filePath.string());

    library.initializeLibrary(strideroot, importPaths);
    for (const auto &import : importList) {
      library.loadImport(ASTQuery::getImportPath(import),
                         import->importAlias());
    }
  }

  std::map<std::string, std::vector<ASTNode>> externalNodes =
      library.getLibraryMembers();
  ASTFunctions::insertRequiredObjects(tree, externalNodes, platformScope);

  ASTFunctions::resolveInheritance(tree);
  ASTFunctions::processAnoymousDeclarations(tree);
  ASTFunctions::fillDefaultProperties(tree);
  ASTFunctions::resolveConstants(tree);

  tree->setCompilerProperty(
      "preprocessed",
      std::make_shared<ValueNode>((int64_t)1, __FILE__, __LINE__));
  return ok;
}

void ASTFunctions::markDomains(
    const ASTNode &tree,
    const std::map<std::string, std::vector<ASTNode>> &importTrees) {
  if (!tree) {
    return;
  }
  auto forEachDeclaration =
      [&](const std::function<void(const std::shared_ptr<DeclarationNode> &,
                                   bool imported)> &visit) {
        auto visitNodes = [&](const std::vector<ASTNode> &nodes,
                              bool imported) {
          for (const auto &node : nodes) {
            if (node && node->getNodeType() == AST::Declaration) {
              visit(std::static_pointer_cast<DeclarationNode>(node), imported);
            }
          }
        };
        visitNodes(tree->getChildren(), false);
        for (const auto &import : importTrees) {
          visitNodes(import.second, true);
        }
      };

  // The types by their declaration's name, which inherits: uses
  struct Type {
    std::string typeName;
    std::vector<std::string> inherits;
  };
  std::map<std::string, Type> types;
  forEachDeclaration([&](const std::shared_ptr<DeclarationNode> &decl, bool) {
    if (decl->getEntityType() != "type") {
      return;
    }
    auto typeName = decl->getPropertyValue("typeName");
    if (!typeName || typeName->getNodeType() != AST::String) {
      return;
    }
    Type type;
    type.typeName =
        std::static_pointer_cast<ValueNode>(typeName)->getStringValue();
    if (auto inherits = decl->getPropertyValue("inherits")) {
      if (inherits->getNodeType() == AST::List) {
        for (const auto &parent : inherits->getChildren()) {
          type.inherits.push_back(ASTQuery::getNodeName(parent));
        }
      } else {
        type.inherits.push_back(ASTQuery::getNodeName(inherits));
      }
    }
    types.emplace(decl->getName(), std::move(type));
  });
  std::set<std::string> domainTypes;     // by declaration name
  std::set<std::string> domainTypeNames; // as declarations use them
  for (const auto &[name, type] : types) {
    if (type.typeName == "_domainDefinition") {
      domainTypes.insert(name);
      domainTypeNames.insert(type.typeName);
    }
  }
  for (bool changed = true; changed;) {
    changed = false;
    for (const auto &[name, type] : types) {
      if (domainTypes.count(name)) {
        continue;
      }
      for (const auto &parent : type.inherits) {
        if (domainTypes.count(parent)) {
          domainTypes.insert(name);
          domainTypeNames.insert(type.typeName);
          changed = true;
          break;
        }
      }
    }
  }

  std::string rootDomain;
  forEachDeclaration([&](const std::shared_ptr<DeclarationNode> &decl,
                         bool imported) {
    if (domainTypeNames.count(decl->getEntityType())) {
      decl->setCompilerProperty(
          "isDomain", std::make_shared<ValueNode>(true, __FILE__, __LINE__));
    }
    if (rootDomain.empty() && imported && ASTQuery::isOneShotDomain(decl)) {
      auto parent = decl->getPropertyValue("parentDomain");
      if (!parent || parent->getNodeType() == AST::None) {
        rootDomain = decl->getName();
      }
    }
  });
  if (!rootDomain.empty()) {
    tree->setCompilerProperty(
        "rootDomain",
        std::make_shared<ValueNode>(rootDomain, __FILE__, __LINE__));
  }
}

bool ASTFunctions::resolveInheritance(ASTNode tree) {
  bool ok = true;
  for (const auto &node : tree->getChildren()) {
    if (node->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      ok &= ASTFunctions::resolveDeclarationInheritance(decl, tree);
    }
  }
  return ok;
}

void ASTFunctions::insertDependentTypes(
    std::shared_ptr<DeclarationNode> typeDeclaration,
    std::map<std::string, std::vector<ASTNode>> &externalNodes, ASTNode tree,
    std::set<const void *> *processedTypes) {
  if (!typeDeclaration) {
    return;
  }
  std::set<const void *> localProcessed;
  if (!processedTypes) {
    processedTypes = &localProcessed;
  }
  if (processedTypes->count(typeDeclaration.get()) > 0) {
    return;
  }
  processedTypes->insert(typeDeclaration.get());

  std::vector<std::shared_ptr<DeclarationNode>> blockList;
  //    std::shared_ptr<DeclarationNode> existingDecl =
  //    ASTQuery::findTypeDeclaration(typeDeclaration, ScopeStack(),
  //    m_tree);
  for (auto it = externalNodes.begin(); it != externalNodes.end(); it++) {
    // To avoid redundant checking here we should mark nodes that have already
    // been processed
    auto inheritedTypes = ASTQuery::getInheritedTypes(
        typeDeclaration, {{nullptr, it->second}}, tree);

    for (const auto &inheritedType : inheritedTypes) {
      const auto &children = tree->getChildren();
      bool alreadyInTree = std::any_of(
          children.begin(), children.end(), [&](const ASTNode &child) {
            if (child == inheritedType) {
              return true;
            }
            if (child && child->getNodeType() == AST::Declaration) {
              auto cd = std::static_pointer_cast<DeclarationNode>(child);
              return cd->getName() == inheritedType->getName() &&
                     cd->getEntityType() == inheritedType->getEntityType();
            }
            return false;
          });
      if (!alreadyInTree) {
        tree->addChild(inheritedType);
        auto findPos =
            std::find(it->second.begin(), it->second.end(), inheritedType);
        if (findPos != it->second.end()) {
          it->second.erase(findPos);
        }
      }
      insertDependentTypes(inheritedType, externalNodes, tree, processedTypes);
    }
  }
}

namespace {
using ObjectMap = std::map<std::string, std::vector<ASTNode>>;

std::string frameworkOf(const ASTNode &node) {
  ASTNode frameworkNode = node->getCompilerProperty("framework");
  if (frameworkNode && frameworkNode->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(frameworkNode)->getStringValue();
  }
  return std::string();
}

// Whether one of two declarations is qualified with `_at` (Name@Domain) and
// the other is not.
bool atPresenceDiffers(const ASTNode &a, const ASTNode &b) {
  return (a->getCompilerProperty("_at") != nullptr) !=
         (b->getCompilerProperty("_at") != nullptr);
}

// Whether a declaration found in the tree has a different `_at` than `used`:
// one has it and the other doesn't, or their names differ (or aren't names).
bool atDiffers(const ASTNode &existing, const ASTNode &used) {
  ASTNode existingAt = existing->getCompilerProperty("_at");
  ASTNode usedAt = used->getCompilerProperty("_at");
  if (existingAt && usedAt) {
    if (existingAt->getNodeType() == AST::String &&
        usedAt->getNodeType() == AST::String) {
      return std::static_pointer_cast<ValueNode>(existingAt)->getStringValue() !=
             std::static_pointer_cast<ValueNode>(usedAt)->getStringValue();
    }
    return true;
  }
  return existingAt || usedAt;
}

// Declarations named like `node` among the objects still to insert. They are
// taken out of `objects` so each is inserted once.
std::vector<std::shared_ptr<DeclarationNode>>
takeMatchingObjects(const ASTNode &node, ObjectMap &objects,
                    const std::string &framework) {
  std::vector<std::shared_ptr<DeclarationNode>> found;
  for (auto &group : objects) {
    auto matching = ASTQuery::findAllDeclarations(
        ASTQuery::getNodeName(node), {{nullptr, group.second}}, nullptr,
        node->getNamespaceList(), framework);
    for (const auto &newDecl : matching) {
      if (std::find(found.begin(), found.end(), newDecl) == found.end()) {
        found.push_back(newDecl);
        auto pos = std::find(group.second.begin(), group.second.end(), newDecl);
        if (pos != group.second.end()) {
          group.second.erase(pos);
        }
      }
    }
  }
  return found;
}
} // namespace

void ASTFunctions::insertRequiredObjectsForNode(
    ASTNode node, std::map<std::string, std::vector<ASTNode>> &objects,
    ASTNode tree, ScopeStack *platformScope, std::string currentFramework,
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

  auto insertFor = [&](const ASTNode &child, const std::string &framework) {
    insertRequiredObjectsForNode(child, objects, tree, platformScope, framework,
                                 processedNodes);
  };

  switch (node->getNodeType()) {
  case AST::List:
    for (const ASTNode &child : node->getChildren()) {
      insertFor(child, currentFramework);
    }
    break;
  case AST::Stream: {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    insertFor(stream->getLeft(), currentFramework);
    insertFor(stream->getRight(), currentFramework);
    break;
  }
  case AST::Expression: {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->isUnary()) {
      insertFor(expr->getValue(), currentFramework);
    } else {
      insertFor(expr->getLeft(), currentFramework);
      insertFor(expr->getRight(), currentFramework);
    }
    break;
  }
  case AST::Property:
    insertFor(std::static_pointer_cast<PropertyNode>(node)->getValue(),
              currentFramework);
    break;
  case AST::Function:
    insertForFunction(std::static_pointer_cast<FunctionNode>(node), objects,
                      tree, platformScope, currentFramework, processedNodes);
    break;
  case AST::Declaration:
  case AST::ArrayDeclaration:
    insertForDeclaration(std::static_pointer_cast<DeclarationNode>(node),
                         objects, tree, platformScope, currentFramework,
                         processedNodes);
    break;
  case AST::Entity:
  case AST::Array: {
    canonicalizeQualifier(node, currentContext(), tree, objects);
    // Only entities are checked for `_at`: arrays never have one (the parser
    // rejects both Name@Domain[n] and Arr[i]@Domain), so an array reference
    // must not be turned away by a same-named declaration that has one.
    const bool checkAt = node->getNodeType() == AST::Entity;
    auto declaration = ASTQuery::findDeclarationByName(
        ASTQuery::getNodeName(node), {}, tree, node->getNamespaceList(),
        currentFramework);
    if (declaration && checkAt && atPresenceDiffers(declaration, node)) {
      declaration = nullptr;
    }
    if (declaration) {
      break;
    }
    for (const auto &usedEntity :
         takeMatchingObjects(node, objects, currentFramework)) {
      const std::string framework = frameworkOf(usedEntity);
      // A declaration's package is its namespaceTree (getNamespaceList() is
      // a reference's qualifier, empty on declarations): with it a root
      // `Gain` is not mistaken for an already inserted `Pkg::Gain`.
      auto existing = ASTQuery::findDeclarationByName(
          ASTQuery::getNodeName(usedEntity), {}, tree,
          declaredNamespace(usedEntity, framework), framework);
      if (existing && checkAt && atPresenceDiffers(existing, usedEntity)) {
        existing = nullptr;
      }
      if (!existing) {
        tree->addChild(usedEntity);
      }
      insertFor(usedEntity, "");
    }
    break;
  }
  default:
    break;
  }
}

void ASTFunctions::insertForFunction(
    std::shared_ptr<FunctionNode> func,
    std::map<std::string, std::vector<ASTNode>> &objects, ASTNode tree,
    ScopeStack *platformScope, std::string currentFramework,
    std::set<const void *> *processedNodes) {
  canonicalizeQualifier(func, currentContext(), tree, objects);
  ScopeStack localScope;
  ScopeStack *effectiveScope = platformScope ? platformScope : &localScope;
  std::vector<std::shared_ptr<DeclarationNode>> usedDecls;
  for (const auto &group : objects) {
    // for now, insert all declarations from all frameworks.
    // FIXME check outer domain and framework to only import needed modules
    effectiveScope->push_back({nullptr, group.second});
    auto alldecls = ASTQuery::findAllDeclarations(
        ASTQuery::getNodeName(func), *effectiveScope, nullptr,
        func->getNamespaceList(), currentFramework);
    effectiveScope->pop_back();
    for (const auto &decl : alldecls) {
      // TODO we should filter here to only bring in the ones that are
      // needed according to the required types.
      if (std::find(usedDecls.begin(), usedDecls.end(), decl) ==
          usedDecls.end()) {
        usedDecls.push_back(decl);
      }
    }
  }
  // Declarations of blocks used in the call's properties
  for (const auto &property : func->getProperties()) {
    insertRequiredObjectsForNode(property->getValue(), objects, tree,
                                 platformScope, currentFramework,
                                 processedNodes);
  }
  for (const auto &usedDecl : usedDecls) {
    // Declarations don't have a namespace, but they can be imported into one.
    // This is written into the namespaceTree property.
    const std::string framework = frameworkOf(usedDecl);
    auto existing = ASTQuery::findDeclarationByName(
        ASTQuery::getNodeName(usedDecl), ScopeStack(), tree,
        declaredNamespace(usedDecl, framework), framework);
    if (!existing || atDiffers(existing, usedDecl)) {
      tree->addChild(usedDecl);
    }
    insertRequiredObjectsForNode(usedDecl, objects, tree, platformScope,
                                 framework, processedNodes);
  }
}

void ASTFunctions::insertForDeclaration(
    std::shared_ptr<DeclarationNode> declaration,
    std::map<std::string, std::vector<ASTNode>> &objects, ASTNode tree,
    ScopeStack *platformScope, std::string currentFramework,
    std::set<const void *> *processedNodes) {
  // Names in a library declaration's body resolve against its own file's
  // imports and package.
  ContextGuard context(declaration);

  // Every property is walked, `constraints` included: a constraint may call
  // library functions, which must be inserted too.
  for (const auto &property : declaration->getProperties()) {
    insertRequiredObjectsForNode(property->getValue(), objects, tree,
                                 platformScope, currentFramework,
                                 processedNodes);
  }

  // Insert the declaration's type when the tree doesn't have it yet
  const std::string framework = frameworkOf(declaration);
  const std::string typeName = declaration->getEntityType();
  for (auto &group : objects) {
    // FIXME get namespaces for declaration, not objects to insert
    auto existingTypeDecl = ASTQuery::findTypeDeclarationByName(
        typeName, {}, tree, {group.first}, framework);
    ScopeStack localScope;
    ScopeStack *scope = platformScope ? platformScope : &localScope;
    scope->push_back({nullptr, group.second});
    auto typeDecl = ASTQuery::findTypeDeclarationByName(typeName, *scope,
                                                        nullptr, {}, framework);
    if (!typeDecl) { // try root namespace
      typeDecl =
          ASTQuery::findTypeDeclarationByName(typeName, *scope, nullptr, {});
    }
    scope->pop_back();
    if (typeDecl && !existingTypeDecl) {
      tree->addChild(typeDecl);
      // FIXME instead of removing we must make sure that objects are not
      // inserted in tree if already there
      insertRequiredObjectsForNode(typeDecl, objects, tree, scope, "",
                                   processedNodes);
      insertDependentTypes(typeDecl, objects, tree);
    }
  }

  if (declaration->getNodeType() == AST::ArrayDeclaration) {
    insertRequiredObjectsForNode(declaration->getArrayIndex()->index(), objects,
                                 tree, platformScope, framework,
                                 processedNodes);
  }
}

void ASTFunctions::fillDefaultProperties(ASTNode tree) {
  std::vector<ASTNode> nodes = tree->getChildren();
  for (const auto &node : nodes) {
    ASTFunctions::fillDefaultPropertiesForNode(node, tree->getChildren());
  }
}

ASTNode
ASTFunctions::getPortEntityDefault(DeclarationNode *portDecl,
                                  std::shared_ptr<DeclarationNode> moduleDecl) {
  // Ports have no default. It comes from the declaration of the bound block.
  auto blockNode = portDecl->getPropertyValue("entity");
  auto blocksNode = moduleDecl->getPropertyValue("entities");
  if (!blockNode || blockNode->getNodeType() != AST::Entity || !blocksNode) {
    return nullptr;
  }
  auto blockName = ASTQuery::getNodeName(blockNode);
  for (const auto &block : blocksNode->getChildren()) {
    if ((block->getNodeType() != AST::Declaration &&
         block->getNodeType() != AST::ArrayDeclaration) ||
        ASTQuery::getNodeName(block) != blockName) {
      continue;
    }
    auto blockDecl = std::static_pointer_cast<DeclarationNode>(block);
    for (const auto &property : blockDecl->getProperties()) {
      // Only defaults written in the source, and only literals: a default
      // naming another block refers to the module's scope, not the caller's.
      auto value = property->getValue();
      if (property->getName() == "default" && value &&
          !property->getCompilerProperty("defaultFilled") &&
          (value->getNodeType() == AST::Int ||
           value->getNodeType() == AST::Real ||
           value->getNodeType() == AST::Switch ||
           value->getNodeType() == AST::String ||
           value->getNodeType() == AST::List)) {
        return value->deepCopy();
      }
    }
  }
  return nullptr;
}

namespace {
bool hasProperty(const std::vector<std::shared_ptr<PropertyNode>> &properties,
                 const std::string &name) {
  for (const auto &property : properties) {
    if (property->getName() == name) {
      return true;
    }
  }
  return false;
}
} // namespace

void ASTFunctions::fillDefaultPropertiesForNode(
    ASTNode node, std::vector<ASTNode> scopeNodes) {
  if (!node) {
    return;
  }
  switch (node->getNodeType()) {
  case AST::Declaration:
  case AST::ArrayDeclaration:
    fillDeclarationDefaults(std::static_pointer_cast<DeclarationNode>(node),
                            scopeNodes);
    break;
  case AST::Function:
    fillFunctionDefaults(std::static_pointer_cast<FunctionNode>(node),
                         scopeNodes);
    break;
  case AST::List:
  case AST::Expression:
  case AST::Stream:
    for (const ASTNode &child : node->getChildren()) {
      fillDefaultPropertiesForNode(child, scopeNodes);
    }
    break;
  default:
    break;
  }
}

void ASTFunctions::fillDeclarationDefaults(
    std::shared_ptr<DeclarationNode> destBlock,
    const std::vector<ASTNode> &scopeNodes) {
  std::vector<std::shared_ptr<PropertyNode>> blockProperties =
      destBlock->getProperties();
  auto typeProperties = ASTQuery::getPortsForType(
      destBlock->getEntityType(), {{nullptr, scopeNodes}}, nullptr,
      destBlock->getNamespaceList(), frameworkOf(destBlock));
  if (typeProperties.empty()) {
    LOG_ERROR() << "ERROR: fillDefaultPropertiesForNode() No type definition for "
                << destBlock->getEntityType() << std::endl;
    return;
  }
  for (const auto &property : blockProperties) {
    fillDefaultPropertiesForNode(property->getValue(), scopeNodes);
  }
  for (const ASTNode &propertyListMember : typeProperties) {
    assert(propertyListMember->getNodeType() == AST::Declaration);
    auto portDescription =
        std::static_pointer_cast<DeclarationNode>(propertyListMember);
    ASTNode propName = portDescription->getPropertyValue("name");
    assert(propName->getNodeType() == AST::String);
    std::string propertyName =
        std::static_pointer_cast<ValueNode>(propName)->getStringValue();
    ASTNode defaultValueNode = portDescription->getPropertyValue("default");
    if (hasProperty(blockProperties, propertyName) || !defaultValueNode) {
      continue;
    }
    auto newProperty = std::make_shared<PropertyNode>(
        propertyName, defaultValueNode->deepCopy(),
        portDescription->getFilename().data(), portDescription->getLine());
    // Not written in the source, so allowed for read only properties
    newProperty->setCompilerProperty(
        "defaultFilled", std::make_shared<ValueNode>(true, __FILE__, __LINE__));
    destBlock->addProperty(newProperty);
  }
}

void ASTFunctions::fillFunctionDefaults(std::shared_ptr<FunctionNode> destFunc,
                                        const std::vector<ASTNode> &scopeNodes) {
  std::shared_ptr<DeclarationNode> functionModule =
      ASTQuery::findDeclarationByName(destFunc->getName(),
                                      {{nullptr, scopeNodes}}, nullptr,
                                      destFunc->getNamespaceList());
  // Platform modules have no defaults to fill
  // TODO use isCodeGenerator
  if (!functionModule || (functionModule->getEntityType() != "module" &&
                          functionModule->getEntityType() != "reaction" &&
                          functionModule->getEntityType() != "loop")) {
    return;
  }
  if (!functionModule->getPropertyValue("ports")) {
    LOG_ERROR() << "ERROR: fillDefaultProperties() No ports definition for "
                << destFunc->getName() << std::endl;
    return;
  }
  std::vector<std::shared_ptr<PropertyNode>> blockProperties =
      destFunc->getProperties();
  for (const auto &property : blockProperties) {
    fillDefaultPropertiesForNode(property->getValue(), scopeNodes);
  }
  for (const ASTNode &propertyListMember :
       functionModule->getPropertyValue("ports")->getChildren()) {
    assert(propertyListMember->getNodeType() == AST::Declaration);
    DeclarationNode *propertyDecl =
        static_cast<DeclarationNode *>(propertyListMember.get());
    auto propertyNameValue = propertyDecl->getPropertyValue("name");
    if (propertyDecl->getEntityType().substr(0, 8) != "property" ||
        !propertyNameValue || propertyNameValue->getNodeType() != AST::String) {
      continue;
    }
    std::string propertyName =
        std::static_pointer_cast<ValueNode>(propertyNameValue)->getStringValue();
    if (hasProperty(blockProperties, propertyName)) {
      continue;
    }
    if (ASTNode defaultValueNode =
            getPortEntityDefault(propertyDecl, functionModule)) {
      destFunc->addProperty(std::make_shared<PropertyNode>(
          propertyName, defaultValueNode, propertyDecl->getFilename().data(),
          propertyDecl->getLine()));
    }
  }
}

void ASTFunctions::processAnoymousDeclarations(ASTNode tree) {
  auto newDecls = ASTFunctions::processAnonDeclsForScope(tree->getChildren());

  for (const auto &node : newDecls) {
    tree->addChild(node);
  }
}

void ASTFunctions::resolveConstants(ASTNode tree) {
  for (const auto &node : tree->getChildren()) {
    resolveConstantsInNode(node, {}, tree);
  }
}

std::shared_ptr<ListNode>
resolveStreamArray(std::shared_ptr<StreamNode> stream,
                   std::shared_ptr<DeclarationNode> decl, int64_t i) {
  auto newStreamList = std::make_shared<ListNode>(__FILE__, __LINE__);
  StreamNodeIterator it(stream);
  StreamNodeBuilder builder;
  auto node = it.next();
  while (node) {
    if (node->getNodeType() == AST::MemberAccess) {
      auto pp = std::static_pointer_cast<MemberAccessNode>(node);
      if (pp->getEntity() == "") {
        auto pv = decl->getPropertyValue(pp->getPropertyName());
        if (pv) {
          if (pv->getNodeType() == AST::List) {
            auto listElems = pv->getChildren();
            builder.addNode(listElems[i]);
          } else {
            builder.addNode(pv);
          }
        } else {
          LOG_ERROR() << "Port property not existent for expansion."
                      << std::endl;
        }
      } else {
        LOG_ERROR() << "Substition in streams for member accesses "
                       "in array declarations only supported for "
                       "internal ports."
                    << std::endl;
        builder.addNode(node);
      }
    } else {
      builder.addNode(node);
    }
    node = it.next();
  }
  newStreamList->addChild(builder.build());

  return newStreamList;
}

namespace {
// Replaces each `streams` entry of a code generator array with one copy per
// element of the array.
void expandStreamArray(const std::shared_ptr<DeclarationNode> &decl,
                       const std::shared_ptr<PropertyNode> &property) {
  // FIXME verify that decl inherits from _CodeGenerator
  size_t arraySize = 0;
  for (const ASTNode &expr :
       decl->getArrayIndex()->getChildren()[0]->getChildren()) {
    if (expr->getNodeType() == AST::Int) {
      arraySize = std::static_pointer_cast<ValueNode>(expr)->getIntValue();
    }
  }
  auto value = property->getValue();
  if (value->getNodeType() == AST::Stream) {
    return; // A single stream is left as written (not expanded per element).
  }
  if (value->getNodeType() != AST::List) {
    LOG_ERROR() << "unexpected node type when processing stream node: "
                << AST::toText(value) << std::endl;
    return;
  }
  auto newStreams = std::make_shared<ListNode>(__FILE__, __LINE__);
  for (const auto &streamNode : value->getChildren()) {
    if (streamNode->getNodeType() == AST::Stream) {
      auto stream = std::static_pointer_cast<StreamNode>(streamNode);
      for (size_t i = 0; i < arraySize; i++) {
        newStreams->addChild(resolveStreamArray(stream, decl, i));
      }
    } else if (streamNode->getNodeType() == AST::List) {
      // Already expanded by an earlier pass: keep it.
      newStreams->addChild(streamNode);
    } else {
      LOG_ERROR() << "unexpected node type when processing stream node: "
                  << AST::toText(streamNode) << std::endl;
      newStreams->addChild(streamNode);
    }
  }
  property->replaceValue(newStreams);
}

// A rate written as an expression or member access becomes its value, which
// remembers where it came from.
void foldRate(const std::shared_ptr<PropertyNode> &property,
              ScopeStack &scope, ASTNode tree) {
  ASTNode value = property->getValue();
  if (property->getName() != "rate" || !value ||
      (value->getNodeType() != AST::Expression &&
       value->getNodeType() != AST::MemberAccess)) {
    return;
  }
  std::vector<LangError> rateErrors;
  double rateVal = ASTFunctions::evaluateConstReal(value, scope, tree,
                                                   &rateErrors);
  if (rateErrors.empty()) {
    auto rateNode = std::make_shared<ValueNode>(
        rateVal, value->getFilename().c_str(), value->getLine());
    rateNode->setCompilerProperty("resolvedFrom", value);
    property->replaceValue(rateNode);
  }
}
} // namespace

std::shared_ptr<ValueNode> ASTFunctions::reduceIfExpression(const ASTNode &node,
                                                            ScopeStack &scope,
                                                            ASTNode tree) {
  if (!node || node->getNodeType() != AST::Expression) {
    return nullptr;
  }
  return reduceConstExpression(std::static_pointer_cast<ExpressionNode>(node),
                               scope, tree);
}

void ASTFunctions::resolveConstantsInNode(ASTNode node, ScopeStack scope,
                                          ASTNode tree) {
  if (!node) {
    return;
  }
  switch (node->getNodeType()) {
  case AST::Stream: {
    auto stream = std::static_pointer_cast<StreamNode>(node);
    resolveConstantsInNode(stream->getLeft(), scope, tree);
    if (auto newValue = resolveStreamSource(stream->getLeft(), scope, tree)) {
      stream->setLeft(newValue);
    }
    resolveConstantsInNode(stream->getRight(), scope, tree);
    break;
  }
  case AST::Function:
    for (const auto &property :
         std::static_pointer_cast<FunctionNode>(node)->getProperties()) {
      resolveConstantsInNode(property->getValue(), scope, tree);
      if (auto newValue = resolveConstant(property->getValue(), scope, tree)) {
        property->replaceValue(newValue);
      }
    }
    break;
  case AST::Declaration:
  case AST::ArrayDeclaration:
    resolveConstantsInDeclaration(std::static_pointer_cast<DeclarationNode>(node),
                                  scope, tree);
    break;
  case AST::Expression: {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->isUnary()) {
      resolveConstantsInNode(expr->getValue(), scope, tree);
      if (auto newValue = reduceIfExpression(expr->getValue(), scope, tree)) {
        expr->replaceValue(newValue);
      }
    } else {
      resolveConstantsInNode(expr->getLeft(), scope, tree);
      resolveConstantsInNode(expr->getRight(), scope, tree);
      if (auto newValue = reduceIfExpression(expr->getLeft(), scope, tree)) {
        expr->replaceLeft(newValue);
      }
      if (auto newValue = reduceIfExpression(expr->getRight(), scope, tree)) {
        expr->replaceRight(newValue);
      }
    }
    break;
  }
  case AST::List: {
    std::map<ASTNode, ASTNode> replaceMap;
    for (const ASTNode &element : node->getChildren()) {
      resolveConstantsInNode(element, scope, tree);
      std::shared_ptr<ValueNode> newValue =
          element->getNodeType() == AST::Expression
              ? reduceIfExpression(element, scope, tree)
              : resolveConstant(element, scope, tree);
      if (newValue) {
        replaceMap[element] = newValue;
      }
    }
    auto list = std::static_pointer_cast<ListNode>(node);
    for (auto &values : replaceMap) {
      list->replaceMember(values.second, values.first);
    }
    break;
  }
  case AST::Array:
    resolveConstantsInNode(std::static_pointer_cast<ArrayNode>(node)->index(),
                           scope, tree);
    break;
  default:
    break;
  }
}

ASTNode ASTFunctions::resolveStreamSource(const ASTNode &left,
                                          ScopeStack &scope, ASTNode tree) {
  switch (left->getNodeType()) {
  case AST::Expression:
    return reduceIfExpression(left, scope, tree);
  case AST::Entity:
  case AST::Array:
    return resolveConstant(left, scope, tree);
  case AST::MemberAccess: {
    auto propertyNode = std::static_pointer_cast<MemberAccessNode>(left);
    auto entityDecl =
        ASTQuery::findDeclarationByName(propertyNode->getEntity(), scope, tree);
    // Private properties stay member accesses, so that later passes
    // report them instead of reading the declaration's value
    if (!entityDecl ||
        !ASTQuery::isPublicProperty(entityDecl, propertyNode->getPropertyName(),
                                    scope, tree)) {
      return nullptr;
    }
    ASTNode property =
        entityDecl->getPropertyValue(propertyNode->getPropertyName());
    if (!property) {
      auto propDecl = ASTQuery::findPropertyDeclaration(
          entityDecl, propertyNode->getPropertyName(), scope, tree);
      if (propDecl) {
        property = propDecl->getPropertyValue("default");
      }
    }
    if (!property) {
      return nullptr;
    }
    // A property naming another entity stands for it; its value replaces it
    // when it is constant.
    if (property->getNodeType() == AST::Entity ||
        property->getNodeType() == AST::Array) {
      if (auto newValue = resolveConstant(property, scope, tree)) {
        return newValue;
      }
      return property;
    }
    return resolveConstant(left, scope, tree);
  }
  default:
    return nullptr;
  }
}

void ASTFunctions::resolveConstantsInDeclaration(
    std::shared_ptr<DeclarationNode> decl, ScopeStack &scope, ASTNode tree) {
  // A typeClass lists names: a group of constants is an enumeration whose
  // members must keep their names, not turn into their values.
  if (decl->getEntityType() == "typeClass") {
    return;
  }
  // The entities of a code generator are in scope for its properties
  // TODO namespaces
  ASTNode internalBlocks = decl->getPropertyValue("entities");
  if (internalBlocks && internalBlocks->getNodeType() == AST::List &&
      ASTQuery::isCodeGenerator(
          ASTQuery::findDeclarationByName(decl->getName(), scope, tree, {}),
          scope, tree)) {
    scope.push_back({decl, internalBlocks->getChildren()});
  }
  const std::string frameworkName = frameworkOf(decl);
  for (const auto &property : decl->getProperties()) {
    if (property->getName() == "streams" &&
        decl->getNodeType() == AST::ArrayDeclaration) {
      expandStreamArray(decl, property);
      continue;
    }
    if (property->getName() == "constraints") {
      // A constraint is self-contained: only the callable's own constants are
      // folded, so a name from outside stays a name and validation reports it.
      static const ASTNode noTree = std::make_shared<AST>();
      resolveConstantsInNode(property->getValue(),
                             {{decl, ASTQuery::getModuleEntities(decl)}},
                             noTree);
      continue;
    }
    foldRate(property, scope, tree);
    resolveConstantsInNode(property->getValue(), scope, tree);
    std::shared_ptr<ValueNode> newValue =
        resolveConstant(property->getValue(), scope, tree, frameworkName);
    if (!newValue) {
      // try to resolve on global namespace
      newValue = resolveConstant(property->getValue(), scope, tree);
    }
    if (newValue) {
      property->replaceValue(newValue);
    }
  }
  if (decl->getNodeType() == AST::ArrayDeclaration) {
    resolveConstantsInNode(decl->getArrayIndex()->index(), scope, tree);
  }
}

ASTNode
ASTFunctions::resolveMemberAccessForDecl(std::shared_ptr<DeclarationNode> decl,
                                         ScopeStack scopeStack, ASTNode tree) {
  ASTNode out;
  for (const auto &prop : decl->getProperties()) {
    auto propValue = prop->getValue();
    // TODO verify that decl inherits from _CodeGeneration
    if (prop->getName() == "streams") {
      if (propValue->getNodeType() == AST::List) {
        // for()
      }
    }
  }
  return out;
}

std::shared_ptr<ValueNode>
ASTFunctions::resolveConstant(ASTNode value, ScopeStack scope, ASTNode tree,
                              std::string framework) {
  std::shared_ptr<ValueNode> newValue = nullptr;
  if (value->getNodeType() == AST::Expression) {
    std::shared_ptr<ExpressionNode> expr =
        std::static_pointer_cast<ExpressionNode>(value);
    newValue = reduceConstExpression(expr, scope, tree);
    if (newValue) {
      newValue->setCompilerProperty("resolvedFrom", expr);
    }
    return newValue;
  } else if (value->getNodeType() == AST::Entity) {
    EntityNode *name = static_cast<EntityNode *>(value.get());
    std::shared_ptr<DeclarationNode> decl = ASTQuery::findDeclarationByName(
        name->getName(), scope, tree, name->getNamespaceList(), framework);
    if (decl && decl->getNodeType() == AST::Declaration &&
        ASTQuery::isConstant(decl, scope, tree)) { // Size == 1
      //            string namespaceValue = name->getScopeAt(0);
      ASTNode declarationNamespace = decl->getPropertyValue("namespace");
      //            if (namespaceValue.size() == 0 || namespaceValue)
      ASTNode blockValue = decl->getPropertyValue("value");
      if (blockValue->getNodeType() == AST::Int ||
          blockValue->getNodeType() == AST::Real ||
          blockValue->getNodeType() == AST::String) {
        blockValue = blockValue->deepCopy();
        blockValue->setCompilerProperty("resolvedFrom", decl);
        return std::static_pointer_cast<ValueNode>(blockValue);
      }
      newValue = ASTFunctions::resolveConstant(decl->getPropertyValue("value"),
                                               scope, tree, framework);
      return newValue;
    }
  } else if (value->getNodeType() == AST::Array) {
    // An element of a constant array with a constant index
    auto arrayNode = std::static_pointer_cast<ArrayNode>(value);
    auto index = arrayNode->index();
    std::shared_ptr<DeclarationNode> decl = ASTQuery::findDeclarationByName(
        arrayNode->getName(), scope, tree, arrayNode->getNamespaceList(),
        framework);
    if (decl && decl->getNodeType() == AST::ArrayDeclaration &&
        ASTQuery::isConstant(decl, scope, tree) && index &&
        index->getChildren().size() == 1) {
      std::vector<LangError> errors;
      int64_t i = evaluateConstInteger(index->getChildren().at(0), scope, tree,
                                       &errors);
      ASTNode values = decl->getPropertyValue("value");
      if (errors.empty() && values && values->getNodeType() == AST::List &&
          i >= 0 && i < static_cast<int64_t>(values->getChildren().size())) {
        ASTNode element = values->getChildren().at(i);
        if (element->getNodeType() == AST::Int ||
            element->getNodeType() == AST::Real ||
            element->getNodeType() == AST::String) {
          element = element->deepCopy();
          element->setCompilerProperty("resolvedFrom", decl);
          return std::static_pointer_cast<ValueNode>(element);
        }
      }
    }
  } else if (value->getNodeType() == AST::MemberAccess) {
    MemberAccessNode *propertyNode =
        static_cast<MemberAccessNode *>(value.get());
    std::shared_ptr<DeclarationNode> entityDecl =
        ASTQuery::findDeclarationByName(propertyNode->getEntity(), scope, tree);
    // The size of a declared array (Squares.size) is a constant
    if (entityDecl && entityDecl->getNodeType() == AST::ArrayDeclaration &&
        propertyNode->getPropertyName() == "size") {
      std::vector<LangError> sizeErrors;
      const int64_t size =
          evaluateConstInteger(value, scope, tree, &sizeErrors);
      if (sizeErrors.empty()) {
        auto sizeValue = std::make_shared<ValueNode>(
            size, value->getFilename().c_str(), value->getLine());
        // From the member: the size is no array
        sizeValue->setCompilerProperty("resolvedFrom", value);
        return sizeValue;
      }
    }
    if (entityDecl &&
        ASTQuery::isPublicProperty(entityDecl, propertyNode->getPropertyName(),
                                   scope, tree)) {
      ASTNode propertyValue =
          entityDecl->getPropertyValue(propertyNode->getPropertyName());
      if (!propertyValue) {
        auto propDecl = ASTQuery::findPropertyDeclaration(
            entityDecl, propertyNode->getPropertyName(), scope, tree);
        if (propDecl) {
          propertyValue = propDecl->getPropertyValue("default");
        }
      }
      // The value comes from the member, not the entity: AudioDom.rate is a
      // number, not a domain. A value that came from a named constant keeps
      // the constant as its origin.
      auto keepOrigin = [&](const ASTNode &resolved) {
        if (!resolved->getCompilerProperty("resolvedFrom")) {
          resolved->setCompilerProperty("resolvedFrom", value);
        }
      };
      if (propertyValue) {
        if (propertyValue->getNodeType() == AST::Int ||
            propertyValue->getNodeType() == AST::Real ||
            propertyValue->getNodeType() == AST::String) {
          propertyValue = propertyValue->deepCopy();
          keepOrigin(propertyValue);
          return std::static_pointer_cast<ValueNode>(propertyValue);
        }
        auto resolvedProp =
            ASTFunctions::resolveConstant(propertyValue, scope, tree, framework);
        if (resolvedProp) {
          keepOrigin(resolvedProp);
          return resolvedProp;
        }
      }
    }
  }
  return nullptr;
}

std::shared_ptr<ValueNode>
ASTFunctions::reduceConstExpression(std::shared_ptr<ExpressionNode> expr,
                                    ScopeStack scope, ASTNode tree) {
  ASTNode left = nullptr, right = nullptr;
  bool isConstant;

  if (!expr->isUnary()) {
    left = expr->getLeft();
  } else {
    left = expr->getValue();
  }

  std::shared_ptr<ValueNode> newValue = resolveConstant(left, scope, tree);
  if (newValue) {
    if (expr->isUnary()) {
      expr->replaceValue(newValue);
    } else {
      expr->replaceLeft(newValue);
    }
    left = newValue;
  }
  if (!expr->isUnary()) {
    right = expr->getRight();
    newValue = resolveConstant(right, scope, tree);
    if (newValue) {
      expr->replaceRight(newValue);
      right = newValue;
    }
    isConstant =
        (left->getNodeType() == AST::Int || left->getNodeType() == AST::Real) &&
        (right->getNodeType() == AST::Int || right->getNodeType() == AST::Real);
  } else {
    isConstant =
        (left->getNodeType() == AST::Int || left->getNodeType() == AST::Real);
  }

  if (isConstant) {
    std::shared_ptr<ValueNode> result = nullptr;
    switch (expr->getExpressionType()) {
    case ExpressionNode::Multiply:
      result = ASTRuntime::multiply(std::static_pointer_cast<ValueNode>(left),
                                    std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::Divide:
      result = ASTRuntime::divide(std::static_pointer_cast<ValueNode>(left),
                                  std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::Add:
      result = ASTRuntime::add(std::static_pointer_cast<ValueNode>(left),
                               std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::Subtract:
      result = ASTRuntime::subtract(std::static_pointer_cast<ValueNode>(left),
                                    std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::And:
      result =
          ASTRuntime::logicalAnd(std::static_pointer_cast<ValueNode>(left),
                                 std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::Or:
      result =
          ASTRuntime::logicalOr(std::static_pointer_cast<ValueNode>(left),
                                std::static_pointer_cast<ValueNode>(right));
      break;
    case ExpressionNode::UnaryMinus:
      result =
          ASTRuntime::unaryMinus(std::static_pointer_cast<ValueNode>(left));
      break;
    case ExpressionNode::LogicalNot:
      result =
          ASTRuntime::logicalNot(std::static_pointer_cast<ValueNode>(left));
      break;
    default:
      assert(0 == 1); // Should never get here
      break;
    }
    if (result) {
      return result;
    }
  }
  return nullptr;
}

int64_t ASTFunctions::evaluateConstInteger(ASTNode node, ScopeStack scope,
                                           ASTNode tree,
                                           std::vector<LangError> *errors) {
  int64_t result = 0;
  // No value to evaluate, such as an element of a constant that has none yet
  // (one filled by a stream while compiling)
  if (!node) {
    if (errors) {
      LangError error;
      error.type = LangError::InvalidType;
      errors->push_back(error);
    }
    return 0;
  }
  if (node->getNodeType() == AST::Int) {
    return static_cast<ValueNode *>(node.get())->getIntValue();
  } else if (node->getNodeType() == AST::Array) {
    // An element of a constant array: Arr[2]
    ArrayNode *arrayNode = static_cast<ArrayNode *>(node.get());
    ASTNode member;
    if (constArrayElement(arrayNode, scope, tree, errors, member)) {
      std::vector<LangError> internalErrors;
      auto integer = evaluateConstInteger(member, scope, tree, &internalErrors);
      if (internalErrors.empty()) {
        return integer;
      }
      LangError error;
      error.type = LangError::InvalidIndexType;
      error.lineNumber = arrayNode->index()->getLine();
      error.errorTokens.push_back(arrayNode->getName());
      addError(errors, error);
      return 0;
    }
    addError(errors, invalidTypeError(node, arrayNode->getName()));
  } else if (node->getNodeType() == AST::Entity) {
    std::shared_ptr<EntityNode> nameNode =
        std::static_pointer_cast<EntityNode>(node);
    std::shared_ptr<DeclarationNode> declaration =
        ASTQuery::findDeclarationByName(nameNode->getName(), scope, tree, nameNode->getNamespaceList());
    if (declaration && ASTQuery::isConstant(declaration, scope, tree)) {
      return evaluateConstInteger(declaration->getPropertyValue("value"), scope,
                                  tree, errors);
    }
    if (errors) {
      LangError error;
      error.type = LangError::InvalidType;
      error.lineNumber = node->getLine();
      error.errorTokens.push_back(nameNode->getName());
      errors->push_back(error);
    }
    return 0;
  } else if (node->getNodeType() == AST::MemberAccess) {
    // The size of a declared array (Squares.size), known while compiling.
    // A port's size (OutputPort.size) comes from what the call connects to,
    // so it is not a constant here.
    auto member = std::static_pointer_cast<MemberAccessNode>(node);
    if (member->getPropertyName() == "size") {
      auto declaration =
          ASTQuery::findDeclarationByName(member->getEntity(), scope, tree);
      if (declaration &&
          declaration->getNodeType() == AST::ArrayDeclaration) {
        std::vector<LangError> sizeErrors;
        const int size = ASTQuery::getEntityDeclaredSize(declaration, scope,
                                                         tree, &sizeErrors);
        if (sizeErrors.empty() && size >= 0) {
          return size;
        }
      }
    }
    if (errors) {
      LangError error;
      error.type = LangError::InvalidType;
      error.lineNumber = node->getLine();
      error.errorTokens.push_back(member->getEntity() + "." +
                                  member->getPropertyName());
      errors->push_back(error);
    }
    return 0;
  } else if (node->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->getExpressionType() == ExpressionNode::UnaryMinus) {
      return -evaluateConstInteger(expr->getValue(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Add) {
      return evaluateConstInteger(expr->getLeft(), scope, tree, errors) +
             evaluateConstInteger(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Subtract) {
      return evaluateConstInteger(expr->getLeft(), scope, tree, errors) -
             evaluateConstInteger(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Multiply) {
      return evaluateConstInteger(expr->getLeft(), scope, tree, errors) *
             evaluateConstInteger(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Divide) {
      int64_t denom =
          evaluateConstInteger(expr->getRight(), scope, tree, errors);
      if (denom != 0) {
        return evaluateConstInteger(expr->getLeft(), scope, tree, errors) /
               denom;
      }
    }
    return 0;
  } else {
    LangError error;
    error.type = LangError::InvalidType;
    error.lineNumber = node->getLine();
    error.errorTokens.push_back("");
    if (errors) {
      errors->push_back(error);
    }
  }
  return result;
}

double ASTFunctions::evaluateConstReal(ASTNode node, ScopeStack scope,
                                       ASTNode tree,
                                       std::vector<LangError> *errors) {
  double result = 0;
  if (!node) {
    addError(errors, invalidTypeError(node, ""));
    return 0.0;
  }
  if (node->getNodeType() == AST::Real) {
    return static_cast<ValueNode *>(node.get())->getRealValue();
  } else if (node->getNodeType() == AST::MemberAccess) {
    auto member = std::static_pointer_cast<MemberAccessNode>(node);
    auto declaration =
        ASTQuery::findDeclarationByName(member->getEntity(), scope, tree);
    if (declaration) {
      if (member->getPropertyName() == "size" &&
          declaration->getNodeType() == AST::ArrayDeclaration) {
        std::vector<LangError> sizeErrors;
        const int size = ASTQuery::getEntityDeclaredSize(declaration, scope,
                                                         tree, &sizeErrors);
        if (sizeErrors.empty() && size >= 0) {
          return static_cast<double>(size);
        }
      }
      ASTNode propVal =
          declaration->getPropertyValue(member->getPropertyName());
      if (propVal && propVal->getNodeType() != AST::None) {
        return evaluateConstReal(propVal, scope, tree, errors);
      }
    }
    if (errors) {
      LangError error;
      error.type = LangError::InvalidType;
      error.lineNumber = node->getLine();
      error.errorTokens.push_back(member->getEntity() + "." +
                                  member->getPropertyName());
      errors->push_back(error);
    }
    return 0.0;
  } else if (node->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(node);
    if (expr->getExpressionType() == ExpressionNode::UnaryMinus) {
      return -evaluateConstReal(expr->getValue(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Add) {
      return evaluateConstReal(expr->getLeft(), scope, tree, errors) +
             evaluateConstReal(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Subtract) {
      return evaluateConstReal(expr->getLeft(), scope, tree, errors) -
             evaluateConstReal(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Multiply) {
      return evaluateConstReal(expr->getLeft(), scope, tree, errors) *
             evaluateConstReal(expr->getRight(), scope, tree, errors);
    } else if (expr->getExpressionType() == ExpressionNode::Divide) {
      double denom = evaluateConstReal(expr->getRight(), scope, tree, errors);
      if (denom != 0.0) {
        return evaluateConstReal(expr->getLeft(), scope, tree, errors) / denom;
      }
    }
    return 0.0;
  } else if (node->getNodeType() == AST::Int) {
    return static_cast<ValueNode *>(node.get())->getIntValue();
  } else if (node->getNodeType() == AST::Array) {
    ASTNode member;
    if (constArrayElement(static_cast<ArrayNode *>(node.get()), scope, tree,
                          errors, member)) {
      return evaluateConstReal(member, scope, tree, errors);
    }
  } else if (node->getNodeType() == AST::Entity) {
    EntityNode *blockNode = static_cast<EntityNode *>(node.get());
    std::shared_ptr<DeclarationNode> declaration =
        ASTQuery::findDeclarationByName(blockNode->getName(), scope, tree,
                                        blockNode->getNamespaceList());
    if (!declaration) {
      addError(errors, undeclaredError(node, writtenName(*blockNode)));
    }
    if (declaration && declaration->getNodeType() == AST::Declaration) {
      ASTNode value = ASTQuery::getValueFromConstEntity(declaration.get());
      if (value && (value->getNodeType() == AST::Int ||
                    value->getNodeType() == AST::Real)) {
        return static_cast<ValueNode *>(value.get())->toReal();
      }
    }
  } else {
    addError(errors, invalidTypeError(node, ""));
  }
  return result;
}

std::string ASTFunctions::evaluateConstString(ASTNode node, ScopeStack scope,
                                              ASTNode tree,
                                              std::string currentFramework,
                                              std::vector<LangError> *errors) {
  std::string result;
  if (!node) {
    addError(errors, invalidTypeError(node, ""));
    return result;
  }
  if (node->getNodeType() == AST::String) {
    return std::static_pointer_cast<ValueNode>(node)->getStringValue();
  } else if (node->getNodeType() == AST::Array) {
    ASTNode member;
    if (constArrayElement(static_cast<ArrayNode *>(node.get()), scope, tree,
                          errors, member)) {
      return evaluateConstString(member, scope, tree, currentFramework, errors);
    }
  } else if (node->getNodeType() == AST::Entity) {
    auto blockNode = std::static_pointer_cast<EntityNode>(node);
    std::shared_ptr<DeclarationNode> declaration =
        ASTQuery::findDeclarationByName(blockNode->getName(), scope, tree,
                                        blockNode->getNamespaceList(),
                                        currentFramework);
    if (!declaration) {
      addError(errors, undeclaredError(node, writtenName(*blockNode)));
    }
    if (declaration && declaration->getNodeType() == AST::Declaration) {
      ASTNode value = ASTQuery::getValueFromConstEntity(declaration.get());
      if (value && (value->getNodeType() == AST::String ||
                    value->getNodeType() == AST::Int ||
                    value->getNodeType() == AST::Real)) {
        return std::static_pointer_cast<ValueNode>(value)->toString();
      }
    }
  } else if (node->getNodeType() == AST::MemberAccess) {
    MemberAccessNode *propertyNode =
        static_cast<MemberAccessNode *>(node.get());
    std::shared_ptr<DeclarationNode> entityDecl =
        ASTQuery::findDeclarationByName(propertyNode->getEntity(), scope, tree,
                                        {}, currentFramework);
    if (entityDecl &&
        ASTQuery::isPublicProperty(entityDecl, propertyNode->getPropertyName(),
                                   scope, tree)) {
      ASTNode propertyValue =
          entityDecl->getPropertyValue(propertyNode->getPropertyName());
      if (propertyValue) {
        if (propertyValue->getNodeType() == AST::String ||
            propertyValue->getNodeType() == AST::Int ||
            propertyValue->getNodeType() == AST::Real) {
          return std::static_pointer_cast<ValueNode>(propertyValue)->toString();
        }
      }
    }
  }
  if (node->getNodeType() == AST::String || node->getNodeType() == AST::Int ||
      node->getNodeType() == AST::Real) {
    return std::static_pointer_cast<ValueNode>(node)->toString();
  }
  addError(errors, invalidTypeError(node, ""));
  return result;
}

double ASTFunctions::getDefaultForTypeAsDouble(
    std::string type, std::string port, ScopeStack scope, ASTNode tree,
    std::vector<std::string> namespaces, std::vector<LangError> *errors) {
  double outValue = 0.0;
  ASTNode value = ASTFunctions::getDefaultPortValueForType(type, port, scope,
                                                           tree, namespaces);
  if (value) {
    outValue = ASTFunctions::evaluateConstReal(value, scope, tree, errors);
  }
  return outValue;
}

ASTNode
ASTFunctions::getDefaultPortValueForType(std::string type, std::string portName,
                                         ScopeStack scope, ASTNode tree,
                                         std::vector<std::string> namespaces) {
  auto ports = ASTQuery::getPortsForType(type, scope, tree, namespaces);
  if (ports.size() > 0) {
    for (const ASTNode &port : ports) {
      DeclarationNode *entityDecl = static_cast<DeclarationNode *>(port.get());
      assert(entityDecl->getNodeType() == AST::Declaration);
      assert(entityDecl->getEntityType() == "typeProperty");
      ASTNode platPortNameNode = entityDecl->getPropertyValue("name");
      ValueNode *platPortName =
          static_cast<ValueNode *>(platPortNameNode.get());
      assert(platPortName->getNodeType() == AST::String);
      if (platPortName->getStringValue() == portName) {
        ASTNode platPortDefault = entityDecl->getPropertyValue("default");
        if (platPortDefault) {
          return platPortDefault;
        }
      }
    }
  }
  return nullptr;
}

std::vector<ASTNode>
ASTFunctions::processAnonDeclsForScope(const std::vector<ASTNode> scopeTree) {
  std::vector<ASTNode> newDecls;
  for (const auto &node : scopeTree) {
    if (node->getNodeType() == AST::Stream) {
      auto streamDecls =
          extractStreamDeclarations(std::static_pointer_cast<StreamNode>(node));
      newDecls.insert(newDecls.end(), streamDecls.begin(), streamDecls.end());
    } else if (node->getNodeType() == AST::Declaration ||
               node->getNodeType() == AST::ArrayDeclaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(node);
      if (decl->getEntityType() == "reaction" ||
          decl->getEntityType() == "module" ||
          decl->getEntityType() == "loop") {
        auto streams = decl->getPropertyValue("streams");
        auto blocks = decl->getPropertyValue("entities");
        //          Q_ASSERT(streams && blocks);
        if (streams && blocks) {
          auto streamDecls = processAnonDeclsForScope(streams->getChildren());
          for (const auto &node : streamDecls) {
            blocks->addChild(node);
          }

          auto newInternalBlocks =
              ASTFunctions::processAnonDeclsForScope(blocks->getChildren());
          for (const auto &node : newInternalBlocks) {
            blocks->addChild(node);
          }
        }
      }
    }
  }

  return newDecls;
}

std::vector<std::shared_ptr<DeclarationNode>>
ASTFunctions::extractStreamDeclarations(std::shared_ptr<StreamNode> stream) {
  std::vector<std::shared_ptr<DeclarationNode>> streamDeclarations;
  std::shared_ptr<StreamNode> currentStream = stream;
  while (currentStream) {
    if (currentStream->getLeft() &&
        currentStream->getLeft()->getNodeType() == AST::Declaration) {
      auto decl =
          std::static_pointer_cast<DeclarationNode>(currentStream->getLeft());
      auto newBlock = std::make_shared<FunctionNode>(
          decl->getName(), std::make_shared<ListNode>(__FILE__, __LINE__),
          __FILE__, __LINE__);
      streamDeclarations.push_back(decl);
      currentStream->setLeft(newBlock);
    }
    if (currentStream->getRight()) {
      if (currentStream->getRight()->getNodeType() == AST::Declaration) {
        auto decl = std::static_pointer_cast<DeclarationNode>(
            currentStream->getRight());
        auto newBlock = std::make_shared<FunctionNode>(
            decl->getName(), std::make_shared<ListNode>(__FILE__, __LINE__),
            __FILE__, __LINE__);
        streamDeclarations.push_back(decl);
        currentStream->setRight(newBlock);
        break;
      } else if (currentStream->getRight()->getNodeType() == AST::Stream) {
        currentStream =
            std::static_pointer_cast<StreamNode>(currentStream->getRight());
      } else {
        break;
      }
    } else {
      break;
    }
  }
  return streamDeclarations;
}

bool ASTFunctions::resolveDeclarationInheritance(
    std::shared_ptr<DeclarationNode> decl, ASTNode tree) {
  auto inheritsNode = decl->getPropertyValue("inherits");
  if (inheritsNode && inheritsNode->getNodeType() == AST::Entity) {
    auto inheritedName =
        std::static_pointer_cast<EntityNode>(inheritsNode)->getName();
    auto inheritedDecl = ASTQuery::findDeclarationWithType(
        inheritedName, decl->getEntityType(), ScopeStack(), tree);
    if (inheritedDecl) {
      for (const auto &prop : inheritedDecl->getProperties()) {
        if (!decl->getPropertyValue(prop->getName())) {
          decl->setPropertyValue(prop->getName(), prop->getValue());
        }
      }
      return true;
    } else {
      LOG_ERROR() << "ERROR could not resolve inheritance: " << inheritedName
                  << std::endl;
      return true;
    }
  } else {
    return false;
  }
}

/*
    Stride is licensed under the terms of the GNU Affero General Public License
    version 3.

    Copyright (C) 2017-2026 Andres Cabrera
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

    Author: Andres Cabrera
*/

#include "stride/utils/featureresolver.h"

#include <algorithm>

#include "stride/parser/entitynode.h"
#include "stride/parser/expressionnode.h"
#include "stride/parser/listnode.h"
#include "stride/parser/propertynode.h"
#include "stride/parser/valuenode.h"
#include "stride/utils/astquery.h"
#include "stride/utils/logger.h"

namespace strd {

namespace {

LangError makeError(LangError::ErrorType type,
                    const std::vector<std::string> &tokens,
                    const std::string &filename, int line) {
  LangError err;
  err.type = type;
  err.errorTokens = tokens;
  err.filename = filename;
  err.lineNumber = line;
  return err;
}

} // namespace

FeatureResolver::FeatureResolver(ASTNode tree, const FeatureConfig &config)
    : m_tree(std::move(tree)), m_initialConfig(config) {}

FeatureResolver::~FeatureResolver() = default;

FeatureConfig FeatureResolver::resolvedConfig() const {
  FeatureConfig cfg;
  cfg.enabledFeatures = m_activeFeatures;
  cfg.disabledFeatures = m_disabledFeatures;
  cfg.exclusiveChoices = m_exclusiveChoices;
  cfg.useDefaultFeatures = m_useDefaultFeatures;
  return cfg;
}

bool FeatureResolver::process() {
  if (!m_tree) {
    return true;
  }
  m_errors.clear();
  harvestDeclarations();
  processForceDirectives();
  if (!reconcileAndValidate()) {
    return false;
  }
  pruneAST(m_tree);
  return m_errors.empty();
}

void FeatureResolver::harvestDeclarations() {
  m_declaredFeatures.clear();
  std::vector<ASTNode> remainingChildren;
  bool strippedAny = false;

  for (const auto &child : m_tree->getChildren()) {
    if (!child) {
      continue;
    }
    if (child->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      if (decl->getEntityType() == "feature") {
        FeatureInfo info;
        info.name = decl->getName();

        if (auto variantsVal = decl->getPropertyValue("variants")) {
          info.isGroup = true;
          if (variantsVal->getNodeType() == AST::List) {
            for (const auto &varChild : variantsVal->getChildren()) {
              std::string vName = ASTQuery::valueText(varChild);
              if (!vName.empty()) {
                info.variants.push_back(vName);
              }
            }
          }
        }

        if (auto defaultVal = decl->getPropertyValue("default")) {
          info.defaultVariant = ASTQuery::valueText(defaultVal);
        }

        m_declaredFeatures[info.name] = std::move(info);
        strippedAny = true;
        continue;
      }
    }
    remainingChildren.push_back(child);
  }

  if (strippedAny) {
    m_tree->setChildren(remainingChildren);
  }
}

void FeatureResolver::applyForceCondition(const ASTNode &cond,
                                          const std::string &filename,
                                          int line) {
  if (!cond) {
    return;
  }
  if (cond->getNodeType() == AST::Entity) {
    const std::string name = ASTQuery::getQualifiedName(cond);
    auto pos = name.find("::");
    if (pos != std::string::npos) {
      std::string group = name.substr(0, pos);
      std::string variant = name.substr(pos + 2);
      if ((m_initialConfig.exclusiveChoices.count(group) &&
           m_initialConfig.exclusiveChoices.at(group) != variant) ||
          m_initialConfig.disabledFeatures.count(name) ||
          m_initialConfig.disabledFeatures.count(group)) {
        LOG_WARNING() << filename << ":" << line
                      << ": warning: in-source '@force(" << name
                      << ")' ignored; overridden by command-line flag.\n";
      } else {
        m_exclusiveChoices[group] = variant;
        m_activeFeatures.insert(name);
        m_activeFeatures.insert(group);
        m_disabledFeatures.erase(name);
        m_disabledFeatures.erase(group);
      }
    } else {
      if (m_initialConfig.disabledFeatures.count(name)) {
        LOG_WARNING() << filename << ":" << line
                      << ": warning: in-source '@force(" << name
                      << ")' ignored; overridden by command-line flag.\n";
      } else {
        m_activeFeatures.insert(name);
        m_disabledFeatures.erase(name);
      }
    }
    return;
  }

  if (cond->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(cond);
    if (expr->getExpressionType() == ExpressionNode::LogicalNot &&
        expr->getValue() && expr->getValue()->getNodeType() == AST::Entity) {
      const std::string name = ASTQuery::getQualifiedName(expr->getValue());
      auto pos = name.find("::");
      bool cliOverrode = m_initialConfig.enabledFeatures.count(name) > 0;
      if (pos != std::string::npos) {
        std::string group = name.substr(0, pos);
        std::string variant = name.substr(pos + 2);
        auto it = m_initialConfig.exclusiveChoices.find(group);
        if (it != m_initialConfig.exclusiveChoices.end() &&
            it->second == variant) {
          cliOverrode = true;
        }
      }
      if (cliOverrode) {
        LOG_WARNING() << filename << ":" << line
                      << ": warning: in-source '@force(!" << name
                      << ")' ignored; overridden by command-line flag.\n";
      } else {
        m_disabledFeatures.insert(name);
        m_activeFeatures.erase(name);
        if (pos != std::string::npos) {
          std::string group = name.substr(0, pos);
          std::string variant = name.substr(pos + 2);
          auto it = m_exclusiveChoices.find(group);
          if (it != m_exclusiveChoices.end() && it->second == variant) {
            m_exclusiveChoices.erase(it);
          }
        } else {
          m_exclusiveChoices.erase(name);
        }
      }
    } else if (expr->getExpressionType() == ExpressionNode::And) {
      applyForceCondition(expr->getLeft(), filename, line);
      applyForceCondition(expr->getRight(), filename, line);
    }
  }
}

void FeatureResolver::processForceDirectives() {
  m_activeFeatures = m_initialConfig.enabledFeatures;
  m_disabledFeatures = m_initialConfig.disabledFeatures;
  m_exclusiveChoices = m_initialConfig.exclusiveChoices;
  m_useDefaultFeatures = m_initialConfig.useDefaultFeatures;

  std::vector<ASTNode> remainingChildren;
  bool strippedAny = false;

  for (const auto &child : m_tree->getChildren()) {
    if (!child) {
      continue;
    }
    if (child->getNodeType() == AST::Declaration) {
      auto decl = std::static_pointer_cast<DeclarationNode>(child);
      if (decl->getEntityType() == "_force") {
        auto cond = decl->getCompilerProperty("_feature_condition");
        std::string filename = decl->getFilename();
        int line = decl->getLine();

        LOG_WARNING() << filename << ":" << line
                      << ": warning: [force] feature forced locally in file.\n";
        applyForceCondition(cond, filename, line);
        strippedAny = true;
        continue;
      }
    }
    remainingChildren.push_back(child);
  }

  if (strippedAny) {
    m_tree->setChildren(remainingChildren);
  }
}

bool FeatureResolver::reconcileAndValidate() {
  // Apply defaults for exclusive groups if enabled and not explicitly
  // specified or disabled.
  if (m_useDefaultFeatures) {
    for (const auto &[name, info] : m_declaredFeatures) {
      if (info.isGroup && !info.defaultVariant.empty()) {
        if (m_exclusiveChoices.find(name) == m_exclusiveChoices.end() &&
            m_disabledFeatures.count(name) == 0 &&
            m_disabledFeatures.count(name + "::" + info.defaultVariant) == 0) {
          m_exclusiveChoices[name] = info.defaultVariant;
          m_activeFeatures.insert(name + "::" + info.defaultVariant);
          m_activeFeatures.insert(name);
        }
      }
    }
  }

  auto validateFeatureName = [&](const std::string &feat) {
    auto pos = feat.find("::");
    if (pos != std::string::npos) {
      std::string group = feat.substr(0, pos);
      std::string variant = feat.substr(pos + 2);
      auto it = m_declaredFeatures.find(group);
      if (it == m_declaredFeatures.end()) {
        m_errors.push_back(makeError(LangError::UndeclaredFeature, {group},
                                     m_tree->getFilename(), m_tree->getLine()));
        return;
      }
      const auto &variants = it->second.variants;
      if (std::find(variants.begin(), variants.end(), variant) ==
          variants.end()) {
        m_errors.push_back(makeError(LangError::InvalidFeatureVariant,
                                     {group, variant}, m_tree->getFilename(),
                                     m_tree->getLine()));
      }
    } else if (m_declaredFeatures.find(feat) == m_declaredFeatures.end()) {
      m_errors.push_back(makeError(LangError::UndeclaredFeature, {feat},
                                   m_tree->getFilename(), m_tree->getLine()));
    }
  };

  for (const auto &feat : m_activeFeatures) {
    validateFeatureName(feat);
  }
  for (const auto &[group, variant] : m_exclusiveChoices) {
    validateFeatureName(group + "::" + variant);
  }
  for (const auto &feat : m_disabledFeatures) {
    validateFeatureName(feat);
  }

  return m_errors.empty();
}

bool FeatureResolver::isFeatureActive(const std::string &name) const {
  if (m_disabledFeatures.count(name)) {
    return false;
  }
  auto pos = name.find("::");
  if (pos != std::string::npos) {
    std::string group = name.substr(0, pos);
    if (m_disabledFeatures.count(group)) {
      return false;
    }
    std::string variant = name.substr(pos + 2);
    auto it = m_exclusiveChoices.find(group);
    if (it != m_exclusiveChoices.end()) {
      return it->second == variant;
    }
    return false;
  }
  auto it = m_exclusiveChoices.find(name);
  if (it != m_exclusiveChoices.end()) {
    return true;
  }
  return m_activeFeatures.count(name) > 0;
}

bool FeatureResolver::isConditionMet(ASTNode cond,
                                     const FeatureConfig &config) {
  if (!cond) {
    return true;
  }

  if (cond->getNodeType() == AST::Entity) {
    const std::string name = ASTQuery::getQualifiedName(cond);
    if (config.disabledFeatures.count(name)) {
      return false;
    }

    auto pos = name.find("::");
    if (pos != std::string::npos) {
      std::string group = name.substr(0, pos);
      std::string variant = name.substr(pos + 2);
      if (config.disabledFeatures.count(group)) {
        return false;
      }
      auto it = config.exclusiveChoices.find(group);
      if (it != config.exclusiveChoices.end()) {
        return it->second == variant;
      }
      return config.enabledFeatures.count(name) > 0;
    }

    if (config.exclusiveChoices.count(name)) {
      return true;
    }
    return config.enabledFeatures.count(name) > 0;
  }

  if (cond->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(cond);
    switch (expr->getExpressionType()) {
    case ExpressionNode::LogicalNot:
      return !isConditionMet(expr->getValue(), config);
    case ExpressionNode::And:
      return isConditionMet(expr->getLeft(), config) &&
             isConditionMet(expr->getRight(), config);
    case ExpressionNode::Or:
      return isConditionMet(expr->getLeft(), config) ||
             isConditionMet(expr->getRight(), config);
    default:
      return false;
    }
  }

  return false;
}

bool FeatureResolver::evaluateCondition(ASTNode cond,
                                        const std::string &currentFile,
                                        int line) {
  if (!cond) {
    return true;
  }

  if (cond->getNodeType() == AST::Entity) {
    const std::string name = ASTQuery::getQualifiedName(cond);
    auto pos = name.find("::");
    if (pos != std::string::npos) {
      std::string group = name.substr(0, pos);
      std::string variant = name.substr(pos + 2);
      auto it = m_declaredFeatures.find(group);
      if (it == m_declaredFeatures.end()) {
        m_errors.push_back(makeError(LangError::UndeclaredFeature, {group},
                                     currentFile, line));
        return false;
      }
      const auto &variants = it->second.variants;
      if (std::find(variants.begin(), variants.end(), variant) ==
          variants.end()) {
        m_errors.push_back(makeError(LangError::InvalidFeatureVariant,
                                     {group, variant}, currentFile, line));
        return false;
      }
    } else if (m_declaredFeatures.find(name) == m_declaredFeatures.end()) {
      m_errors.push_back(
          makeError(LangError::UndeclaredFeature, {name}, currentFile, line));
      return false;
    }

    return isFeatureActive(name);
  }

  if (cond->getNodeType() == AST::Expression) {
    auto expr = std::static_pointer_cast<ExpressionNode>(cond);
    switch (expr->getExpressionType()) {
    case ExpressionNode::LogicalNot:
      return !evaluateCondition(expr->getValue(), currentFile, line);
    case ExpressionNode::And:
      return evaluateCondition(expr->getLeft(), currentFile, line) &&
             evaluateCondition(expr->getRight(), currentFile, line);
    case ExpressionNode::Or:
      return evaluateCondition(expr->getLeft(), currentFile, line) ||
             evaluateCondition(expr->getRight(), currentFile, line);
    default:
      return false;
    }
  }

  return false;
}

void FeatureResolver::pruneAST(ASTNode node) {
  if (!node) {
    return;
  }

  // 1. Prune child nodes based on _feature_condition
  bool hasGuardedChildren = false;
  for (const auto &child : node->getChildren()) {
    if (child && child->getCompilerProperty("_feature_condition")) {
      hasGuardedChildren = true;
      break;
    }
  }

  if (hasGuardedChildren) {
    std::vector<ASTNode> survivingChildren;
    for (const auto &child : node->getChildren()) {
      if (child) {
        if (auto cond = child->getCompilerProperty("_feature_condition")) {
          if (!evaluateCondition(cond, child->getFilename(),
                                 child->getLine())) {
            continue;
          }
          child->removeCompilerProperty("_feature_condition");
        }
      }
      survivingChildren.push_back(child);
    }
    node->setChildren(survivingChildren);
  }

  // 2. Resolve inline conditional properties
  pruneConditionalProperties(node);

  // 3. Recurse into children (port lists are PropertyNode -> ListNode, so
  // Step 1 handles guarded port entries as we descend).
  for (const auto &child : node->getChildren()) {
    if (child) {
      pruneAST(child);
    }
  }
}

void FeatureResolver::pruneConditionalProperties(ASTNode node) {
  if (!node) {
    return;
  }

  for (const auto &child : node->getChildren()) {
    if (!child || child->getNodeType() != AST::Property) {
      continue;
    }
    auto prop = std::static_pointer_cast<PropertyNode>(child);
    auto val = prop->getValue();
    if (!val || !val->getCompilerProperty("_is_conditional_property")) {
      continue;
    }
    auto list = std::static_pointer_cast<ListNode>(val);
    int matchCount = 0;
    ASTNode winningValue = nullptr;
    const size_t errorsBefore = m_errors.size();

    for (const auto &cand : list->getChildren()) {
      if (!cand) {
        continue;
      }
      auto cond = cand->getCompilerProperty("_feature_condition");
      if (evaluateCondition(cond, cand->getFilename(), cand->getLine())) {
        matchCount++;
        winningValue = cand;
      }
      cand->removeCompilerProperty("_feature_condition");
    }

    const bool hadConditionErrors = m_errors.size() > errorsBefore;
    if (matchCount == 0) {
      if (!hadConditionErrors) {
        m_errors.push_back(makeError(LangError::NonExhaustiveProperty,
                                     {prop->getName()}, prop->getFilename(),
                                     prop->getLine()));
      }
    } else if (matchCount > 1) {
      m_errors.push_back(makeError(LangError::AmbiguousProperty,
                                   {prop->getName()}, prop->getFilename(),
                                   prop->getLine()));
    } else if (winningValue) {
      prop->replaceValue(winningValue);
    }
  }
}

} // namespace strd

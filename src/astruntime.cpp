#include "stride/utils/astruntime.h"
#include "stride/utils/logger.h"

#include <cassert>
#include <map>
#include <iostream>

using namespace strd;

ASTRuntime::ASTRuntime() {}

std::shared_ptr<ValueNode>
ASTRuntime::multiply(std::shared_ptr<ValueNode> left,
                     std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() * right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else { // Automatic casting from int to real
    assert((left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Int) ||
           (left->getNodeType() == AST::Int &&
            right->getNodeType() == AST::Real) ||
           (left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Real));
    return std::make_shared<ValueNode>(left->toReal() * right->toReal(),
                                       left->getFilename().data(),
                                       left->getLine());
  }
}

std::shared_ptr<ValueNode>
ASTRuntime::divide(std::shared_ptr<ValueNode> left,
                   std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() / right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else { // Automatic casting from int to real
    assert((left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Int) ||
           (left->getNodeType() == AST::Int &&
            right->getNodeType() == AST::Real) ||
           (left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Real));
    return std::make_shared<ValueNode>(left->toReal() / right->toReal(),
                                       left->getFilename().data(),
                                       left->getLine());
  }
}

std::shared_ptr<ValueNode> ASTRuntime::add(std::shared_ptr<ValueNode> left,
                                           std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() + right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else { // Automatic casting from int to real
    assert((left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Int) ||
           (left->getNodeType() == AST::Int &&
            right->getNodeType() == AST::Real) ||
           (left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Real));
    return std::make_shared<ValueNode>(left->toReal() + right->toReal(),
                                       left->getFilename().data(),
                                       left->getLine());
  }
}

std::shared_ptr<ValueNode>
ASTRuntime::subtract(std::shared_ptr<ValueNode> left,
                     std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() - right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else { // Automatic casting from int to real
    assert((left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Int) ||
           (left->getNodeType() == AST::Int &&
            right->getNodeType() == AST::Real) ||
           (left->getNodeType() == AST::Real &&
            right->getNodeType() == AST::Real));
    return std::make_shared<ValueNode>(left->toReal() - right->toReal(),
                                       left->getFilename().data(),
                                       left->getLine());
  }
}

std::shared_ptr<ValueNode>
ASTRuntime::unaryMinus(std::shared_ptr<ValueNode> value) {
  if (value->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        -value->getIntValue(), value->getFilename().data(), value->getLine());
  } else if (value->getNodeType() == AST::Real) {
    return std::make_shared<ValueNode>(
        -value->getRealValue(), value->getFilename().data(), value->getLine());
  }
  return nullptr;
}

std::shared_ptr<ValueNode>
ASTRuntime::logicalAnd(std::shared_ptr<ValueNode> left,
                       std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() & right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else if (left->getNodeType() == AST::Switch &&
             right->getNodeType() == AST::Switch) {
    return std::make_shared<ValueNode>(
        left->getSwitchValue() == right->getSwitchValue(),
        left->getFilename().data(), left->getLine());
  }
  return nullptr;
}

std::shared_ptr<ValueNode>
ASTRuntime::logicalOr(std::shared_ptr<ValueNode> left,
                      std::shared_ptr<ValueNode> right) {
  if (left->getNodeType() == AST::Int && right->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        left->getIntValue() | right->getIntValue(), left->getFilename().data(),
        left->getLine());
  } else if (left->getNodeType() == AST::Switch &&
             right->getNodeType() == AST::Switch) {
    return std::make_shared<ValueNode>(
        left->getSwitchValue() == right->getSwitchValue(),
        left->getFilename().data(), left->getLine());
  }
  return nullptr;
}

std::shared_ptr<ValueNode>
ASTRuntime::logicalNot(std::shared_ptr<ValueNode> value) {
  if (value->getNodeType() == AST::Int) {
    return std::make_shared<ValueNode>(
        ~(value->getIntValue()), value->getFilename().data(), value->getLine());
  } else if (value->getNodeType() == AST::Switch) {
    return std::make_shared<ValueNode>(!value->getSwitchValue(),
                                       value->getFilename().data(),
                                       value->getLine());
  }
  return nullptr;
}

void ASTRuntime::nodesAreEqual(ASTNode &node1, ASTNode &node2, ASTNode &output,
                               StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Int && node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() ==
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() ==
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() ==
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Int &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() ==
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else if (node1->getNodeType() == AST::Switch &&
             node2->getNodeType() == AST::Switch) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getSwitchValue() ==
        std::static_pointer_cast<ValueNode>(node2)->getSwitchValue());
  } else {
    outSwitch->setBoolValue(false);
    status.ok = false;
    return;
  }
  status.ok = true;
}

void ASTRuntime::nodesAreNotEqual(ASTNode &node1, ASTNode &node2,
                                  ASTNode &output,
                                  StrideRuntimeStatus &status) {
  nodesAreEqual(node1, node2, output, status);
  if (status.ok) {
    assert(output->getNodeType() == AST::Switch);
    auto outputSwitch = std::static_pointer_cast<ValueNode>(output);
    outputSwitch->setBoolValue(!outputSwitch->getSwitchValue());
  }
}

void ASTRuntime::nodesIsGreater(ASTNode &node1, ASTNode &node2, ASTNode &output,
                                StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Int && node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() >
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() >
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() >
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Int &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() >
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else {
    status.ok = false;
    return;
  }
  status.ok = true;
}

void ASTRuntime::nodesIsNotGreater(ASTNode &node1, ASTNode &node2,
                                   ASTNode &output,
                                   StrideRuntimeStatus &status) {
  nodesIsGreater(node1, node2, output, status);
  if (status.ok) {
    assert(output->getNodeType() == AST::Switch);
    auto outputSwitch = std::static_pointer_cast<ValueNode>(output);
    outputSwitch->setBoolValue(!outputSwitch->getSwitchValue());
  }
}

void ASTRuntime::nodesIsLesser(ASTNode &node1, ASTNode &node2, ASTNode &output,
                               StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Int && node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() <
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() <
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else if (node1->getNodeType() == AST::Real &&
             node2->getNodeType() == AST::Int) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getRealValue() <
        std::static_pointer_cast<ValueNode>(node2)->getIntValue());
  } else if (node1->getNodeType() == AST::Int &&
             node2->getNodeType() == AST::Real) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getIntValue() <
        std::static_pointer_cast<ValueNode>(node2)->getRealValue());
  } else {
    status.ok = false;
    return;
  }
  status.ok = true;
}

void ASTRuntime::nodesIsNotLesser(ASTNode &node1, ASTNode &node2,
                                  ASTNode &output,
                                  StrideRuntimeStatus &status) {
  nodesIsLesser(node1, node2, output, status);
  if (status.ok) {
    assert(output->getNodeType() == AST::Switch);
    auto outputSwitch = std::static_pointer_cast<ValueNode>(output);
    outputSwitch->setBoolValue(!outputSwitch->getSwitchValue());
  }
}

void ASTRuntime::nodesOr(ASTNode &node1, ASTNode &node2, ASTNode &output,
                         StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Switch &&
      node2->getNodeType() == AST::Switch) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getSwitchValue() ||
        std::static_pointer_cast<ValueNode>(node2)->getSwitchValue());
    status.ok = true;
    return;
  }
  status.ok = false;
}

void ASTRuntime::nodesAnd(ASTNode &node1, ASTNode &node2, ASTNode &output,
                          StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Switch &&
      node2->getNodeType() == AST::Switch) {
    outSwitch->setBoolValue(
        std::static_pointer_cast<ValueNode>(node1)->getSwitchValue() &&
        std::static_pointer_cast<ValueNode>(node2)->getSwitchValue());
    status.ok = true;
    return;
  }
  status.ok = false;
}

void ASTRuntime::nodeNot(ASTNode &node1, ASTNode &output,
                         StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  if (node1->getNodeType() == AST::Switch) {
    outSwitch->setBoolValue(
        !std::static_pointer_cast<ValueNode>(node1)->getSwitchValue());
    status.ok = true;
    return;
  }
  status.ok = false;
}

void ASTRuntime::nodeIsNone(ASTNode &node1, ASTNode &output,
                            StrideRuntimeStatus &status) {
  assert(output->getNodeType() == AST::Switch);
  auto outSwitch = std::static_pointer_cast<ValueNode>(output);
  outSwitch->setBoolValue(node1->getNodeType() == AST::None);
  status.ok = true;
}

void ASTRuntime::resolveFunction(
    std::shared_ptr<FunctionNode> constraintFunction,
    std::vector<ASTNode> input, std::vector<ASTNode> output,
    StrideRuntimeStatus &status) {
  using Comparison =
      void (*)(ASTNode &, ASTNode &, ASTNode &, StrideRuntimeStatus &);
  static const std::map<std::string, Comparison> comparisons = {
      {"Equal", &ASTRuntime::nodesAreEqual},
      {"NotEqual", &ASTRuntime::nodesAreNotEqual},
      {"Greater", &ASTRuntime::nodesIsGreater},
      {"Less", &ASTRuntime::nodesIsLesser},
      {"GreaterOrEqual", &ASTRuntime::nodesIsGreater},
      {"LessOrEqual", &ASTRuntime::nodesIsLesser}};
  auto switchValue = [](const ASTNode &node) {
    return std::static_pointer_cast<ValueNode>(node)->getSwitchValue();
  };
  auto setSwitch = [](const ASTNode &node, bool value) {
    std::static_pointer_cast<ValueNode>(node)->setBoolValue(value);
  };
  // TODO we should not need to check the arguments as they have been
  // checked before.
  auto hasArguments = [&](size_t count) {
    if (input.size() == count && !output.empty()) {
      return true;
    }
    LOG_ERROR() << "ERROR: constraint function "
                << constraintFunction->getName() << " fail." << std::endl;
    return false;
  };

  const std::string name = constraintFunction->getName();
  auto comparison = comparisons.find(name);
  if (comparison != comparisons.end()) {
    if (!hasArguments(2)) {
      return;
    }
    comparison->second(input[0], input[1], output[0], status);
    if (name == "GreaterOrEqual" || name == "LessOrEqual") {
      // The strict comparison, or equal
      bool strict = switchValue(output[0]);
      if (status.ok) {
        nodesAreEqual(input[0], input[1], output[0], status);
      }
      setSwitch(output[0], switchValue(output[0]) || strict);
    }
  } else if (name == "IsNone" || name == "IsNotNone") {
    if (!hasArguments(1)) {
      return;
    }
    bool isNone = input[0]->getNodeType() == AST::None;
    setSwitch(output[0], name == "IsNone" ? isNone : !isNone);
    status.ok = true;
  } else if (name == "Error") {
    if (input.size() == 1 && input[0]->getNodeType() == AST::Switch &&
        switchValue(input[0])) {
      status.ok = false;
      LangError &err = status.err;
      err.type = LangError::ConstraintFail;
      err.errorTokens.push_back("");
      err.errorTokens.push_back(constraintFunction->getFilename());
      err.errorTokens.push_back(std::to_string(constraintFunction->getLine()));
      auto errorMsg = constraintFunction->getPropertyValue("message");
      if (errorMsg && errorMsg->getNodeType() == AST::String) {
        err.errorTokens.push_back(
            std::static_pointer_cast<ValueNode>(errorMsg)->getStringValue());
      } else {
        err.errorTokens.push_back("Unspecified error");
      }
    } else {
      status.ok = true;
    }
  } else if (name == "Or" || name == "And" || name == "Xor" || name == "Not") {
    // TODO implement bitwise operators in constraints
    assert(0 == 1);
    status.ok = false;
  } else {
    status.ok = false;
  }
}

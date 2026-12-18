// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <algorithm>
#include <fmt/args.h>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "codon/cir/attribute.h"
#include "codon/cir/type.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

SuiteStmt *TypecheckVisitor::generateFunctionCallInternalAST(FuncType *type) {
  // Special case: Function.__call_internal__
  /// TODO: move to IR one day
  std::vector<Stmt *> items;
  items.push_back(nullptr);
  std::vector<std::string> ll;
  std::vector<std::string> lla;
  seqassert(extractFuncArgType(type, 1)->is(StdlibTypes::Tuple),
            "bad function base: {}", extractFuncArgType(type, 1)->debugString(2));
  auto as = extractFuncArgType(type, 1)->getClass()->generics.size();
  auto [_, ag] = (*type->ast)[1].getNameWithStars();
  for (int i = 0; i < as; i++) {
    ll.push_back(fmt::format("%{} = extractvalue {{}} %args, {}", i, i));
    items.push_back(N<ExprStmt>(N<IdExpr>(ag)));
  }
  items.push_back(N<ExprStmt>(N<IdExpr>("TR")));
  for (int i = 0; i < as; i++) {
    items.push_back(N<ExprStmt>(N<IndexExpr>(N<IdExpr>(ag), N<IntExpr>(i))));
    lla.push_back(fmt::format("{{}} %{}", i));
  }
  items.push_back(N<ExprStmt>(N<IdExpr>("TR")));
  ll.push_back(fmt::format("%{} = call {{}} %self({})", as, combine2(lla)));
  ll.push_back(fmt::format("ret {{}} %{}", as));
  items[0] = N<ExprStmt>(N<StringExpr>(combine2(ll, "\n")));
  return N<SuiteStmt>(items);
}

SuiteStmt *TypecheckVisitor::generateUnionNewAST(const FuncType *type) {
  auto unionType = type->funcParent->getUnion();
  seqassert(unionType, "expected union, got {}", *(type->funcParent));

  Stmt *suite = N<ReturnStmt>(N<CallExpr>(
      N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_new"),
      N<IdExpr>(type->ast->begin()->name), N<IdExpr>(unionType->realizedName())));
  return SuiteStmt::wrap(suite);
}

/// Generate eager iterator acquisition for the active union alternative.
/// Join yielded element types rather than returning a union of generator objects,
/// so ordinary loops can consume heterogeneous iterable alternatives.
/// This dispatcher must not itself yield: iter(value) must run the active __iter__
/// immediately, including its side effects and exceptions, rather than at next().
SuiteStmt *TypecheckVisitor::generateUnionIteratorAST(FuncType *type) {
  auto alternatives = extractFuncArgType(type)->getUnion()->getRealizationTypes();
  std::map<std::string, Type *> elements;
  std::vector<bool> iterableAlternatives(alternatives.size());
  for (size_t tag = 0; tag < alternatives.size(); ++tag) {
    auto alternative = alternatives[tag];
    ctx->addBlock();
    auto name = getTemporaryVar("iterable");
    ctx->addVar(name, name, alternative->shared_from_this());
    auto value = N<IdExpr>(name);
    value->setType(alternative->shared_from_this());
    // Union[list[int], int] remains iterable when its list alternative is active.
    // A missing method leaves this tag to the runtime TypeError fallback below.
    if (!getAttr(value, "__iter__").second) {
      ctx->popBlock();
      continue;
    }
    auto iterator = transform(N<CallExpr>(N<DotExpr>(N<IdExpr>(name), "__iter__")));
    auto iteratorType = iterator->getType();
    if (!iteratorType->is(StdlibTypes::Generator))
      E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
    auto element = extractClassGeneric(iteratorType);
    elements[element->realizedName()] = element;
    iterableAlternatives[tag] = true;
    ctx->popBlock();
  }
  Expr *elementType = nullptr;
  // Distinct containers with the same element type need no per-element union box.
  if (elements.size() > 1) {
    std::vector<Expr *> members;
    for (const auto &name : elements | std::views::keys)
      members.push_back(N<IdExpr>(name));
    elementType = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), members);
  }
  auto suite = N<SuiteStmt>();
  for (size_t tag = 0; tag < alternatives.size(); ++tag) {
    if (!iterableAlternatives[tag])
      continue;
    auto iterable =
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                    N<IdExpr>("union"), N<IdExpr>(alternatives[tag]->realizedName()));
    Expr *iterator = N<CallExpr>(N<DotExpr>(iterable, "__iter__"));
    if (elementType)
      iterator = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_iter_union")), iterator,
          clone(elementType));
    suite->addStmt(N<IfStmt>(
        N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("union")),
            "==", N<IntExpr>(tag)),
        N<ReturnStmt>(iterator)));
  }
  suite->addStmt(clone(type->ast->getSuite()));
  return suite;
}

/// Generate binary operator dispatch for the active pair of operand types.
/// Either operand may be concrete or a union; retain native results such as boolean
/// ndarrays, joining result types only when supported pairs return different types.
SuiteStmt *TypecheckVisitor::generateUnionBinaryAST(FuncType *type) {
  auto operation = extractFuncGeneric(type)->getStrStatic();
  if (!operation)
    return nullptr;
  auto left = extractFuncArgType(type, 0);
  auto right = extractFuncArgType(type, 1);
  auto leftTypes = left->getUnion() ? left->getUnion()->getRealizationTypes()
                                    : std::vector<Type *>{left};
  auto rightTypes = right->getUnion() ? right->getUnion()->getRealizationTypes()
                                      : std::vector<Type *>{right};
  std::vector<std::pair<Expr *, Expr *>> candidates;
  std::map<std::string, Type *> results;
  for (size_t leftTag = 0; leftTag < leftTypes.size(); ++leftTag) {
    for (size_t rightTag = 0; rightTag < rightTypes.size(); ++rightTag) {
      ctx->addBlock();
      auto leftName = getTemporaryVar("left");
      auto rightName = getTemporaryVar("right");
      ctx->addVar(leftName, leftName, leftTypes[leftTag]->shared_from_this());
      ctx->addVar(rightName, rightName, rightTypes[rightTag]->shared_from_this());
      // Probe magic-method availability without rejecting the whole union when a
      // pair is unsupported. Such pairs use the runtime TypeError fallback below.
      // Ordinary operator resolution also preserves reflected methods such as __rsub__.
      auto compared = transformBinaryMagic(
          N<BinaryExpr>(transform(N<IdExpr>(leftName)), operation->value,
                        transform(N<IdExpr>(rightName))));
      if (!compared) {
        ctx->popBlock();
        continue;
      }
      auto result = compared->getType();
      seqassert(result->canRealize(), "cannot realize {}", result->debugString(2));
      results[result->realizedName()] = result;
      ctx->popBlock();

      Expr *leftValue = N<IdExpr>("left");
      Expr *rightValue = N<IdExpr>("right");
      Expr *condition = nullptr;
      if (left->getUnion()) {
        leftValue = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")), leftValue,
            N<IdExpr>(leftTypes[leftTag]->realizedName()));
        condition = N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("left")),
            "==", N<IntExpr>(leftTag));
      }
      if (right->getUnion()) {
        rightValue = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
            rightValue, N<IdExpr>(rightTypes[rightTag]->realizedName()));
        Expr *selected = N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("right")),
            "==", N<IntExpr>(rightTag));
        condition = condition ? N<BinaryExpr>(condition, "&&", selected) : selected;
      }
      candidates.emplace_back(condition,
                              N<BinaryExpr>(leftValue, operation->value, rightValue));
    }
  }
  // Keep a shared native result type, such as ndarray[bool] for array comparisons.
  // Arithmetic can return different dtypes across branches, requiring a result union.
  Expr *resultType = nullptr;
  if (results.size() > 1) {
    std::vector<Expr *> members;
    for (const auto &name : results | std::views::keys)
      members.push_back(N<IdExpr>(name));
    resultType = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), members);
  }
  auto suite = N<SuiteStmt>();
  for (auto &[condition, value] : candidates) {
    if (resultType)
      value = N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_new")),
                          value, clone(resultType));
    suite->addStmt(N<IfStmt>(condition, N<ReturnStmt>(value)));
  }
  // The original generated-method stub reports unsupported active operand pairs.
  suite->addStmt(clone(type->ast->getSuite()));
  return suite;
}

/// Generate attribute access or calls for a union receiver/callable.
/// Method lookup can return a union of bound callables. Selecting that callable alone
/// is insufficient for generic methods: their bodies also need the active types of
/// union-valued positional and keyword arguments, rather than the unions themselves.
SuiteStmt *TypecheckVisitor::generateUnionDispatchAST(FuncType *type) {
  auto attr = extractFuncGeneric(type)->getStrStatic();
  if (!attr)
    return nullptr;

  auto unionTyp = extractFuncArgType(type)->getUnion();
  seqassert(unionTyp, "not an union: {}", extractFuncArgType(type)->debugString(2));
  auto suite = clone(getFunction(type->getFuncName())->ast->getSuite());

  bool isCall = extractFuncArgType(type, 1)->is(StdlibTypes::Tuple) &&
                extractFuncArgType(type, 2)->is(StdlibTypes::FixedDict);
  std::vector<std::pair<std::string, Type *>> arguments;
  if (isCall) {
    for (auto &generic : extractFuncArgType(type, 1)->getClass()->generics)
      arguments.emplace_back("", generic.getType());
    auto id = getIntLiteral(extractFuncArgType(type, 2));
    const auto &names = ctx->cache->generatedTupleNames[id];
    auto keywords = extractClassGeneric(extractFuncArgType(type, 2), 1)->getClass();
    for (size_t index = 0; index < keywords->generics.size(); ++index)
      arguments.emplace_back(names[index], keywords->generics[index].getType());
  }
  // Read saved argument packs so dispatch never repeats source argument effects.
  // Null keeps the union intact for tag tests; the original type keeps it intact
  // for union-typed parameters. Only a concrete member denotes a payload extraction.
  auto argumentValue = [&](size_t index, Type *selected, const std::string &args,
                           const std::string &kwargs) -> Expr * {
    const auto &[name, original] = arguments[index];
    Expr *value = name.empty() ? N<IndexExpr>(N<IdExpr>(args), N<IntExpr>(index))
                               : N<IndexExpr>(N<IdExpr>(kwargs), N<StringExpr>(name));
    if (selected && selected != original && original->getUnion())
      value =
          N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                      value, N<IdExpr>(selected->realizedName()));
    return value;
  };
  std::vector<std::pair<Expr *, Expr *>> candidates;
  std::map<std::string, Type *> unionTypes;
  size_t tag = 0;
  for (auto &t : unionTyp->getRealizationTypes()) {
    Expr *condition = N<BinaryExpr>(
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                    N<IdExpr>("union")),
        "==", N<IntExpr>(tag++));
    Expr *receiver =
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                    N<IdExpr>("union"), N<IdExpr>(t->realizedName()));
    Type *typ = nullptr;
    if (isCall) {
      // Splitting N int|str arguments creates 2^N branches even if their declared
      // parameters already accept int|str. Probe the original argument types first
      // and preserve a union only when every viable signature accepts it intact;
      // otherwise its active member can affect overload selection or specialization.
      std::vector<CallArg> signatureArgs;
      for (const auto &[name, argument] : arguments) {
        auto value = N<NoneExpr>();
        value->setType(argument->shared_from_this());
        signatureArgs.emplace_back(name, value);
      }
      std::vector<bool> preserveUnions(arguments.size(), true);
      bool matched = false;
      auto inspectSignature = [&](FuncType *function, ClassType *partial) {
        std::vector<bool> accepted;
        if (canCall(function, signatureArgs, partial, &accepted) < 0)
          return;
        matched = true;
        for (size_t index = 0; index < accepted.size(); ++index)
          preserveUnions[index] = preserveUnions[index] && accepted[index];
      };
      if (auto partial = t->getPartial()) {
        auto generic = partial->getPartialFunc()->generalize(0);
        auto function = instantiateType(generic.get());
        inspectSignature(function->getFunc(), partial);
      } else {
        for (auto method : findMethod(t->getClass(), "__call__"))
          if (method)
            inspectSignature(instantiateType(method, t->getClass())->getFunc(),
                             nullptr);
      }
      if (!matched)
        std::fill(preserveUnions.begin(), preserveUnions.end(), false);
      std::vector<Type *> selected(arguments.size());
      // Expand only arguments that need concrete dispatch. Explicitly accepted union
      // parameters stay intact; generic and member-specific signatures still select
      // a concrete call through runtime tag checks.
      auto dispatch = [&](auto &&self, size_t index, Expr *selectedCondition) -> void {
        if (index < arguments.size()) {
          auto original = arguments[index].second;
          if (auto alternatives = original->getUnion();
              alternatives && !preserveUnions[index]) {
            size_t argumentTag = 0;
            for (auto member : alternatives->getRealizationTypes()) {
              selected[index] = member;
              auto matches = N<BinaryExpr>(
                  N<CallExpr>(
                      N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                      argumentValue(index, nullptr, "args", "kwargs")),
                  "==", N<IntExpr>(argumentTag++));
              self(self, index + 1,
                   N<BinaryExpr>(clone(selectedCondition), "&&", matches));
            }
          } else {
            selected[index] = original;
            self(self, index + 1, selectedCondition);
          }
          return;
        }
        // Preserve keyword names and omit unsupplied arguments so ordinary call
        // matching still handles overloads, defaults and bound receiver arguments.
        std::vector<CallArg> callArgs;
        for (size_t argument = 0; argument < arguments.size(); ++argument) {
          auto value = N<NoneExpr>();
          value->setType(selected[argument]->shared_from_this());
          callArgs.emplace_back(arguments[argument].first, value);
        }
        // Skip incompatible signatures before realizing their bodies. An unsupported
        // active combination reaches the original runtime TypeError fallback instead.
        if (auto partial = t->getPartial()) {
          auto generic = partial->getPartialFunc()->generalize(0);
          auto function = instantiateType(generic.get());
          if (canCall(function->getFunc(), callArgs, partial) < 0)
            return;
        } else {
          auto methods = findMethod(t->getClass(), "__call__");
          if (findMatchingMethods(t->getClass(), methods, callArgs).empty())
            return;
        }
        ctx->addBlock();
        auto var = getTemporaryVar("union");
        ctx->addVar(var, var, t->shared_from_this());
        auto varA = getTemporaryVar("args");
        ctx->addVar(varA, varA, extractFuncArgType(type, 1)->shared_from_this());
        auto varK = getTemporaryVar("kwargs");
        ctx->addVar(varK, varK, extractFuncArgType(type, 2)->shared_from_this());
        callArgs.clear();
        for (size_t argument = 0; argument < arguments.size(); ++argument)
          callArgs.emplace_back(
              arguments[argument].first,
              argumentValue(argument, selected[argument], varA, varK));
        // Realize each viable call before joining branch results: the same generic
        // method may return int for one argument tag and str for another.
        auto result = transform(N<CallExpr>(N<IdExpr>(var), callArgs))->getType();
        seqassert(result->canRealize(), "cannot realize {}", result->debugString(2));
        unionTypes[result->realizedName()] = result;
        ctx->popBlock();
        callArgs.clear();
        for (size_t argument = 0; argument < arguments.size(); ++argument)
          callArgs.emplace_back(
              arguments[argument].first,
              argumentValue(argument, selected[argument], "args", "kwargs"));
        candidates.emplace_back(selectedCondition,
                                N<CallExpr>(clone(receiver), callArgs));
      };
      dispatch(dispatch, 0, condition);
      continue;
    }
    // Do full expression typechecking.
    ctx->addBlock();
    auto var = getTemporaryVar("union");
    ctx->addVar(var, var, t->shared_from_this());
    auto ei = N<IdExpr>(var);
    ei->setType(t->shared_from_this());
    auto [expr, found] = getAttr(ei, attr->value);
    if (found) {
      expr = transform(N<DotExpr>(ei, attr->value));
      typ = expr->getType();
    }
    ctx->popBlock();
    if (typ) {
      seqassert(typ->canRealize(), "cannot realize {}", typ->debugString(2));
      unionTypes[typ->realizedName()] = typ;
      candidates.emplace_back(condition, N<DotExpr>(receiver, attr->value));
    }
  }
  if (unionTypes.size() > 1) {
    std::vector<Expr *> args;
    for (auto &i : unionTypes | std::views::keys)
      args.push_back(N<IdExpr>(i));
    auto w = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), args);
    for (auto &[_, e] : candidates)
      e = N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_new")),
                      std::vector<Expr *>{e, clone(w)});
  }
  for (auto &[condition, expr] : candidates)
    suite->addStmt(N<IfStmt>(condition, N<ReturnStmt>(expr)));
  // Move the final check to the end
  suite->addStmt(suite->front());
  (*suite)[0] = nullptr;
  return suite;
}

SuiteStmt *TypecheckVisitor::generateNamedKeysAST(FuncType *type) {
  auto n = getIntLiteral(extractFuncGeneric(type));
  if (n < 0 || n >= ctx->cache->generatedTupleNames.size())
    E(Error::CUSTOM, getSrcInfo(), "bad namedkeys index");
  std::vector<Expr *> s;
  for (auto &k : ctx->cache->generatedTupleNames[n])
    s.push_back(N<StringExpr>(k));
  auto suite = N<SuiteStmt>(N<ReturnStmt>(N<TupleExpr>(s)));
  return suite;
}

SuiteStmt *TypecheckVisitor::generateTupleMulAST(FuncType *type) {
  auto n = std::max(static_cast<int64_t>(0), getIntLiteral(extractFuncGeneric(type)));
  auto t = extractFuncArgType(type)->getClass();
  if (!t || !t->is(StdlibTypes::Tuple))
    return nullptr;
  std::vector<Expr *> exprs;
  for (size_t i = 0; i < n; i++)
    for (size_t j = 0; j < t->generics.size(); j++)
      exprs.push_back(
          N<IndexExpr>(N<IdExpr>(type->ast->front().getName()), N<IntExpr>(j)));
  auto suite = N<SuiteStmt>(N<ReturnStmt>(N<TupleExpr>(exprs)));
  return suite;
}

/// Generate ASTs for dynamically generated functions.
SuiteStmt *TypecheckVisitor::generateSpecialAst(types::FuncType *type) {
  // Clone the generic AST that is to be realized
  auto ast = type->ast;
  if (ast->hasAttribute(Attr::AutoGenerated) && endswith(ast->name, ".__iter__:0") &&
      isHeterogenous(extractFuncArgType(type, 0))) {
    // Special case: do not realize auto-generated heterogenous __iter__
    E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
  } else if (ast->hasAttribute(Attr::AutoGenerated) &&
             endswith(ast->name, ".__getitem__:0") &&
             isHeterogenous(extractFuncArgType(type, 0))) {
    // Special case: do not realize auto-generated heterogenous __getitem__
    E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
  } else if (startswith(ast->name, StdlibTypes::Function + ".__call_internal__") ||
             startswith(ast->name, getMangledFunc("std.internal.dlopen", "_call_c"))) {
    return generateFunctionCallInternalAST(type);
  } else if (startswith(ast->name, StdlibTypes::Union + ".__new__")) {
    return generateUnionNewAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "_dispatch"))) {
    return generateUnionDispatchAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "__iter__"))) {
    return generateUnionIteratorAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "_binary"))) {
    return generateUnionBinaryAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::FixedDict, "_keys"))) {
    return generateNamedKeysAST(type);
  } else if (startswith(ast->name, getMangledMethod("", StdlibTypes::Magic, "mul"))) {
    return generateTupleMulAST(type);
  } else if (startswith(ast->name, getMangledMethod("", "TypeInfo", "_init_params"))) {
    return generateTypeInfoInitAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", "TypeInfo", "_value_method_id"))) {
    return N<SuiteStmt>(N<ReturnStmt>(
        N<IntExpr>(valueMethodId(getStrLiteral(extractFuncGeneric(type))))));
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::SuperType, "_dispatch"))) {
    return generateSuperDispatchAST(type);
  }
  return nullptr;
}

SuiteStmt *TypecheckVisitor::generateTypeInfoInitAST(FuncType *type) {
  auto t = extractFuncGeneric(type)->getClass();
  if (!t || !t->canRealize())
    return nullptr;

  auto suite = N<SuiteStmt>();
  // Add extra initialization here!
  suite->addStmt(N<AssignStmt>(N<DotExpr>(N<IdExpr>("self"), "_base_name"),
                               N<StringExpr>(t->name)));
  if (!t->is(StdlibTypes::UnrealizedType)) {
    for (auto &g : t->generics) {
      auto tp = g.getType()->shared_from_this();
      if (tp->getStatic())
        tp = tp->getStatic()->getNonStaticType()->shared_from_this();
      if (tp->getFunc()) {
        tp = std::make_shared<ClassType>(realize(tp.get())->getClass());
      }
      suite->addStmt(N<ExprStmt>(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", "TypeInfo", "cache")),
          std::vector<CallArg>{CallArg{"vtable", N<IdExpr>("vt")},
                               CallArg{"T", N<IdExpr>(tp->realizedName())}})));
      suite->addStmt(N<ExprStmt>(
          N<CallExpr>(N<DotExpr>(N<DotExpr>(N<IdExpr>("self"), "_params"), "append"),
                      N<IntExpr>(getClassRealization(tp.get())->id))));
    }
  }
  size_t fi = 0;
  for (auto &[fn, ft] : getClassRealization(t)->fields) {
    auto tp = ft.get();
    auto stat = tp->getStatic();
    if (stat)
      tp = stat->getNonStaticType();
    suite->addStmt(N<ExprStmt>(N<CallExpr>(
        N<IdExpr>(getMangledMethod("", "TypeInfo", "cache")),
        std::vector<CallArg>{CallArg{"vtable", N<IdExpr>("vt")},
                             CallArg{"T", N<IdExpr>(tp->realizedName())}})));
    suite->addStmt(N<ExprStmt>(N<CallExpr>(
        N<DotExpr>(N<DotExpr>(N<IdExpr>("self"), "_fields"), "append"),
        N<TupleExpr>(std::vector<Expr *>{
            N<StringExpr>(fn), N<IntExpr>(getClassRealization(tp)->id),
            N<CallExpr>(
                N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_get_class_offset")),
                N<IdExpr>(t->realizedName()), N<IntExpr>(fi++))}))));
  }
  return suite;
}

SuiteStmt *TypecheckVisitor::generateSuperDispatchAST(FuncType *type) {
  auto attr = extractFuncGeneric(type)->getStrStatic();
  if (!attr)
    return nullptr;

  auto superTyp = extractFuncArgType(type)->getClass();
  auto typ = extractClassGeneric(superTyp)->getClass();
  auto suite = clone(getFunction(type->getFuncName())->ast->getSuite());

  seqassert(extractFuncArgType(type, 1)->is(StdlibTypes::Tuple) &&
                extractFuncArgType(type, 2)->is(StdlibTypes::FixedDict),
            "invalid arguments");
  std::vector<CallArg> callArgs;
  callArgs.emplace_back("", N<NoneExpr>());
  for (auto &g : extractFuncArgType(type, 1)->getClass()->generics) {
    callArgs.emplace_back("", N<NoneExpr>());
    callArgs.back().getExpr()->setType(g.getType()->shared_from_this());
  }
  auto id = getIntLiteral(extractFuncArgType(type, 2));
  const auto &names = ctx->cache->generatedTupleNames[id];
  auto kwt = extractClassGeneric(extractFuncArgType(type, 2), 1)->getClass();
  for (size_t gi = 0; gi < kwt->generics.size(); gi++) {
    callArgs.emplace_back(names[gi], N<NoneExpr>());
    callArgs.back().getExpr()->setType(kwt->generics[gi].getType()->shared_from_this());
  }

  auto key = fmt::format("super.{}.{}({},{})", typ->realizedName(), attr->value,
                         extractFuncArgType(type, 1)->realizedName(),
                         extractFuncArgType(type, 2)->realizedName());
  auto [entry, inserted] =
      ctx->cache->thunkIds.emplace(key, ctx->cache->thunkIds.size() + 1);
  auto thunkId = entry->second;
  ctx->cache->superCalls[thunkId] =
      std::static_pointer_cast<FuncType>(type->shared_from_this());
  auto mro = getMRO(typ);
  for (auto base = std::next(mro.begin()); base != mro.end(); ++base) {
    realize(base->get());
    callArgs[0].getExpr()->setType(*base);
    auto methods =
        findMatchingMethods(base->get()->getClass(),
                            findMethod(base->get()->getClass(), attr->value), callArgs);
    if (methods.empty())
      continue;
    auto *call = N<CallExpr>(
        N<DotExpr>(N<IdExpr>((*base)->realizedName()), attr->value),
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_force_cast")),
                    N<DotExpr>(N<IdExpr>("self"), "_obj"),
                    N<IdExpr>((*base)->realizedName())),
        N<StarExpr>(N<IdExpr>("args")), N<KeywordStarExpr>(N<IdExpr>("kwargs")));
    call->setAttribute(Attr::ExprVirtual, static_cast<int64_t>(thunkId));
    return N<SuiteStmt>(N<ReturnStmt>(call));
  }
  E(Error::CUSTOM, getSrcInfo(), "super has no matching method '{}'", attr->value);
  return nullptr;
}

} // namespace codon::ast

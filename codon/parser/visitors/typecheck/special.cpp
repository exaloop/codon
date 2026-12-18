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

/// Transform named tuples.
/// @example
///   `namedtuple("NT", ["a", ("b", int)])` -> ```@tuple
///                                               class NT[T1]:
///                                                 a: T1
///                                                 b: int```
Expr *TypecheckVisitor::transformNamedTuple(CallExpr *expr) {
  // Ensure that namedtuple call is valid
  auto name = getStrLiteral(extractFuncGeneric(expr->getExpr()->getType()));
  if (expr->size() != 1)
    E(Error::CALL_NAMEDTUPLE, expr);

  // Construct the class statement
  std::vector<Param> generics, params;
  auto orig = cast<TupleExpr>(expr->front().getExpr()->getOrigExpr());
  if (!orig)
    E(Error::CALL_NAMEDTUPLE, expr);
  size_t ti = 1;
  for (auto *i : *orig) {
    if (auto s = cast<StringExpr>(i)) {
      generics.emplace_back(fmt::format("T{}", ti), N<IdExpr>(StdlibTypes::Type),
                            nullptr, true);
      params.emplace_back(s->getValue(), N<IdExpr>(fmt::format("T{}", ti++)), nullptr);
      continue;
    }
    auto t = cast<TupleExpr>(i);
    if (t && t->size() == 2 && cast<StringExpr>((*t)[0])) {
      params.emplace_back(cast<StringExpr>((*t)[0])->getValue(), transformType((*t)[1]),
                          nullptr);
      continue;
    }
    E(Error::CALL_NAMEDTUPLE, i);
  }
  for (auto &g : generics)
    params.push_back(g);
  auto cls = N<SuiteStmt>(
      N<ClassStmt>(name, params, nullptr, std::vector<Expr *>{N<IdExpr>("tuple")}));
  if (auto err = ast::ScopingVisitor::apply(ctx->cache, cls))
    throw exc::ParserException(std::move(err));
  prependStmts->push_back(transform(cls));
  return transformType(N<IdExpr>(name));
}

/// Transform partial calls (Python syntax).
/// @example
///   `partial(foo, 1, a=2)` -> `foo(1, a=2, ...)`
Expr *TypecheckVisitor::transformFunctoolsPartial(CallExpr *expr) {
  auto arguments = expr->items;
  std::vector<Stmt *> prepends;
  // Unpack only the prefix to find the proper target.
  // Remaining arguments must keep their context / eval order
  while (!arguments.empty() && cast<StarExpr>(arguments.front().getExpr())) {
    auto *prefix =
        N<CallExpr>(expr->getExpr(), std::vector<CallArg>{arguments.front()});
    PartialCallData part;
    if (!transformCallArgs(prefix, part))
      return nullptr;
    arguments.erase(arguments.begin());
    arguments.insert(arguments.begin(), prefix->items.begin(), prefix->items.end());
    for (auto &[position, value] : part.emptyExpansions)
      prepends.push_back(N<ExprStmt>(value));
  }
  if (arguments.empty())
    E(Error::CALL_PARTIAL, getSrcInfo());
  std::vector<CallArg> args(arguments.begin() + 1, arguments.end());
  args.emplace_back("", N<EllipsisExpr>(EllipsisExpr::PARTIAL));
  Expr *target = arguments.front().value;
  if (hasSideEffect(target)) {
    auto name = getTemporaryVar("partial_fn");
    prepends.push_back(
        N<AssignStmt>(N<IdExpr>(name), target, getParamType(target->getType())));
    target = N<IdExpr>(name);
  }
  Expr *call = N<CallExpr>(target, args);
  if (!prepends.empty())
    call = N<StmtExpr>(prepends, call);
  return transform(call);
}

/// Typecheck superf method. This method provides the access to the previous matching
/// overload.
/// @example
///   ```class cls:
///        def foo(): print('foo 1')
///        def foo():
///          superf()  # access the previous foo
///          print('foo 2')
///      cls.foo()```
///   prints "foo 1" followed by "foo 2"
Expr *TypecheckVisitor::transformSuperF(CallExpr *expr) {
  auto func = ctx->getBase()->type->getFunc();

  // Find list of matching superf methods
  std::vector<types::FuncType *> supers;
  if (!isDispatch(func)) {
    if (auto a = func->ast->getAttribute<ir::StringValueAttribute>(Attr::ParentClass)) {
      auto c = getClass(a->value);
      if (auto m = in(c->methods, getUnmangledName(func->getFuncName()))) {
        for (auto &overload : getOverloads(*m)) {
          if (isDispatch(overload))
            continue;
          if (overload == func->getFuncName())
            break;
          supers.emplace_back(getFunction(overload)->getType());
        }
      }
      std::ranges::reverse(supers);
    }
  }
  if (supers.empty())
    E(Error::CALL_SUPERF, expr);

  seqassert(expr->size() == 1 && cast<CallExpr>(expr->begin()->getExpr()),
            "bad superf call");
  std::vector<CallArg> newArgs;
  for (const auto &a : *cast<CallExpr>(expr->begin()->getExpr()))
    newArgs.emplace_back(a.getExpr());
  auto m = findMatchingMethods(
      func->funcParent ? func->funcParent->getClass() : nullptr, supers, newArgs);
  if (m.empty())
    E(Error::CALL_SUPERF, expr);
  auto c = transform(N<CallExpr>(N<IdExpr>(m[0]->getFuncName()), newArgs));
  return c;
}

/// Typecheck and transform super method. Replace it with the current self object cast
/// to the first inherited type.
/// TODO: only an empty super() is currently supported.
Expr *TypecheckVisitor::transformSuper() {
  if (!ctx->getBase()->type)
    E(Error::CALL_SUPER_PARENT, getSrcInfo());
  auto funcTyp = ctx->getBase()->type->getFunc();
  if (!funcTyp || !funcTyp->ast->hasAttribute(Attr::Method))
    E(Error::CALL_SUPER_PARENT, getSrcInfo());
  if (funcTyp->empty())
    E(Error::CALL_SUPER_PARENT, getSrcInfo());

  ClassType *typ = extractFuncArgType(funcTyp)->getClass();
  auto self = N<IdExpr>(funcTyp->ast->begin()->name);
  self->setType(typ->shared_from_this());
  // Self may specialize an inherited method for a derived receiver. super()
  // must still start after the method's defining class, not after Self.
  auto *lexical = funcTyp->funcParent ? funcTyp->funcParent->getClass() : typ;
  auto typExpr = N<IdExpr>(lexical->name);
  typExpr->setType(instantiateTypeVar(lexical));
  return transform(
      N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::SuperType, "__new__")),
                  typExpr, self));
}

/// Typecheck __ptr__ method. This method creates a pointer to an object. Ensure that
/// the argument is a variable binding.
Expr *TypecheckVisitor::transformPtr(CallExpr *expr) {
  {
    // No narrowing for ptrs—we need real address!
    SetInScope suppress(&ctx->state.suppressNarrowing, true);
    expr->begin()->value = transform(expr->begin()->getExpr());
  }

  auto head = getHeadExpr(expr->begin()->getExpr());
  for (;;) {
    auto t = extractClassType(head);
    if (!t)
      return nullptr;

    if (auto id = cast<IdExpr>(head)) {
      auto val = id ? ctx->find(id->getValue(), getTime()) : nullptr;
      if (!val || !val->isVar())
        E(Error::CALL_PTR_VAR, expr->begin()->getExpr());
      break;
    } else if (auto dot = cast<DotExpr>(head)) {
      head = dot->getExpr();
    } else {
      E(Error::CALL_PTR_VAR, expr->begin()->getExpr());
      break;
    }
  }

  // Invalidate all narrows because pointers are wild!
  if (auto path = extractNarrowingPath(expr->begin()->getExpr()))
    killNarrowingPath(*path);

  unify(expr->getType(), instantiateType(getStdLibType(StdlibTypes::Ptr),
                                         {expr->begin()->getExpr()->getType()}));
  if (expr->begin()->getExpr()->isDone())
    expr->setDone();
  return nullptr;
}

/// Typecheck __array__ method. This method creates a stack-allocated array via
/// alloca.
Expr *TypecheckVisitor::transformArray(CallExpr *expr) {
  auto arrTyp = expr->expr->getType()->getFunc();
  unify(expr->getType(),
        instantiateType(getStdLibType(StdlibTypes::Ptr),
                        {extractClassGeneric(arrTyp->getParentType())}));
  if (realize(expr->getType()))
    expr->setDone();
  return nullptr;
}

/// Transform isinstance / static.isinstance method to a static or runtime boolean
/// expression. Special cases:
///   `isinstance(obj, ByVal)` is True if `type(obj)` is a tuple type
///   `isinstance(obj, ByRef)` is True if `type(obj)` is a reference type
Expr *TypecheckVisitor::transformIsInstance(CallExpr *expr, bool allowDynamic) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  if (allowDynamic && expr->begin()->getExpr())
    expr->begin()->getExpr()->setAttribute(Attr::ExprNoNarrow);
  expr->begin()->value = transform(expr->begin()->getExpr());
  auto typ = expr->begin()->getExpr()->getClassType();
  if (!typ || !typ->canRealize())
    return nullptr;

  if (allowDynamic && expr->begin()->getExpr())
    expr->begin()->getExpr()->setAttribute(Attr::ExprNoNarrow);
  expr->begin()->value = transform(expr->begin()->getExpr()); // again to realize it

  auto *objExpr = expr->begin()->value;
  const bool objIsType = isTypeExpr(objExpr);
  const auto fnName =
      allowDynamic ? StdlibTypes::IsInstance
                   : getMangledFunc("std.internal.static", "isinstance");

  auto makeBool = [&](bool val, Expr *srcObj) -> Expr * {
    auto *res = N<BoolExpr>(val);
    if (!isTypeExpr(srcObj) && hasSideEffect(srcObj))
      return transform(N<StmtExpr>(N<ExprStmt>(srcObj), res));
    return transform(res);
  };

  auto expandOr = [&](Expr *srcObj, const std::vector<Expr *> &targets) -> Expr * {
    if (targets.empty())
      return makeBool(false, srcObj);
    Stmt *bind = nullptr;
    Expr *targetObj = srcObj;
    if (!isTypeExpr(srcObj) && hasSideEffect(srcObj)) {
      auto tmp = getTemporaryVar("inst");
      bind = N<AssignStmt>(N<IdExpr>(tmp), srcObj);
      targetObj = N<IdExpr>(tmp);
    }
    Expr *result = N<BoolExpr>(false);
    for (auto *t : targets) {
      result = N<BinaryExpr>(result, "||",
                             N<CallExpr>(N<IdExpr>(fnName), clone(targetObj), t));
    }
    if (bind)
      result = N<StmtExpr>(bind, result);
    return transform(result);
  };

  typ = extractClassType(typ);
  auto &typExpr = (*expr)[1].value;
  TupleExpr *tupExpr = cast<TupleExpr>(typExpr);
  if (!tupExpr && cast<CallExpr>(typExpr) && typExpr->getOrigExpr())
    tupExpr = cast<TupleExpr>(typExpr->getOrigExpr());
  if (tupExpr) {
    // Handle `isinstance(obj, (type1, type2, ...))`
    std::vector<Expr *> targets;
    targets.reserve(tupExpr->size());
    for (auto *i : *tupExpr)
      targets.push_back(clone(i));
    return expandOr(objExpr, targets);
  }

  auto tei = cast<IdExpr>(typExpr);
  if (isTypeExpr(typExpr) && extractType(typExpr)->is(StdlibTypes::Type)) {
    return makeBool(objIsType || typ->is(StdlibTypes::TypeWrap), objExpr);
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::ByVal + "]") {
    return makeBool(typ->isRecord(), objExpr);
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::ByRef + "]") {
    return makeBool(!typ->isRecord(), objExpr);
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::Tuple + "]") {
    if (!allowDynamic || objIsType ||
        (!typ->getUnion() && !typ->is(StdlibTypes::Optional) &&
         !typ->is(StdlibTypes::Any))) {
      return makeBool(typ->is(StdlibTypes::Tuple), objExpr);
    }
  } else if (typExpr->getType()->is(StdlibTypes::PyObject)) {
    if (allowDynamic && !objIsType && typ->is(StdlibTypes::PyObject)) {
      return transform(
          N<CallExpr>(N<IdExpr>(getMangledFunc("std.internal.python", "_isinstance")),
                      objExpr, (*expr)[1].getExpr()));
    } else {
      return makeBool(false, objExpr);
    }
  }

  typExpr = transformType(typExpr);
  auto targetType = extractType(typExpr);
  auto targetClass = targetType->getClass();
  // A class value can be known before the class's RTTI layout is available
  const auto &incomplete = ctx->cache->incompleteClasses;
  if (!targetClass || incomplete.contains(targetClass->name.str()) ||
      incomplete.contains(typ->name.str()))
    return nullptr;

  // Support isinstance(obj, LiteralTuple)
  if (targetClass->is(StdlibTypes::LiteralTuple) &&
      (!allowDynamic || objIsType ||
       (!typ->is(StdlibTypes::Any) && !typ->getUnion() &&
        !typ->is(StdlibTypes::Optional)))) {
    return makeBool(typ->literalTuple, objExpr);
  }

  // Check exact / generic static type match
  if (targetClass->name == typ->name) {
    types::Type::Unification us;
    // Let LiteralTuple typecheck with isinstance(obj, Tuple[...])
    auto storage = typ->literalTuple && !targetClass->literalTuple
                       ? getTupleStorageType(typ)
                       : nullptr;
    auto s = (storage ? storage.get() : typ)->unify(targetType, &us);
    us.undo();
    if (s >= 0)
      return makeBool(true, objExpr);
  }

  // Support `isinstance(obj, T1 | T2)` / `isinstance(obj, Union[T1, T2])`
  if (auto *targetUnion = targetType->getUnion();
      targetUnion && targetUnion->canRealize()) {
    auto members = targetUnion->getRealizationTypes();
    std::vector<Expr *> targets;
    targets.reserve(members.size());
    for (auto *m : members) {
      auto *rm = realize(m);
      if (!rm)
        return nullptr;
      targets.push_back(N<IdExpr>(rm->getClass()->realizedName()));
    }
    return expandOr(objExpr, targets);
  }

  // Compile-time RTTI superclass match
  if (getClass(targetClass)->hasRTTI() && getClass(typ)->hasRTTI()) {
    for (auto &tx : getMRO(typ)) {
      types::Type::Unification us;
      auto s = tx->unify(targetType, &us);
      us.undo();
      if (s >= 0)
        return makeBool(true, objExpr);
    }
  }

  if (!allowDynamic || objIsType)
    return makeBool(false, objExpr);

  // Whether isinstance is never True, always True (both static),
  // or to be determined at runtime
  enum class MatchKind { Never, Always, Dynamic };
  auto classify = [&](auto &&self, ClassType *src, Type *dst) -> MatchKind {
    auto *dstCls = dst->getClass();
    if (!src || !dstCls)
      return MatchKind::Never;
    if (dstCls->is(StdlibTypes::Tuple) && dstCls->generics.empty() &&
        !src->is(StdlibTypes::Any) && !src->is(StdlibTypes::Optional) &&
        !src->getUnion())
      return src->is(StdlibTypes::Tuple) ? MatchKind::Always : MatchKind::Never;
    if (dstCls->is(StdlibTypes::LiteralTuple) && !src->is(StdlibTypes::Any) &&
        !src->is(StdlibTypes::Optional) && !src->getUnion())
      return src->literalTuple ? MatchKind::Always : MatchKind::Never;
    if (dstCls->name == src->name) {
      types::Type::Unification us;
      auto storage = src->literalTuple && !dstCls->literalTuple
                         ? getTupleStorageType(src)
                         : nullptr;
      auto s = (storage ? storage.get() : src)->unify(dst, &us);
      us.undo();
      if (s >= 0)
        return MatchKind::Always;
      if (!src->getUnion())
        return MatchKind::Never;
    }
    if (src->is(StdlibTypes::Any))
      return MatchKind::Dynamic;
    if (src->is(StdlibTypes::Optional)) {
      auto *inner = extractClassGeneric(src)->getClass();
      if (!inner)
        return MatchKind::Never;
      if (inner->is(StdlibTypes::NoneType))
        return dstCls->is(StdlibTypes::NoneType) ? MatchKind::Always : MatchKind::Never;
      if (dstCls->is(StdlibTypes::NoneType))
        return MatchKind::Dynamic;
      return self(self, inner, dst) == MatchKind::Never ? MatchKind::Never
                                                        : MatchKind::Dynamic;
    }
    if (src->getUnion()) {
      bool anyAlways = false, anyNever = false, anyDyn = false;
      for (auto *m : src->getUnion()->getRealizationTypes()) {
        auto k = self(self, m->getClass(), dst);
        anyAlways |= (k == MatchKind::Always);
        anyNever |= (k == MatchKind::Never);
        anyDyn |= (k == MatchKind::Dynamic);
      }
      if (!anyNever && !anyDyn && anyAlways)
        return MatchKind::Always;
      if (!anyAlways && !anyDyn)
        return MatchKind::Never;
      return MatchKind::Dynamic;
    }
    if (src->is(StdlibTypes::PyObject) && dstCls->is(StdlibTypes::PyObject))
      return MatchKind::Dynamic;
    if (getClass(dstCls)->hasRTTI() && getClass(src)->hasRTTI()) {
      for (auto &tx : getMRO(src)) {
        types::Type::Unification us;
        auto s = tx->unify(dst, &us);
        us.undo();
        if (s >= 0)
          return MatchKind::Always;
      }
      for (auto &tx : getMRO(dstCls)) {
        types::Type::Unification us;
        auto s = tx->unify(src, &us);
        us.undo();
        if (s >= 0)
          return MatchKind::Dynamic;
      }
    }
    return MatchKind::Never;
  };

  // Runtime check for Union values
  if (typ->getUnion()) {
    auto unionTypes = typ->getUnion()->getRealizationTypes();
    std::vector<std::pair<int, MatchKind>> matches;
    bool allAlways = !unionTypes.empty();
    for (size_t ui = 0; ui < unionTypes.size(); ui++) {
      auto k = classify(classify, unionTypes[ui]->getClass(), targetType);
      if (k != MatchKind::Always)
        allAlways = false;
      if (k != MatchKind::Never)
        matches.emplace_back(static_cast<int>(ui), k);
    }
    if (allAlways)
      return makeBool(true, objExpr);
    if (matches.empty())
      return makeBool(false, objExpr);

    Stmt *bind = nullptr;
    Expr *targetObj = objExpr;
    if (hasSideEffect(objExpr) &&
        (matches.size() > 1 || matches.front().second == MatchKind::Dynamic)) {
      auto tmp = getTemporaryVar("inst");
      bind = N<AssignStmt>(N<IdExpr>(tmp), objExpr);
      targetObj = N<IdExpr>(tmp);
    }
    Expr *result = nullptr;
    for (const auto &[tag, kind] : matches) {
      auto *tagArg = clone(targetObj);
      tagArg->setAttribute(Attr::ExprNoNarrow);
      Expr *tagCheck = N<BinaryExpr>(
          N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get_tag"), tagArg),
          "==", N<IntExpr>(tag));
      Expr *clause = tagCheck;
      if (kind == MatchKind::Dynamic) {
        auto *rm = realize(unionTypes[tag]);
        if (!rm)
          return nullptr;
        auto *dataArg = clone(targetObj);
        dataArg->setAttribute(Attr::ExprNoNarrow);
        Expr *data = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get_data"),
                                 dataArg, N<IdExpr>(rm->getClass()->realizedName()));
        clause = N<BinaryExpr>(
            tagCheck, "&&",
            N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance), data, clone(typExpr)));
      }
      result = result ? N<BinaryExpr>(result, "||", clause) : clause;
    }
    if (bind)
      result = N<StmtExpr>(bind, result);
    auto *transformed = transform(result);
    if (transformed && targetType->canRealize()) {
      // Handle narrowing
      bool imm = false;
      if (auto path = extractNarrowingPath(objExpr, &imm)) {
        TypeContext::ConditionFacts cf;
        cf.onTrue[*path] = {targetType->shared_from_this(), false, imm};
        if (unionTypes.size() == 2 && matches.size() == 1 &&
            matches.front().second == MatchKind::Always) {
          // If we have 2-union case such as isinstance(int|str,int),
          // mark onFalse to str (if it's not int, obviously)
          auto *other = unionTypes[1 - matches.front().first]->getClass();
          if (other && other->canRealize() && !other->is(StdlibTypes::NoneType)) {
            cf.onFalse[*path] = {other->shared_from_this(), false, imm};
          }
        }
        ctx->state.condFacts[transformed] = std::move(cf);
      }
    }
    return transformed;
  }

  // Runtime check for Optional values
  if (typ->is(StdlibTypes::Optional)) {
    auto *inner = extractClassGeneric(typ)->getClass();
    if (!inner)
      return makeBool(false, objExpr);
    if (inner->is(StdlibTypes::NoneType))
      return makeBool(targetClass->is(StdlibTypes::NoneType), objExpr);
    if (targetClass->is(StdlibTypes::NoneType)) {
      auto *transformed = transform(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "_isinstance")),
          objExpr, N<IdExpr>(StdlibTypes::NoneType)));
      if (transformed && inner->canRealize()) {
        bool imm = false;
        if (auto path = extractNarrowingPath(objExpr, &imm)) {
          TypeContext::ConditionFacts cf;
          cf.onTrue[*path] = {getStdLibType(StdlibTypes::NoneType)->shared_from_this(),
                              false, imm};
          cf.onFalse[*path] = {inner->shared_from_this(), false, imm};
          ctx->state.condFacts[transformed] = std::move(cf);
        }
      }
      return transformed;
    }
    auto innerKind = classify(classify, inner, targetType);
    if (innerKind == MatchKind::Never)
      return makeBool(false, objExpr);
    if (targetType->canRealize()) {
      auto *transformed = transform(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "_isinstance")),
          objExpr, typExpr));
      if (transformed) {
        bool imm = false;
        if (auto path = extractNarrowingPath(objExpr, &imm)) {
          TypeContext::ConditionFacts cf;
          cf.onTrue[*path] = {targetType->shared_from_this(), false, imm};
          ctx->state.condFacts[transformed] = std::move(cf);
        }
      }
      return transformed;
    }
    if (innerKind == MatchKind::Always) {
      auto *transformed = transform(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__has__")), objExpr));
      if (transformed && inner->canRealize()) {
        bool imm = false;
        if (auto path = extractNarrowingPath(objExpr, &imm)) {
          TypeContext::ConditionFacts cf;
          cf.onTrue[*path] = {inner->shared_from_this(), false, imm};
          ctx->state.condFacts[transformed] = std::move(cf);
        }
      }
      return transformed;
    }
    Stmt *bind = nullptr;
    Expr *targetObj = objExpr;
    if (hasSideEffect(objExpr)) {
      auto tmp = getTemporaryVar("inst");
      bind = N<AssignStmt>(N<IdExpr>(tmp), objExpr);
      targetObj = N<IdExpr>(tmp);
    }
    Expr *check =
        N<BinaryExpr>(N<CallExpr>(N<DotExpr>(clone(targetObj), "__has__")), "&&",
                      N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance),
                                  N<CallExpr>(N<DotExpr>(clone(targetObj), "__val__")),
                                  clone(typExpr)));
    if (bind)
      check = N<StmtExpr>(bind, check);
    return transform(check);
  }

  // Handle Anys
  std::string instCall = "_isinstance";
  if (typ->is(StdlibTypes::Any)) {
    auto *transformed = transform(
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Any, instCall)),
                    objExpr, (*expr)[1].getExpr()));
    if (transformed && targetType->canRealize()) {
      bool imm = false;
      if (auto path = extractNarrowingPath(objExpr, &imm)) {
        TypeContext::ConditionFacts cf;
        cf.onTrue[*path] = {targetType->shared_from_this(), false, imm};
        ctx->state.condFacts[transformed] = std::move(cf);
      }
    }
    return transformed;
  }

  if (getClass(targetClass)->hasRTTI() && getClass(typ)->hasRTTI()) {
    // Check whether the target can be a subtype of the value's static type. Besides
    // rejecting unrelated classes, this specializes target generics through its base
    // type (e.g. Future[int] against Task[R] binds R to int).
    for (auto &tx : getMRO(targetClass)) {
      types::Type::Unification us;
      if (tx->unify(typ, &us) >= 0) {
        auto *transformed = transform(N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, instCall)), objExpr,
            (*expr)[1].getExpr()));
        if (transformed && targetType->canRealize()) {
          bool imm = false;
          if (auto path = extractNarrowingPath(objExpr, &imm)) {
            TypeContext::ConditionFacts cf;
            cf.onTrue[*path] = {targetType->shared_from_this(), false, imm};
            ctx->state.condFacts[transformed] = std::move(cf);
          }
        }
        return transformed;
      }
      us.undo();
    }
  }

  return makeBool(false, objExpr);
}

/// Transform issubclass(cls, classinfo) following Python semantics.
Expr *TypecheckVisitor::transformIsSubclass(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  expr->begin()->value = transform(expr->begin()->getExpr());
  auto *clsExpr = expr->begin()->value;
  auto rawTyp = clsExpr->getClassType();
  if (!rawTyp || !rawTyp->canRealize())
    return nullptr;

  expr->begin()->value = transform(expr->begin()->getExpr());
  clsExpr = expr->begin()->value;
  rawTyp = clsExpr->getClassType();

  // Python interop
  auto &typExpr = (*expr)[1].value;
  if (typExpr->getType()->is(StdlibTypes::PyObject) &&
      rawTyp->is(StdlibTypes::PyObject)) {
    return transform(
        N<CallExpr>(N<IdExpr>(getMangledFunc("std.internal.python", "_issubclass")),
                    clsExpr, typExpr));
  }

  if (!isTypeExpr(clsExpr) && !rawTyp->is(StdlibTypes::TypeWrap))
    E(Error::CUSTOM, clsExpr, "issubclass() arg 1 must be a class");

  auto *clsType = rawTyp->is(StdlibTypes::TypeWrap)
                      ? extractClassGeneric(rawTyp)->getClass()
                      : extractClassType(rawTyp);
  if (!clsType || !clsType->canRealize())
    return nullptr;

  // Expand issubclass(x, (a, b)) into series of issubclass
  TupleExpr *tupExpr = cast<TupleExpr>(typExpr);
  if (!tupExpr && cast<CallExpr>(typExpr) && typExpr->getOrigExpr())
    tupExpr = cast<TupleExpr>(typExpr->getOrigExpr());
  if (tupExpr) {
    Expr *result = N<BoolExpr>(false);
    for (auto *i : *tupExpr) {
      result = N<BinaryExpr>(
          result, "||",
          N<CallExpr>(N<IdExpr>(StdlibTypes::IsSubclass), clone(clsExpr), clone(i)));
    }
    return transform(result);
  }

  // Pseudotypes
  auto tei = cast<IdExpr>(typExpr);
  if (isTypeExpr(typExpr) && extractType(typExpr)->is(StdlibTypes::Type)) {
    return transform(N<BoolExpr>(clsType->is(StdlibTypes::Type)));
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::Tuple + "]") {
    return transform(N<BoolExpr>(clsType->is(StdlibTypes::Tuple)));
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::ByVal + "]") {
    return transform(N<BoolExpr>(clsType->isRecord()));
  } else if (tei &&
             tei->getValue() == StdlibTypes::Type + "[" + StdlibTypes::ByRef + "]") {
    return transform(N<BoolExpr>(!clsType->isRecord()));
  } else if (typExpr->getType()->is(StdlibTypes::PyObject)) {
    return transform(N<BoolExpr>(false));
  }

  typExpr = transformType(typExpr);
  auto targetType = extractType(typExpr);
  auto targetClass = targetType->getClass();
  const auto &incomplete = ctx->cache->incompleteClasses;
  if (!targetClass || incomplete.contains(targetClass->name.str()) ||
      incomplete.contains(clsType->name.str()))
    return nullptr;

  if (targetClass->is(StdlibTypes::LiteralTuple))
    return transform(N<BoolExpr>(clsType->literalTuple));

  if (targetClass->name == clsType->name) {
    types::Type::Unification us;
    auto storage = clsType->literalTuple && !targetClass->literalTuple
                       ? getTupleStorageType(clsType)
                       : nullptr;
    auto s = (storage ? storage.get() : clsType)->unify(targetType, &us);
    us.undo();
    if (s >= 0)
      return transform(N<BoolExpr>(true));
  }

  if (auto *targetUnion = targetType->getUnion();
      targetUnion && targetUnion->canRealize()) {
    Expr *result = N<BoolExpr>(false);
    for (auto *m : targetUnion->getRealizationTypes()) {
      auto *rm = realize(m);
      if (!rm)
        return nullptr;
      result =
          N<BinaryExpr>(result, "||",
                        N<CallExpr>(N<IdExpr>(StdlibTypes::IsSubclass), clone(clsExpr),
                                    N<IdExpr>(rm->getClass()->realizedName())));
    }
    return transform(result);
  }

  if (getClass(targetClass)->hasRTTI() && getClass(clsType)->hasRTTI()) {
    for (auto &tx : getMRO(clsType)) {
      types::Type::Unification us;
      auto s = tx->unify(targetType, &us);
      us.undo();
      if (s >= 0)
        return transform(N<BoolExpr>(true));
    }
  }

  return transform(N<BoolExpr>(false));
}

/// Transform hasattr method to a static boolean expression.
/// This method also supports additional argument types that are used to check
/// for a matching overload (not available in Python).
Expr *TypecheckVisitor::transformHasAttr(CallExpr *expr, bool allow_dynamic) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  auto typ = extractClassType((*expr)[0].getExpr());
  if (typ && typ->is(StdlibTypes::TypeWrap))
    typ = extractClassGeneric(typ)->getClass();
  if (!typ)
    return nullptr;

  auto attr = getStrLiteral(extractFuncGeneric(expr->getExpr()->getType()));
  std::vector<std::pair<std::string, types::Type *>> args{{"", typ}};

  if (auto tup = cast<CallExpr>((*expr)[1].getExpr())) {
    for (auto &a : *tup) {
      a.value = transform(a.getExpr());
      if (!a.getExpr()->getClassType())
        return nullptr;
      auto t = extractType(a);
      args.emplace_back("", t->is(StdlibTypes::TypeWrap) ? extractClassGeneric(t) : t);
    }
  }
  for (auto &[n, ne] : extractRecord((*expr)[2].getExpr())) {
    ne = transform(ne);
    auto t = extractType(ne);
    args.emplace_back(n, t->is(StdlibTypes::TypeWrap) ? extractClassGeneric(t) : t);
  }

  if (typ->getUnion() && allow_dynamic) {
    Expr *cond = nullptr;
    auto unionTypes = typ->getUnion()->getRealizationTypes();
    for (auto &unionType : unionTypes) {
      auto tu = realize(unionType);
      if (!tu)
        return nullptr;
      auto te = N<IdExpr>(tu->getClass()->realizedName());
      auto e = N<BinaryExpr>(
          N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance), (*expr)[0].getExpr(), te),
          "&&", N<CallExpr>(N<IdExpr>(StdlibTypes::HasAttr), te, N<StringExpr>(attr)));
      cond = !cond ? e : N<BinaryExpr>(cond, "||", e);
    }
    if (!cond)
      return transform(N<BoolExpr>(false));
    return transform(cond);
  }

  // enum_test: __members__ is an ordinary ClassVar, so hasattr must include
  // class variables just as attribute lookup does (also through instances).
  bool exists = !findMethod(typ->getClass(), attr).empty() ||
                findMember(typ->getClass(), attr) || in(getClass(typ)->classVars, attr);
  if (exists && args.size() > 1) {
    exists &= findBestMethod(typ, attr, args) != nullptr;
  }

  if (!exists && allow_dynamic && getClass(typ)->hasRTTI()) {
    return transform(
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_hasattr")),
                    expr->begin()->getExpr(), N<StringExpr>(attr)));
  }
  return transform(N<BoolExpr>(exists));
}

/// Transform getattr method to a DotExpr.
Expr *TypecheckVisitor::transformGetAttr(CallExpr *expr) {
  auto attr = getStrLiteral(extractFuncGeneric(expr->expr->getType()));
  auto attrType = extractType(extractFuncGeneric(expr->expr->getType(), 1));
  auto [newExpr, found] = getAttr(expr->begin()->getExpr(), attr);

  auto typ = extractClassType((*expr)[0].getExpr());
  typ = typ && typ->is(StdlibTypes::TypeWrap) ? extractClassGeneric(typ)->getClass() : typ;
  if (!found) {
    if (!typ)
      return nullptr;
    if (getClass(typ)->hasRTTI()) {
      return transform(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_getattr")),
          expr->begin()->getExpr(), N<StringExpr>(attr),
          N<IdExpr>(attrType->realizedName())));
    } else {
      E(Error::DOT_NO_ATTR, expr, extractType(expr->begin()->getExpr())->prettyString(),
        attr);
    }
  } else {
    if (!newExpr)
      newExpr = transform(N<DotExpr>(expr->begin()->getExpr(), attr));
    if (!attrType->is(StdlibTypes::NoneType)) {
      if (wrapExpr(&newExpr, attrType))
        unify(newExpr->getType(), attrType);
    }
    return newExpr;
  }
  return nullptr;
}

/// Transform setattr method to a AssignMemberStmt.
Expr *TypecheckVisitor::transformSetAttr(CallExpr *expr) {
  auto attr = getStrLiteral(extractFuncGeneric(expr->expr->getType()));
  auto typ = extractClassType((*expr)[0].getExpr());
  typ = typ && typ->is(StdlibTypes::TypeWrap) ? extractClassGeneric(typ)->getClass() : typ;
  if (!typ)
    return nullptr;
  if (getClass(typ)->hasRTTI()) {
    auto [_, found] = getAttr(expr->begin()->getExpr(), attr);
    if (!found) {
      return transform(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_setattr")),
          expr->begin()->getExpr(), N<StringExpr>(attr), (*expr)[1].getExpr()));
    }
  }
  return transform(
      N<StmtExpr>(N<AssignMemberStmt>((*expr)[0].getExpr(), attr, (*expr)[1].getExpr()),
                  N<CallExpr>(N<IdExpr>(StdlibTypes::NoneType))));
}

/// Raise a compiler error.
Expr *TypecheckVisitor::transformCompileError(CallExpr *expr) const {
  auto msg = getStrLiteral(extractFuncGeneric(expr->expr->getType()));
  E(Error::CUSTOM, expr, msg.c_str());
  return nullptr;
}

/// Convert a class to a tuple.
Expr *TypecheckVisitor::transformTupleFn(CallExpr *expr) {
  for (auto &a : *expr)
    a.value = transform(a.getExpr());
  auto cls = extractClassType(expr->begin()->getExpr()->getType());
  if (!cls)
    return nullptr;

  if (!isTypeExpr(expr->begin()->getExpr())) {
    if (cls->is(StdlibTypes::FixedDict))
      return transform(N<CallExpr>(N<DotExpr>(expr->begin()->getExpr(), "keys")));
  }

  // tuple(ClassType) is a tuple type that corresponds to a class
  if (isTypeExpr(expr->begin()->getExpr())) {
    if (!realize(cls))
      return expr;

    std::vector<Expr *> items;
    auto ft = getClassFieldTypes(cls);
    for (size_t i = 0; i < ft.size(); i++) {
      auto rt = realize(ft[i].get());
      seqassert(rt, "cannot realize '{}' in {}", getClass(cls)->fields[i].name,
                cls->debugString(2));
      items.push_back(N<IdExpr>(rt->realizedName()));
    }
    auto e = transform(N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Tuple), items));
    return e;
  }

  std::vector<Expr *> args;
  std::string var = getTemporaryVar("tup");
  for (auto &field : getClassFields(cls))
    args.emplace_back(N<DotExpr>(N<IdExpr>(var), field.name));

  return transform(N<StmtExpr>(N<AssignStmt>(N<IdExpr>(var), expr->begin()->getExpr()),
                               N<TupleExpr>(args)));
}

/// Transform type function to a type IdExpr identifier.
Expr *TypecheckVisitor::transformTypeFn(CallExpr *expr) {
  expr->begin()->value = transform(expr->begin()->getExpr());
  auto value = expr->begin()->getExpr();
  auto valueType = value->getType();
  if (valueType->is(StdlibTypes::Optional) && valueType->hasUnbounds(false))
    return nullptr;
  // Metaclass is type[] w/o parameters: type(type) is type
  std::shared_ptr<ClassType> metaclass;
  if (isTypeExpr(value) || valueType->is(StdlibTypes::TypeWrap)) {
    metaclass = getMetaclassType();
    valueType = metaclass.get();
  }
  unify(expr->getType(), instantiateTypeVar(valueType));
  if (!realize(expr->getType()))
    return nullptr;

  auto e = N<IdExpr>(expr->getType()->realizedName());
  e->setType(expr->getType()->shared_from_this());
  e->setDone();
  return e;
}

} // namespace codon::ast

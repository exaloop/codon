// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "typecheck.h"

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <utility>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/ctx.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

/// Wrap an expression to coerce it to the expected type if the type of the expression
/// does not match it. Also unify types.
/// @example
///   expected `Generator`                -> `expr.__iter__()`
///   expected `float`, got `int`         -> `float(expr)`
///   expected `Optional[T]`, got `T`     -> `Optional(expr)`
///   expected `T`, got `Optional[T]`     -> `unwrap(expr)`
///   expected `Function`, got a function -> partialize function
///   expected `T`, got `Union[T...]`     -> `Union._get(expr, T)`
///   expected `Union[T...]`, got `T`     -> `Union._new(expr, Union[T...])`
///   expected base class, got derived    -> downcast to base class
/// @param allowUnwrap allow optional unwrapping.
bool TypecheckVisitor::wrapExpr(Expr **expr, Type *expectedType, FuncType *callee,
                                bool allowUnwrap) {
  if (expectedType && !expectedType->getUnbound()) {
    if (auto *orig = peelNarrowingRead(*expr)) {
      // Already narrowed?
      if ((*expr)->getType()->unify(expectedType, nullptr) < 0 &&
          orig->getType()->unify(expectedType, nullptr) >= 0) {
        // basically avoid Optional[T]->T->Optional[T]
        *expr = orig;
        return true;
      }
    }
  }
  auto [canWrap, newArgTyp, fn] = canWrapExpr((*expr)->getType(), expectedType, callee,
                                              allowUnwrap, cast<EllipsisExpr>(*expr));
  // TODO: get rid of this line one day!
  if ((*expr)->getType()->getStaticKind() &&
      (!expectedType || !expectedType->getStaticKind()))
    (*expr)->setType(getUnderlyingStaticType((*expr)->getType())->shared_from_this());
  if (canWrap && fn) {
    *expr = transform(fn(*expr));
  }
  return canWrap;
}

/// TODO: Fix return true/false logic
std::tuple<bool, TypePtr, std::function<Expr *(Expr *)>>
TypecheckVisitor::canWrapExpr(Type *exprType, Type *expectedType, FuncType *callee,
                              bool allowUnwrap, bool isEllipsis) {
  auto expectedClass = expectedType ? expectedType->getClass() : nullptr;
  auto exprClass = exprType ? exprType->getClass() : nullptr;
  static const auto noArgumentWrap =
      getMangledFunc("std.internal.attributes", "no_argument_wrap");
  auto doArgWrap = !callee || !callee->ast->hasFunctionAttribute(noArgumentWrap);
  if (!doArgWrap)
    return {true, expectedType ? expectedType->shared_from_this() : nullptr, nullptr};

  TypePtr type = nullptr;
  std::function<Expr *(Expr *)> fn = nullptr;

  // An ordinary tuple parameter can forget compile-time literals. Never
  // promote an ordinary tuple to a type that promises particular values.
  if (exprClass && exprClass->literalTuple && expectedClass &&
      !expectedClass->literalTuple &&
      (expectedClass->is(StdlibTypes::Tuple) ||
       expectedClass->is(StdlibTypes::NTuple))) {
    type = getTupleStorageType(exprClass);
    return {true, type, [this, type](Expr *expr) {
              return castTupleRepresentation(expr, type.get());
            }};
  }

  // Case: types are wrapped in TypeWrap when type is not expected
  if (callee && exprType->is(StdlibTypes::Type)) {
    auto c = extractClassType(exprType);
    if (!c)
      return {false, nullptr, nullptr};
    // Any type with a zero-argument __iter__ can satisfy a Generator parameter through
    // normal method lookup.
    if (expectedClass && expectedClass->is(StdlibTypes::Generator) &&
        findBestMethod(c, "__iter__", std::vector<types::Type *>{})) {
      auto iterator =
          transform(N<CallExpr>(N<DotExpr>(N<IdExpr>(c->realizedName()), "__iter__")));
      return {true, iterator->getType()->shared_from_this(),
              [this](Expr *expr) -> Expr * {
                return N<CallExpr>(N<DotExpr>(expr, "__iter__"));
              }};
    }
    if (!expectedType || !expectedType->is(StdlibTypes::Type)) {
      type = instantiateType(getStdLibType(StdlibTypes::TypeWrap),
                             std::vector<types::Type *>{c});
      fn = [&](Expr *expr) -> Expr * {
        return N<CallExpr>(N<IdExpr>(StdlibTypes::TypeWrap), expr);
      };
    }
    return {true, type, fn};
  }

  if (!expectedType || !expectedType->getStaticKind()) {
    if (exprType->getStaticKind()) {
      exprType = getUnderlyingStaticType(exprType);
      exprClass = exprType->getClass();
      type = exprType->shared_from_this();
    }
  }

  if (!exprClass && expectedClass &&
      (expectedClass->name == StdlibTypes::Generator ||
       expectedClass->name == StdlibTypes::Float ||
       expectedClass->name == StdlibTypes::Optional ||
       expectedClass->name == StdlibTypes::PyObject)) {
    return {false, nullptr, nullptr}; // argument type not yet known.
  }

  // Use Capsule ONLY if the type signature explicitly asks for it!
  if (allowUnwrap && expectedClass && expectedClass->is(StdlibTypes::Capsule) &&
      exprClass && !exprClass->is(StdlibTypes::Capsule)) {
    type = instantiateType(getStdLibType(StdlibTypes::Capsule),
                           std::vector<Type *>{exprClass});
    fn = [&](Expr *expr) -> Expr * {
      if (auto c = cast<CallExpr>(expr);
          c && isFunctionExpr(c->getExpr(),
                              getMangledMethod("", StdlibTypes::Capsule, "_get"))) {
        // Do not wrap already wrapped vars
        return c->begin()->getExpr();
      } else {
        return N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Capsule, "_make")), expr);
      }
    };
  }

  else if (expectedClass && !expectedClass->is(StdlibTypes::Any) &&
           !(expectedClass->is(StdlibTypes::Optional) &&
             extractClassGeneric(expectedClass)->is(StdlibTypes::Any)) &&
           exprClass && exprClass->is(StdlibTypes::Any)) {
    type = expectedClass->shared_from_this();
    fn = [this, type](Expr *expr) -> Expr * {
      auto r = realize(type.get());
      seqassert(r, "not realizable");
      return N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), expr,
                         N<IdExpr>(r->realizedName()));
    };
  } else if (expectedClass && expectedClass->is(StdlibTypes::Any) && exprClass &&
             !exprClass->is(StdlibTypes::Any)) {
    type = expectedClass->shared_from_this();
    fn = [&](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(StdlibTypes::Any), expr);
    };
  }

  else if (expectedClass && expectedClass->is(StdlibTypes::Generator) &&
           !exprClass->is(expectedClass->name) &&
           !(allowUnwrap && exprClass->is(StdlibTypes::Optional)) && !isEllipsis) {
    // Select proper overload for type
    auto *method =
        findBestMethod(exprClass, "__iter__", std::vector<Type *>{exprClass});
    if (!method) {
      if (ctx->cache->incompleteClasses.contains(exprClass->name.str()))
        return {false, nullptr, nullptr};
      return {true, nullptr, nullptr};
    }
    auto iterator = instantiateType(method, exprClass);
    type = iterator->getFunc()->getRetType()->shared_from_this();
    fn = [&](Expr *expr) -> Expr * {
      return N<CallExpr>(N<DotExpr>(expr, "__iter__"));
    };
  }

  else if (expectedClass && expectedClass->is(StdlibTypes::Float) &&
           exprClass->is(StdlibTypes::Int)) {
    type = instantiateType(expectedClass);
    fn = [&](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(StdlibTypes::Float), expr);
    };
  }

  else if (!callee && expectedClass && expectedClass->is(StdlibTypes::Bool) &&
           exprClass && !exprClass->is(StdlibTypes::Bool)) {
    // Do not do this in function calls---only use for if-else wrapping
    type = instantiateType(expectedClass);
    fn = [&](Expr *expr) -> Expr * {
      return N<CallExpr>(N<DotExpr>(expr, "__bool__"));
    };
  }

  else if (expectedClass && expectedClass->is(StdlibTypes::Optional) && exprClass &&
           !exprClass->is(expectedClass->name)) {
    // Converting NoneType to Optional[T] constructs an absent value.
    if (exprClass->is(StdlibTypes::NoneType)) {
      type = expectedClass->shared_from_this();
      auto payload = extractClassGeneric(expectedClass)->shared_from_this();
      fn = [this, type, payload](Expr *expr) -> Expr * {
        auto constructor = N<IdExpr>(StdlibTypes::Optional);
        constructor->setType(instantiateTypeVar(type.get()));
        auto member = N<IdExpr>("T");
        member->setType(instantiateTypeVar(payload.get()));
        member->setDone();
        return N<CallExpr>(N<DotExpr>(constructor, "_from_none"), expr, member);
      };
      return {true, type, fn};
    }
    auto expectedUnwrap = extractClassGeneric(expectedClass);
    auto [ok, tp, fnp] =
        canWrapExpr(exprClass, expectedUnwrap, callee, allowUnwrap, isEllipsis);
    if (!ok)
      return {false, nullptr, nullptr};
    type = instantiateType(getStdLibType(StdlibTypes::Optional),
                           std::vector<Type *>{tp ? tp.get() : exprClass});
    fn = [this, fnp](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(StdlibTypes::Optional), fnp ? fnp(expr) : expr);
    };
  } else if (allowUnwrap && expectedClass && exprClass &&
             exprClass->is(StdlibTypes::Optional) &&
             !exprClass->is(expectedClass->name) &&
             !(expectedClass->getUnion() && expectedClass->canRealize() &&
               std::ranges::any_of(expectedClass->getUnion()->getRealizationTypes(),
                                   [](auto *member) {
                                     return member->is(StdlibTypes::Optional);
                                   }))) { // unwrap optional
    auto exprUnwrap = extractClassGeneric(exprClass);
    auto [ok, tp, fnp] =
        canWrapExpr(exprUnwrap, expectedClass, callee, allowUnwrap, isEllipsis);
    if (!ok)
      return {false, nullptr, nullptr};
    type = instantiateType(tp ? tp.get() : extractClassGeneric(exprClass));
    fn = [this, fnp](Expr *expr) -> Expr * {
      Expr *unwrapped = N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), expr);
      return fnp ? fnp(unwrapped) : unwrapped;
    };
  }

  else if (expectedClass && expectedClass->is(StdlibTypes::PyObject) &&
           !exprClass->is(expectedClass->name)) { // wrap to pyobj
    if (findMethod(exprClass, "__to_py__").empty())
      return {false, nullptr, nullptr};
    type = instantiateType(expectedClass);
    fn = [&](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(StdlibTypes::PyObject),
                         N<CallExpr>(N<DotExpr>(expr, "__to_py__")));
    };
  } else if (allowUnwrap && expectedClass && exprClass &&
             exprClass->is(StdlibTypes::PyObject) &&
             !exprClass->is(expectedClass->name)) { // unwrap pyobj
    if (findMethod(expectedClass, "__from_py__").empty())
      return {false, nullptr, nullptr};
    type = instantiateType(expectedClass);
    auto texpr = N<IdExpr>(expectedClass->name);
    texpr->setType(expectedType->shared_from_this());
    fn = [this, texpr](Expr *expr) -> Expr * {
      return N<CallExpr>(N<DotExpr>(texpr, "__from_py__"), N<DotExpr>(expr, "p"));
    };
  }

  else if (expectedClass && expectedClass->is(StdlibTypes::Callable) && exprClass &&
           (exprClass->getPartial() || exprClass->getFunc() ||
            exprClass->is(StdlibTypes::Function))) {
    auto [ok, callableType, callableFn] =
        canWrapCallable(exprClass, expectedClass, expectedType);
    if (!ok)
      return {false, nullptr, nullptr};
    type = std::move(callableType);
    fn = std::move(callableFn);
  } else if (callee && exprClass && exprType->getFunc() &&
             !(expectedClass && expectedClass->is(StdlibTypes::Function))) {
    // Wrap raw Seq functions into Partial(...) call for easy realization.
    // Special case: Seq functions are embedded (via lambda!)
    if (expectedClass)
      type = instantiateType(expectedClass);
    auto fnName = exprType->getFunc()->ast->getName();
    fn = [&, fnName](Expr *expr) -> Expr * {
      auto p = N<CallExpr>(N<IdExpr>(fnName), N<EllipsisExpr>(EllipsisExpr::PARTIAL));
      if (auto se = cast<StmtExpr>(expr))
        return N<StmtExpr>(se->items, p);
      return p;
    };
  } else if (expectedClass && expectedClass->is(StdlibTypes::Function) && exprClass &&
             exprClass->getPartial() && exprClass->getPartial()->isPartialEmpty()) {
    type = instantiateType(expectedClass);
    auto fnName = exprClass->getPartial()->getPartialFunc()->ast->name;
    auto t = instantiateType(ctx->forceFind(fnName)->getType());
    if (type->unify(t.get(), nullptr) >= 0)
      fn = [this, fnName](Expr *expr) -> Expr * { return N<IdExpr>(fnName); };
    else
      type = nullptr;
  }

  else if (allowUnwrap && exprClass && exprType->getUnion() && expectedClass &&
           !expectedClass->getUnion()) {
    // Extract union types via Union._get
    if (auto t = realize(expectedClass)) {
      auto e = realize(exprType);
      if (!e)
        return {false, nullptr, nullptr};
      bool ok = false;
      for (auto &ut : e->getUnion()->getRealizationTypes()) {
        if (ut->unify(t, nullptr) >= 0 ||
            (ut->is(StdlibTypes::Optional) &&
             (t->is(StdlibTypes::NoneType) ||
              extractClassGeneric(ut)->unify(t, nullptr) >= 0))) {
          ok = true;
          break;
        }
      }
      if (ok) {
        type = t->shared_from_this();
        fn = [this, type](Expr *expr) -> Expr * {
          return N<CallExpr>(
              N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get")), expr,
              N<IdExpr>(type->realizedName()));
        };
      }
    } else {
      return {false, nullptr, nullptr};
    }
  } else if (exprClass && expectedClass && expectedClass->getUnion()) {
    // Make union types via Union._new
    if (auto t = realize(expectedClass)) {
      if (expectedClass->unify(exprClass, nullptr) == -1) {
        bool compatible = true;
        if (!allowUnwrap) {
          auto *dstUnion = t->getUnion();
          auto memberMatches = [&](ClassType *src, Type *ut) -> bool {
            if (canUnify(src, ut))
              return true;
            auto *utCls = ut->getClass();
            if (!utCls)
              return false;
            if (utCls->is(StdlibTypes::Optional)) {
              if (src->is(StdlibTypes::NoneType))
                return true;
              auto *inner = extractClassGeneric(utCls);
              if (canUnify(src, inner))
                return true;
              if (auto *innerCls = inner->getClass();
                  innerCls && getClass(src)->hasRTTI() &&
                  getClass(innerCls)->hasRTTI() && isSubtypeMRO(src, innerCls))
                return true;
            }
            return getClass(src)->hasRTTI() && getClass(utCls)->hasRTTI() &&
                   isSubtypeMRO(src, utCls);
          };
          auto matchesUnion = [&](ClassType *src) -> bool {
            for (auto *ut : dstUnion->getRealizationTypes())
              if (memberMatches(src, ut))
                return true;
            return false;
          };
          if (auto *srcUnion = exprClass->getUnion()) {
            if (!srcUnion->canRealize())
              return {false, nullptr, nullptr};
            auto srcMembers = srcUnion->getRealizationTypes();
            compatible =
                !srcMembers.empty() && std::ranges::all_of(srcMembers, [&](Type *m) {
                  return matchesUnion(m->getClass());
                });
          } else {
            compatible = matchesUnion(exprClass);
          }
        }
        if (compatible) {
          type = t->shared_from_this();
          fn = [this, type](Expr *expr) -> Expr * {
            return N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_new"), expr,
                               N<IdExpr>(type->realizedName()));
          };
        }
      }
    } else {
      return {false, nullptr, nullptr};
    }
  }

  else if (exprClass && exprClass->is(StdlibTypes::Type) && expectedClass &&
           (expectedClass->is(StdlibTypes::TypeWrap))) {
    type = instantiateType(getStdLibType(StdlibTypes::TypeWrap),
                           std::vector<types::Type *>{exprClass});
    fn = [this](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(StdlibTypes::TypeWrap), expr);
    };
  }

  else if (exprClass && expectedClass) {
    auto src = exprClass, dest = expectedClass;
    bool optional = src->is(StdlibTypes::Optional) && dest->is(StdlibTypes::Optional);
    if (optional) {
      src = extractClassGeneric(src)->getClass();
      dest = extractClassGeneric(dest)->getClass();
    }
    if (src && dest && !src->is(dest->name)) {
      // Cast derived classes to base classes
      const auto &mros = ctx->cache->getClass(src)->mro;
      for (size_t i = 1; i < mros.size(); i++) {
        auto base = instantiateType(mros[i].get(), src);
        if (base->unify(dest, nullptr) >= 0) {
          unify(base.get(), dest);
          type = expectedClass->shared_from_this();
          fn = [this, base, optional](Expr *expr) -> Expr * {
            ClassType *typ = expr->getClassType();
            Expr *typExpr = N<IdExpr>(base->getClass()->name);
            typExpr->setType(instantiateTypeVar(base->getClass()));
            if (optional)
              typExpr = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Optional),
                                           std::vector<Expr *>{typExpr});
            return N<CallExpr>(
                N<IdExpr>(getMangledFunc("std.internal.types.rtti", "force_cast")),
                expr, typExpr);
          };
          break;
        }
      }
    }
  }

  if (!fn && exprClass && expectedClass && exprClass->is(StdlibTypes::Optional) &&
      expectedClass->is(StdlibTypes::Optional) &&
      exprClass->unify(expectedClass, nullptr) < 0) {
    std::tie(type, fn) = canWrapOptionalCovariance(exprClass, expectedClass, callee);
  }

  if (!fn && exprClass && expectedClass && exprClass->is(StdlibTypes::Tuple) &&
      expectedClass->is(StdlibTypes::Tuple) && !exprClass->generics.empty() &&
      exprClass->generics.size() == expectedClass->generics.size() &&
      exprClass->unify(expectedClass, nullptr) < 0) {
    std::tie(type, fn) = canWrapTupleCovariance(exprClass, expectedClass, callee);
  }

  return {true, type, fn};
}

std::tuple<bool, TypePtr, std::function<Expr *(Expr *)>>
TypecheckVisitor::canWrapCallable(ClassType *exprClass, ClassType *expectedClass,
                                  Type *expectedType) {
  auto expectedArgs = extractClassGeneric(expectedClass)->getClass();
  std::vector<CallArg> callArgs;
  for (const auto &argument : expectedArgs->generics) {
    auto value = N<NoneExpr>();
    value->setType(argument.type);
    callArgs.emplace_back(value);
  }
  if (matchCallable(exprClass, callArgs, extractClassGeneric(expectedClass, 1)) < 0)
    return {false, nullptr, nullptr};

  auto type = expectedType->shared_from_this();
  auto fn = [this, type, callArgs](Expr *expr) -> Expr * {
    auto exprClass = expr->getType()->getClass();
    auto expectedClass = type->getClass();
    auto expectedArgs = extractClassGeneric(expectedClass)->getClass();
    if (auto *ft = exprClass->getFunc()) {
      bool hasCaptures = std::ranges::any_of(
          *ft->ast, [](const Param &p) { return startswith(p.name, "$"); });
      if (hasCaptures) {
        auto fnName = ft->ast->getName();
        Expr *p =
            N<CallExpr>(N<IdExpr>(fnName), N<EllipsisExpr>(EllipsisExpr::PARTIAL));
        if (auto *se = cast<StmtExpr>(expr))
          p = N<StmtExpr>(se->items, p);
        expr = transform(p);
        exprClass = expr->getType()->getClass();
      }
    }
    Type::Unification changes;
    if (matchCallable(exprClass, callArgs, extractClassGeneric(expectedClass, 1),
                      &changes) < 0) {
      changes.undo();
      E(Error::TYPE_UNIFY, expr, exprClass->prettyString(),
        expectedClass->prettyString());
    }

    std::string fname;
    Expr *retFn = nullptr, *dataArg = nullptr, *dataType = nullptr;
    auto cobj =
        N<IndexExpr>(N<IdExpr>(StdlibTypes::Ptr), N<IdExpr>(StdlibTypes::UInt8));
    if (exprClass->getPartial()) {
      auto rf = realize(exprClass);
      seqassert(rf, "not realizable");
      fname = rf->realizedName();
      retFn = N<IndexExpr>(N<CallExpr>(N<IndexExpr>(N<IdExpr>(StdlibTypes::Ptr),
                                                    N<IdExpr>(rf->realizedName())),
                                       N<IdExpr>("data")),
                           N<IntExpr>(0));
      dataType = clone(cobj);
    } else if (exprClass->getFunc()) {
      fname = exprClass->getFunc()->getFuncName();
      retFn = N<IdExpr>(fname);
      dataArg = N<CallExpr>(clone(cobj));
      dataType = clone(cobj);
    } else {
      seqassert(exprClass->is(StdlibTypes::Function), "bad type: {}",
                exprClass->debugString(2));
      auto rf = realize(exprClass);
      seqassert(rf, "not realizable");
      fname = rf->realizedName();
      retFn = N<CallExpr>(N<IdExpr>(rf->realizedName()), N<IdExpr>("data"));
      dataType = clone(cobj);
    }
    // One stored template can adapt to several input/return signatures.
    fname = fmt::format(".proxy.{}.{}", fname, expectedClass->realizedName());

    if (!ctx->find(fname)) {
      // Create wrapper if needed
      auto f = N<FunctionStmt>(
          fname, nullptr,
          std::vector<Param>{
              Param{"data", dataType},
              Param{"args", N<IdExpr>(expectedArgs->realizedName())}}, // Tuple[...]
          N<SuiteStmt>(
              N<ReturnStmt>(N<CallExpr>(retFn, N<StarExpr>(N<IdExpr>("args"))))));
      f = cast<FunctionStmt>(transform(f));
    }
    auto e = N<CallExpr>(N<IdExpr>(StdlibTypes::Callable), N<IdExpr>(fname),
                         dataArg ? dataArg : expr);
    return e;
  };
  return {true, std::move(type), std::move(fn)};
}

bool TypecheckVisitor::isSafeCovariantWidening(ClassType *src, ClassType *dst) const {
  if (!src || !dst)
    return false;
  // T -> Any or Optional[T}]
  if (dst->is(StdlibTypes::Optional) || dst->is(StdlibTypes::Any))
    return true;
  // T -> Union[..., T, ...]
  if (dst->getUnion()) {
    if (!dst->canRealize())
      return false;
    auto acceptsOne = [&](ClassType *s) -> bool {
      for (auto *m : dst->getUnion()->getRealizationTypes()) {
        auto *mc = m->getClass();
        if (!mc)
          continue;
        if (s->unify(mc, nullptr) >= 0)
          return true;
        if (mc->is(StdlibTypes::Optional) &&
            (s->is(StdlibTypes::NoneType) ||
             s->unify(extractClassGeneric(mc), nullptr) >= 0))
          return true;
      }
      return false;
    };
    if (src->getUnion()) {
      if (!src->canRealize())
        return false;
      for (auto *sm : src->getUnion()->getRealizationTypes()) {
        if (!sm->getClass() || !acceptsOne(sm->getClass()))
          return false;
      }
      return true;
    }
    return acceptsOne(src);
  }
  // Depth checking will do further checks
  if (src->is(StdlibTypes::Tuple) && dst->is(StdlibTypes::Tuple))
    return true;
  // Depth checking will do further checks
  if (getClass(src)->hasRTTI() && getClass(dst)->hasRTTI())
    return true;
  return false;
}

std::pair<TypePtr, std::function<Expr *(Expr *)>>
TypecheckVisitor::canWrapOptionalCovariance(ClassType *exprClass,
                                            ClassType *expectedClass,
                                            FuncType *callee) {
  // Optional[Derived] -> Optional[Base]
  auto *srcInner = extractClassGeneric(exprClass)->getClass();
  auto *dstInner = extractClassGeneric(expectedClass)->getClass();
  if (!srcInner || !dstInner || srcInner->unify(dstInner, nullptr) >= 0 ||
      !isSafeCovariantWidening(srcInner, dstInner))
    return {nullptr, nullptr};
  auto [cw, nt, innerFn] =
      canWrapExpr(srcInner, dstInner, callee, /*allowUnwrap*/ false, false);
  if (!cw || !nt || !innerFn || nt->unify(dstInner, nullptr) < 0)
    return {nullptr, nullptr};
  auto type = expectedClass->shared_from_this();
  auto dstPayload = dstInner->shared_from_this();
  auto fn = [this, type, dstPayload, innerFn](Expr *expr) -> Expr * {
    Stmt *bind = nullptr;
    Expr *base = expr;
    if (hasSideEffect(expr)) {
      auto tmp = getTemporaryVar("opt");
      bind = N<AssignStmt>(N<IdExpr>(tmp), expr);
      base = N<IdExpr>(tmp);
    }
    Expr *hasCall = N<CallExpr>(
        N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__has__")), clone(base));
    Expr *valCall = N<CallExpr>(
        N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__val__")), clone(base));
    Expr *present = N<CallExpr>(N<IdExpr>(StdlibTypes::Optional), innerFn(valCall));
    auto constructor = N<IdExpr>(StdlibTypes::Optional);
    constructor->setType(instantiateTypeVar(type.get()));
    auto member = N<IdExpr>("T");
    member->setType(instantiateTypeVar(dstPayload.get()));
    member->setDone();
    Expr *absent =
        N<CallExpr>(N<DotExpr>(constructor, "_from_none"), N<NoneExpr>(), member);
    Expr *res = N<IfExpr>(hasCall, present, absent);
    return bind ? static_cast<Expr *>(N<StmtExpr>(bind, res)) : res;
  };
  return {std::move(type), std::move(fn)};
}

std::pair<TypePtr, std::function<Expr *(Expr *)>>
TypecheckVisitor::canWrapTupleCovariance(ClassType *exprClass, ClassType *expectedClass,
                                         FuncType *callee) {
  // Tuple depth subtyping
  size_t n = exprClass->generics.size();
  std::vector<std::function<Expr *(Expr *)>> elemFns(n, nullptr);
  std::vector<TypePtr> elemExpected(n, nullptr);
  bool anyWrapped = false;
  for (size_t i = 0; i < n; i++) {
    auto *srcElem = extractClassGeneric(exprClass, i)->getClass();
    auto *dstElem = extractClassGeneric(expectedClass, i)->getClass();
    if (!srcElem || !dstElem)
      return {nullptr, nullptr};
    elemExpected[i] = dstElem->shared_from_this();
    if (srcElem->unify(dstElem, nullptr) >= 0)
      continue;
    if (!isSafeCovariantWidening(srcElem, dstElem))
      return {nullptr, nullptr};
    auto [cw, nt, efn] =
        canWrapExpr(srcElem, dstElem, callee, /*allowUnwrap*/ false, false);
    if (!cw || !nt || !efn || nt->unify(dstElem, nullptr) < 0)
      return {nullptr, nullptr};
    elemFns[i] = std::move(efn);
    anyWrapped = true;
  }
  if (!anyWrapped)
    return {nullptr, nullptr};
  auto type = expectedClass->shared_from_this();
  auto fn = [this, elemFns, elemExpected, n](Expr *expr) -> Expr * {
    auto wrapElem = [&](Expr *el, size_t i) -> Expr * {
      if (!elemFns[i])
        return el;
      // Avoid wrapping unwrapped stuff and vice-versa
      if (auto *orig = peelNarrowingRead(el)) {
        if (orig->getType()->unify(elemExpected[i].get(), nullptr) >= 0)
          return orig;
      }
      return elemFns[i](el);
    };
    // If already tuple constructor, just extract arguments and reuse them
    if (auto *ce = cast<CallExpr>(expr); ce && ce->size() == n &&
                                         ce->getExpr()->getType() &&
                                         ce->getExpr()->getType()->getFunc()) {
      const auto &fname = ce->getExpr()->getType()->getFunc()->getFuncName();
      if (startswith(fname, StdlibTypes::Tuple + ".") &&
          getUnmangledName(fname) == "__new__") {
        std::vector<Expr *> items;
        items.reserve(n);
        for (size_t i = 0; i < n; i++)
          items.push_back(wrapElem((*ce)[i].getExpr(), i));
        return N<TupleExpr>(std::move(items));
      }
    }
    Stmt *bind = nullptr;
    Expr *base = expr;
    if (hasSideEffect(expr)) {
      auto tmp = getTemporaryVar("tup");
      bind = N<AssignStmt>(N<IdExpr>(tmp), expr);
      base = N<IdExpr>(tmp);
    }
    std::vector<Expr *> items;
    items.reserve(n);
    for (size_t i = 0; i < n; i++) {
      Expr *idx = N<IndexExpr>(clone(base), N<IntExpr>(static_cast<int64_t>(i)));
      items.push_back(wrapElem(idx, i));
    }
    Expr *res = N<TupleExpr>(std::move(items));
    return bind ? static_cast<Expr *>(N<StmtExpr>(bind, res)) : res;
  };
  return {std::move(type), std::move(fn)};
}

} // namespace codon::ast

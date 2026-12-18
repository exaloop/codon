// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/typecheck/typecheck.h"
using namespace codon::error;

namespace codon::ast {

using namespace types;

/// Call `ready` and `notReady` depending whether the provided static expression can be
/// evaluated or not.
template <typename TT, typename TF>
auto evaluateStaticCondition(Expr *cond, TT ready, TF notReady) {
  seqassertn(cond->getType()->getStaticKind(), "not a static condition");
  if (cond->getType()->canRealize()) {
    bool isTrue = false;
    if (auto as = cond->getType()->getStrStatic())
      isTrue = !as->value.empty();
    else if (auto ai = cond->getType()->getIntStatic())
      isTrue = ai->value;
    else if (auto ab = cond->getType()->getBoolStatic())
      isTrue = ab->value;
    return ready(isTrue);
  } else {
    return notReady();
  }
}

/// Only allowed in @c MatchStmt
void TypecheckVisitor::visit(RangeExpr *expr) {
  E(Error::UNEXPECTED_TYPE, expr, "range");
}

/// Typecheck if expressions. Evaluate static if blocks if possible.
/// Also wrap conditional expressions to match each other. See @c wrapExpr for more
/// details.
void TypecheckVisitor::visit(IfExpr *expr) {
  expr->getCond()->setExpectedType(getStdLibType(StdlibTypes::Bool));
  expr->cond = transform(expr->getCond());

  // Static if evaluation
  if (expr->getCond()->getType()->getStaticKind()) {
    resultExpr = evaluateStaticCondition(
        expr->getCond(),
        [&](bool isTrue) {
          LOG_TYPECHECK("[static::cond] {}: {}", getSrcInfo(), isTrue);
          Expr *s = isTrue ? expr->getIf() : expr->getElse();
          if (hasSideEffect(expr->getCond()))
            s = N<StmtExpr>(N<ExprStmt>(expr->getCond()), s);
          s = transform(s);
          return s;
        },
        [&]() -> Expr * { return nullptr; });
    if (resultExpr)
      unify(expr->getType(), resultExpr->getType());
    else if (expr->getType()->getUnbound())
      expr->getType()->getUnbound()->staticKind = LiteralKind::Int; // determine later!
    return;
  }

  auto cf = extractConditionFacts(expr->getCond());
  auto savedNarrowings = ctx->state.narrowings;
  auto *savedEffect = ctx->state.activeStmtEffect;
  ctx->state.activeStmtEffect = nullptr;

  applyNarrowingFacts(cf.onTrue);
  expr->ifexpr = transform(expr->getIf());
  auto afterIf = std::move(ctx->state.narrowings);

  ctx->state.narrowings = savedNarrowings;
  applyNarrowingFacts(cf.onFalse);
  expr->elsexpr = transform(expr->getElse());
  auto afterElse = std::move(ctx->state.narrowings);

  ctx->state.activeStmtEffect = savedEffect;
  ctx->state.narrowings = std::move(savedNarrowings);
  for (auto it = ctx->state.narrowings.begin(); it != ctx->state.narrowings.end();) {
    auto aif = afterIf.find(it->first);
    auto ael = afterElse.find(it->first);
    if (aif == afterIf.end() || ael == afterElse.end()) {
      auto killedPath = it->first;
      it = ctx->state.narrowings.erase(it);
      if (ctx->state.activeStmtEffect)
        ctx->state.activeStmtEffect->killed.push_back(killedPath);
    } else {
      if (aif->second.stale || ael->second.stale) {
        it->second.stale = true;
        if (ctx->state.activeStmtEffect)
          ctx->state.activeStmtEffect->callsOccurred = true;
      }
      ++it;
    }
  }

  wrapExpr(&expr->cond, getStdLibType(StdlibTypes::Bool));
  // Add wrappers and unify both sides
  if (expr->getIf()->getType()->getStatic())
    expr->getIf()->setType(
        expr->getIf()->getType()->getStatic()->getNonStaticType()->shared_from_this());
  if (expr->getElse()->getType()->getStatic())
    expr->getElse()->setType(expr->getElse()
                                 ->getType()
                                 ->getStatic()
                                 ->getNonStaticType()
                                 ->shared_from_this());
  // Select the same nullable target as explicit returns, then coerce each branch once.
  auto nullable =
      joinNullableTypes(expr->getIf()->getType(), expr->getElse()->getType());
  wrapExpr(&expr->elsexpr, nullable ? nullable.get() : expr->getIf()->getType(),
           nullptr,
           /*allowUnwrap*/ false);
  wrapExpr(&expr->ifexpr, nullable ? nullable.get() : expr->getElse()->getType(),
           nullptr,
           /*allowUnwrap*/ false);

  // Types not compatible! Check if an union can be made
  if (expr->getIf()->getType()->unify(expr->getElse()->getType(), nullptr) < 0 &&
      expr->getExpectedType() && expr->getExpectedType()->is(StdlibTypes::Union)) {
    if (!expr->getIf()->getType()->canRealize() ||
        !expr->getElse()->getType()->canRealize())
      return;
    auto T = N<InstantiateExpr>(
        N<IdExpr>(StdlibTypes::Union),
        std::vector<Expr *>{N<IdExpr>(expr->getIf()->getType()->realizedName()),
                            N<IdExpr>(expr->getElse()->getType()->realizedName())});
    expr->ifexpr = transform(N<CallExpr>(T, expr->getIf()));
    expr->elsexpr = transform(N<CallExpr>(clone(T), expr->getElse()));
  }

  unify(expr->getType(), expr->getIf()->getType());
  unify(expr->getType(), expr->getElse()->getType());
  if (expr->getCond()->isDone() && expr->getIf()->isDone() && expr->getElse()->isDone())
    expr->setDone();
}

/// Typecheck if statements. Evaluate static if blocks if possible.
/// See @c wrapExpr for more details.
void TypecheckVisitor::visit(IfStmt *stmt) {
  stmt->getCond()->setExpectedType(getStdLibType(StdlibTypes::Bool));
  stmt->cond = transform(stmt->getCond());

  // Static if evaluation
  if (stmt->getCond()->getType()->getStaticKind()) {
    resultStmt = evaluateStaticCondition(
        stmt->getCond(),
        [&](bool isTrue) {
          LOG_TYPECHECK("[static::cond] {}: {}", getSrcInfo(), isTrue);
          Stmt *s = isTrue ? stmt->getIf() : stmt->getElse();
          if (hasSideEffect(stmt->getCond()))
            s = N<SuiteStmt>(N<ExprStmt>(stmt->getCond()), s);
          s = transform(s);
          return s ? s : transform(N<SuiteStmt>());
        },
        [&]() -> Stmt * { return nullptr; });
    return;
  }

  auto cf = extractConditionFacts(stmt->getCond());
  wrapExpr(&stmt->cond, getStdLibType(StdlibTypes::Bool));
  auto savedNarrowings = ctx->state.narrowings;
  auto *outerEffect = ctx->state.activeStmtEffect;
  ctx->state.activeStmtEffect = nullptr;

  ctx->state.blockLevel++;
  applyNarrowingFacts(cf.onTrue);
  if (isId(stmt->getCond(), "std.typing.TYPE_CHECKING")) {
    {
      SetInScope typeOnly(&ctx->state.typeOnlyImports, true);
      SetInScope returnEarly(&ctx->state.returnEarly, false);
      stmt->ifSuite = SuiteStmt::wrap(transform(stmt->getIf()));
    }
  } else {
    stmt->ifSuite = SuiteStmt::wrap(transform(stmt->getIf()));
  }
  auto afterIf = std::move(ctx->state.narrowings);

  ctx->state.narrowings = savedNarrowings;
  applyNarrowingFacts(cf.onFalse);
  stmt->elseSuite = SuiteStmt::wrap(transform(stmt->getElse()));
  auto afterElse = std::move(ctx->state.narrowings);
  ctx->state.blockLevel--;
  ctx->state.activeStmtEffect = outerEffect;

  const bool ifExits = stmtAlwaysExits(stmt->getIf());
  const bool elseExits = stmtAlwaysExits(stmt->getElse());
  TypeContext::StmtNarrowingEffect ifEffect;

  auto recordBranchDiff = [&](const TypeContext::NarrowingMap &after) {
    for (const auto &[path, oldFact] : savedNarrowings) {
      auto it = after.find(path);
      if (it == after.end()) {
        ifEffect.killed.push_back(path);
      } else if (it->second.stale && !oldFact.stale) {
        ifEffect.callsOccurred = true;
      }
    }
    for (const auto &[path, newFact] : after) {
      auto it = savedNarrowings.find(path);
      if (it == savedNarrowings.end() ||
          (it->second.targetType && newFact.targetType &&
           it->second.targetType->canRealize() && newFact.targetType->canRealize() &&
           it->second.targetType->realizedName() !=
               newFact.targetType->realizedName())) {
        ifEffect.added[path] = newFact;
      }
    }
  };

  if (ifExits && !elseExits) {
    ctx->state.narrowings = std::move(afterElse);
    recordBranchDiff(ctx->state.narrowings);
  } else if (elseExits && !ifExits) {
    ctx->state.narrowings = std::move(afterIf);
    recordBranchDiff(ctx->state.narrowings);
  } else {
    // TODO: again see can we refactor all these union/intersect/merge
    // operations across files
    ctx->state.narrowings = std::move(savedNarrowings);
    for (auto it = ctx->state.narrowings.begin(); it != ctx->state.narrowings.end();) {
      auto aif = afterIf.find(it->first);
      auto ael = afterElse.find(it->first);
      if (aif == afterIf.end() || ael == afterElse.end()) {
        ifEffect.killed.push_back(it->first);
        it = ctx->state.narrowings.erase(it);
      } else {
        if (aif->second.stale || ael->second.stale) {
          it->second.stale = true;
          ifEffect.callsOccurred = true;
        }
        ++it;
      }
    }
  }
  if (!ifEffect.empty()) {
    if (outerEffect) {
      for (const auto &p : ifEffect.killed)
        outerEffect->killed.push_back(p);
      if (ifEffect.callsOccurred)
        outerEffect->callsOccurred = true;
      for (const auto &[p, f] : ifEffect.added)
        outerEffect->added[p] = f;
    } else {
      ctx->state.stmtEffects[stmt] = ifEffect;
    }
  }

  if (stmt->cond->isDone() && (!stmt->getIf() || stmt->getIf()->isDone()) &&
      (!stmt->getElse() || stmt->getElse()->isDone()))
    stmt->setDone();
}

/// Simplify match statement by transforming it into a series of conditional statements.
/// @example
///   ```match e:
///        case pattern1: ...
///        case pattern2 if guard: ...
///        ...``` ->
///   ```_match = e
///      while True:  # used to simulate goto statement with break
///        [pattern1 transformation]: (...; break)
///        [pattern2 transformation]: if guard: (...; break)
///        ...
///        break  # exit the loop no matter what```
/// The first pattern that matches the given expression will be used; other patterns
/// will not be used (i.e., there is no fall-through). See @c transformPattern for
/// pattern transformations
void TypecheckVisitor::visit(MatchStmt *stmt) {
  auto var = getTemporaryVar("match");
  auto result = N<SuiteStmt>();
  result->addStmt(transform(N<AssignStmt>(N<IdExpr>(var), clone(stmt->getExpr()))));
  for (auto &c : *stmt) {
    Stmt *suite = N<SuiteStmt>(c.getSuite(), N<BreakStmt>());
    if (c.getGuard())
      suite = N<IfStmt>(c.getGuard(), suite);
    result->addStmt(transformPattern(N<IdExpr>(var), c.getPattern(), suite));
  }
  // Make sure to break even if there is no case _ to prevent infinite loop
  result->addStmt(N<BreakStmt>());
  resultStmt = transform(N<WhileStmt>(N<BoolExpr>(true), result));
}

/// Transform a match pattern into a series of if statements.
/// @example
///   `case True`          -> `if isinstance(var, bool): if var == True`
///   `case 1`             -> `if isinstance(var, "int"): if var == 1`
///   `case 1...3`         -> ```if isinstance(var, "int"):
///                                if var >= 1: if var <= 3```
///   `case (1, pat)`      -> ```if isinstance(var, "Tuple"): if static.len(var) == 2:
///                                 if match(var[0], 1): if match(var[1], pat)```
///   `case [1, *_, pat]` -> ```if isinstance(var, "List"): if len(var) >= 2:
///                                 if match(var[0], 1): if match(var[-1], pat)```
///   `case 1 or pat`      -> `if match(var, 1): if match(var, pat)`
///                           (note: pattern suite is cloned for each `or`)
///   `case (x := pat)`    -> `(x := var; if match(var, pat))`
///   `case x`             -> `(x := var)`
///                           (only when `x` is not '_')
///   `case expr`          -> `if hasattr(typeof(var), "__match__"): if
///   var.__match__(value)`
///                           (any expression that does not fit above patterns)
Stmt *TypecheckVisitor::transformPattern(Expr *var, Expr *pattern, Stmt *suite) {
  // Use stable identifiers for nested isinstance narrowing and evaluate each
  // field/index only once.
  if (!cast<IdExpr>(var)) {
    auto temporary = getTemporaryVar("match");
    return N<SuiteStmt>(N<AssignStmt>(N<IdExpr>(temporary), var),
                        transformPattern(N<IdExpr>(temporary), pattern, suite));
  }

  // Convenience function to generate `isinstance(e, typ)` calls
  auto isinstance = [&](Expr *e, const std::string &typ) -> Expr * {
    return N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance), clone(e), N<IdExpr>(typ));
  };
  // Keep ellipsis gaps and also accept the *_ spelling
  auto findWildcard = [&](const std::vector<Expr *> &items) {
    size_t i = items.size();
    for (size_t it = 0; it < items.size(); ++it) {
      auto star = cast<StarExpr>(items[it]);
      if (star && !isId(star->getExpr(), "_"))
        E(Error::CUSTOM, star, "only *_ is supported in sequence patterns");
      if (cast<EllipsisExpr>(items[it]) || star) {
        if (i != items.size())
          E(Error::MATCH_MULTI_ELLIPSIS, items[it]);
        i = it;
      }
    }
    return i;
  };

  // See the above examples for transformation details
  if (cast<NoneExpr>(pattern)) {
    return N<IfStmt>(N<BinaryExpr>(var, "is", pattern), suite);
  } else if (cast<IntExpr>(pattern) || cast<BoolExpr>(pattern)) {
    // Bool and int patterns
    return N<IfStmt>(
        isinstance(var, cast<BoolExpr>(pattern) ? StdlibTypes::Bool : StdlibTypes::Int),
        N<IfStmt>(N<BinaryExpr>(var, "==", pattern), suite));
  } else if (auto er = cast<RangeExpr>(pattern)) {
    // Range pattern
    return N<IfStmt>(
        isinstance(var, StdlibTypes::Int),
        N<IfStmt>(N<BinaryExpr>(var, ">=", er->start),
                  N<IfStmt>(N<BinaryExpr>(clone(var), "<=", er->stop), suite)));
  } else if (cast<TupleExpr>(pattern) || cast<ListExpr>(pattern)) {
    bool tuple = cast<TupleExpr>(pattern);
    const auto &items =
        tuple ? cast<TupleExpr>(pattern)->items : cast<ListExpr>(pattern)->items;
    auto wildcard = findWildcard(items), size = items.size();
    for (auto it = size; it-- > wildcard + 1;)
      suite = transformPattern(
          N<IndexExpr>(clone(var), N<IntExpr>(static_cast<int64_t>(it) -
                                              static_cast<int64_t>(size))),
          items[it], suite);
    for (auto it = wildcard; it-- > 0;)
      suite =
          transformPattern(N<IndexExpr>(clone(var), N<IntExpr>(it)), items[it], suite);
    Expr *length =
        tuple ? N<CallExpr>(N<IdExpr>(getMangledFunc("std.internal.static", "len")),
                            clone(var))
              : N<CallExpr>(N<IdExpr>("len"), clone(var));
    bool gap = wildcard != size;
    return N<IfStmt>(
        isinstance(var, tuple ? StdlibTypes::Tuple : StdlibTypes::List),
        N<IfStmt>(N<BinaryExpr>(length, gap ? ">=" : "==", N<IntExpr>(size - gap)),
                  suite));
  } else if (auto eb = cast<BinaryExpr>(pattern)) {
    // Or pattern
    if (eb->op == "|" || eb->op == "||") {
      return N<SuiteStmt>(transformPattern(clone(var), eb->lexpr, clone(suite)),
                          transformPattern(var, eb->rexpr, suite));
    }
  } else if (auto ei = cast<IdExpr>(pattern)) {
    // Wildcard pattern
    if (ei->value != "_") {
      return N<SuiteStmt>(N<AssignStmt>(pattern, var), suite);
    } else {
      return suite;
    }
  } else if (auto ea = cast<AssignExpr>(pattern)) {
    // Bound pattern
    seqassert(cast<IdExpr>(ea->getVar()),
              "only simple assignment expressions are supported");
    // Bind aliases after the subpattern succeeds, within its narrowed scope.
    return transformPattern(
        var, ea->getExpr(),
        N<SuiteStmt>(N<AssignStmt>(ea->getVar(), clone(var)), suite));
  } else if (auto call = cast<CallExpr>(pattern)) {
    auto head = transform(clone(call->getExpr()));
    // Never evaluate a function-call pattern.
    if (!isTypeExpr(head))
      E(Error::CUSTOM, call, "called match pattern must be a class");
    // Keyword/empty class patterns inspect the existing object. Preserve the
    // existing value-pattern behavior for positional constructor expressions.
    bool keyword = false;
    for (auto &arg : *call)
      keyword |= !arg.getName().empty();
    if (call->empty() || keyword) {
      for (auto it = call->size(); it-- > 0;) {
        const auto &arg = (*call)[it];
        if (arg.getName().empty())
          E(Error::CUSTOM, arg.getExpr(), "expected a keyword class pattern");
        auto attribute = getTemporaryVar("match_attr");
        suite = N<IfStmt>(
            N<CallExpr>(N<IdExpr>(StdlibTypes::HasAttr), clone(var),
                        N<StringExpr>(arg.getName())),
            N<TryStmt>(N<AssignStmt>(N<IdExpr>(attribute),
                                     N<DotExpr>(clone(var), arg.getName())),
                       std::vector<ExceptStmt *>{N<ExceptStmt>(
                           "",
                           N<IdExpr>(getMangledClass("std.internal.types.error",
                                                     "AttributeError")),
                           N<SuiteStmt>())},
                       transformPattern(N<IdExpr>(attribute), arg.getExpr(), suite)));
      }
      return N<IfStmt>(N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance), var, head),
                       suite);
    }
  }

  pattern = transform(pattern); // transform to check for pattern errors
  if (cast<EllipsisExpr>(pattern))
    pattern = N<CallExpr>(N<IdExpr>(StdlibTypes::Ellipsis));
  // Fallback (`__match__`) pattern
  auto p = N<IfStmt>(
      N<CallExpr>(N<IdExpr>(StdlibTypes::HasAttr), clone(var),
                  N<StringExpr>("__match__"), clone(pattern)),
      N<IfStmt>(N<CallExpr>(N<DotExpr>(clone(var), "__match__"), clone(pattern)),
                clone(suite)),
      N<IfStmt>(N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance),
                            N<CallExpr>(N<IdExpr>(StdlibTypes::Type), clone(var)),
                            N<CallExpr>(N<IdExpr>(StdlibTypes::Type), clone(pattern))),
                N<IfStmt>(N<BinaryExpr>(var, "==", pattern), suite)));
  return p;
}

} // namespace codon::ast

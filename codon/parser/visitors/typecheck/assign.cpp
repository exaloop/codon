// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <string>
#include <tuple>

#include "codon/cir/attribute.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;
using namespace codon::matcher;

namespace codon::ast {

using namespace types;

/// Transform walrus (assignment) expression.
/// @example
///   `(expr := var)` -> `var = expr; var`
void TypecheckVisitor::visit(AssignExpr *expr) {
  auto a = N<AssignStmt>(clone(expr->getVar()), expr->getExpr());
  a->cloneAttributesFrom(expr);
  resultExpr = transform(N<StmtExpr>(a, expr->getVar()));
}

/// Transform assignments. Handle dominated assignments, forward declarations, static
/// assignments and type/function aliases.
/// See @c transformAssignment and @c unpackAssignments for more details.
/// See @c wrapExpr for more examples.
void TypecheckVisitor::visit(AssignStmt *stmt) {
  if (cast<TupleExpr>(stmt->getLhs()) || cast<ListExpr>(stmt->getLhs())) {
    resultStmt = transform(unpackAssignment(stmt->getLhs(), stmt->getRhs()));
    return;
  }

  bool mustUpdate = stmt->isUpdate() || stmt->isAtomicUpdate();
  mustUpdate |= stmt->getLhs()->hasAttribute(Attr::ExprDominated);
  mustUpdate |= stmt->getLhs()->hasAttribute(Attr::ExprDominatedUsed);
  if (cast<BinaryExpr>(stmt->getRhs()) &&
      cast<BinaryExpr>(stmt->getRhs())->isInPlace()) {
    // Update case: a += b
    seqassert(!stmt->getTypeExpr(), "invalid AssignStmt {}", stmt->toString(0));
    mustUpdate = true;
  }

  resultStmt = transformAssignment(stmt, mustUpdate);
  if (stmt->getLhs()->hasAttribute(Attr::ExprDominatedUsed)) {
    // If this is dominated, set __used__ if needed
    stmt->getLhs()->eraseAttribute(Attr::ExprDominatedUsed);
    auto e = cast<IdExpr>(stmt->getLhs());
    seqassert(e, "dominated bad assignment");
    // A type declaration alone must not mark a binding initialized!
    if (stmt->getRhs())
      resultStmt = transform(N<SuiteStmt>(
          resultStmt,
          N<AssignStmt>(N<IdExpr>(fmt::format("{}{}", getUnmangledName(e->getValue()),
                                              VAR_USED_SUFFIX)),
                        N<BoolExpr>(true), nullptr, AssignStmt::UpdateMode::Update)));
  }
}

/// Transform deletions.
/// @example
///   `del a`    -> `a = type(a)()` and remove `a` from the context
///   `del a[x]` -> `a.__delitem__(x)`
void TypecheckVisitor::visit(DelStmt *stmt) {
  if (auto idx = cast<IndexExpr>(stmt->getExpr())) {
    resultStmt = N<ExprStmt>(transform(
        N<CallExpr>(N<DotExpr>(idx->getExpr(), "__delitem__"), idx->getIndex())));
  } else if (auto ei = cast<IdExpr>(stmt->getExpr())) {
    stmt->getExpr()->setAttribute(Attr::ExprNoNarrow);
    auto *typeArg = clone(stmt->getExpr());
    typeArg->setAttribute(Attr::ExprNoNarrow);
    // Assign `a` to `type(a)()` to mark it for deletion
    resultStmt = transform(
        N<AssignStmt>(stmt->getExpr(),
                      N<CallExpr>(N<CallExpr>(N<IdExpr>(StdlibTypes::Type), typeArg)),
                      nullptr, AssignStmt::Update));

    // Allow deletion *only* if the binding is dominated
    auto val = ctx->find(ei->getValue());
    if (!val)
      E(Error::ID_NOT_FOUND, ei, ei->getValue());
    killNarrowingPath({val->canonicalName, {}});
    // TODO: check if variable can be deleted (e.g., can you delete a variable in
    // outside scope?!)
    ctx->remove(ei->getValue());
    ctx->remove(getUnmangledName(ei->getValue()));
  } else {
    E(Error::DEL_INVALID, stmt);
  }
}

/// Unpack an assignment expression `lhs = rhs` into a list of simple assignment
/// expressions (e.g., `a = b`, `a.x = b`, or `a[x] = b`).
/// Handle Python unpacking rules.
/// @example
///   `(a, b) = c`     -> `a = c[0]; b = c[1]`
///   `a, b = c`       -> `a = c[0]; b = c[1]`
///   `[a, *x, b] = c` -> `a = c[0]; x = c[1:-1]; b = c[-1]`.
/// Non-trivial right-hand expressions are first stored in a temporary variable.
/// @example
///   `a, b = c, d + foo()` -> `assign = (c, d + foo); a = assign[0]; b = assign[1]`.
/// Each assignment is unpacked recursively to allow cases like `a, (b, c) = d`.
/// Compiler-owned loop tuples can be read directly when their arity is known,
/// preserving the field-read pattern used by loop optimizations.
Stmt *TypecheckVisitor::unpackAssignment(Expr *lhs, Expr *rhs, bool isLoopTarget) {
  std::vector<Expr *> leftSide;
  if (auto et = cast<TupleExpr>(lhs)) {
    // Case: (a, b) = ...
    for (auto *i : *et)
      leftSide.push_back(i);
  } else if (auto el = cast<ListExpr>(lhs)) {
    // Case: [a, b] = ...
    for (auto *i : *el)
      leftSide.push_back(i);
  } else {
    return N<AssignStmt>(lhs, rhs);
  }

  // Prepare the right-side expression
  auto oldSrcInfo = getSrcInfo();
  setSrcInfo(rhs->getSrcInfo());
  auto *block = N<SuiteStmt>();
  // Consume each nested unpacking source once, including generators.
  bool hasStar = std::ranges::any_of(
      leftSide, [](Expr *item) { return cast<StarExpr>(item) != nullptr; });
  auto newRhs = N<IdExpr>(getTemporaryVar("assign"));
  auto tuple = cast<TupleExpr>(rhs);
  bool knownShape =
      tuple &&
      std::ranges::none_of(
          *tuple, [](Expr *item) { return cast<StarExpr>(item) != nullptr; }) &&
      (hasStar ? tuple->size() >= leftSide.size() - 1
               : tuple->size() == leftSide.size());
  auto sourceType = rhs->getType();
  bool directLoopTuple = false;
  if (isLoopTarget && sourceType && sourceType->is(StdlibTypes::Tuple)) {
    auto sourceSize = getClassFields(sourceType->getClass()).size();
    directLoopTuple =
        hasStar ? sourceSize >= leftSide.size() - 1 : sourceSize == leftSide.size();
  }
  if (!directLoopTuple) {
    Expr *source = ast::clone(rhs);
    if (!knownShape)
      source = N<CallExpr>(
          N<IdExpr>(getMangledMethod("std.internal.types.collections.list", "List",
                                     "_unpack")),
          source, N<IntExpr>(leftSide.size() - hasStar), N<BoolExpr>(hasStar));
    block->addStmt(N<AssignStmt>(newRhs, source));
    rhs = newRhs;
  }

  auto assignments = N<SuiteStmt>();
  Stmt *starredSnapshot = nullptr;
  auto addAssignment = [&](Expr *target, Expr *value, bool starred = false) {
    if (hasStar) {
      auto snapshot = N<IdExpr>(getTemporaryVar("unpack"));
      auto extract = N<AssignStmt>(snapshot, value);
      if (starred)
        starredSnapshot = extract;
      else
        block->addStmt(extract);
      assignments->addStmt(unpackAssignment(target, snapshot));
    } else {
      block->addStmt(unpackAssignment(target, value));
    }
  };

  // Process assignments until the fist StarExpr (if any)
  size_t st = 0;
  for (; st < leftSide.size(); st++) {
    if (cast<StarExpr>(leftSide[st]))
      break;
    // Transformation: `leftSide_st = rhs[st]` where `st` is static integer
    auto rightSide = N<IndexExpr>(ast::clone(rhs), N<IntExpr>(st));
    // Recursively process the assignment because of cases like `(a, (b, c)) = d)`
    addAssignment(leftSide[st], rightSide);
  }
  // Process StarExpr (if any) and the assignments that follow it
  if (st < leftSide.size() && cast<StarExpr>(leftSide[st])) {
    // StarExpr becomes SliceExpr (e.g., `b` in `(a, *b, c) = d` becomes
    // `list(d[1:-2])`)
    Expr *rightSide = N<CallExpr>(
        N<IdExpr>(getMangledMethod("std.internal.types.collections.list", "List",
                                   "_as_list")),
        N<IndexExpr>(
            ast::clone(rhs),
            N<SliceExpr>(N<IntExpr>(st),
                         // this slice is either [st:] or [st:-lhs_len + st + 1]
                         leftSide.size() == st + 1
                             ? nullptr
                             : N<IntExpr>(-leftSide.size() + st + 1),
                         nullptr)));
    addAssignment(cast<StarExpr>(leftSide[st])->getExpr(), rightSide, true);
    st += 1;
    // Process remaining assignments. They will use negative indices (-1, -2 etc.)
    // because we do not know how big is StarExpr
    for (; st < leftSide.size(); st++) {
      if (cast<StarExpr>(leftSide[st]))
        E(Error::ASSIGN_MULTI_STAR, leftSide[st]->getSrcInfo());
      rightSide = N<IndexExpr>(ast::clone(rhs),
                               N<IntExpr>(-static_cast<int>(leftSide.size() - st)));
      addAssignment(leftSide[st], rightSide);
    }
  }
  if (hasStar) {
    block->addStmt(starredSnapshot);
    block->addStmt(assignments);
  }
  setSrcInfo(oldSrcInfo);
  return block;
}

/// Transform simple assignments.
/// @example
///   `a[x] = b`    -> `a.__setitem__(x, b)`
///   `a.x = b`     -> @c AssignMemberStmt
///   `a: type` = b -> @c AssignStmt
///   `a = b`       -> @c AssignStmt or @c UpdateStmt (see below)
Stmt *TypecheckVisitor::transformAssignment(AssignStmt *stmt, bool mustExist) {
  if (auto idx = cast<IndexExpr>(stmt->getLhs())) {
    // Case: a[x] = b
    seqassert(!stmt->type, "unexpected type annotation");
    if (auto b = cast<BinaryExpr>(stmt->getRhs())) {
      // Case: a[x] += b (inplace operator)
      if (mustExist && b->isInPlace() && !cast<IdExpr>(b->getRhs())) {
        auto var = getTemporaryVar("assign");
        return transform(N<SuiteStmt>(
            N<AssignStmt>(N<IdExpr>(var), idx->getIndex()),
            N<ExprStmt>(N<CallExpr>(
                N<DotExpr>(idx->getExpr(), "__setitem__"), N<IdExpr>(var),
                N<BinaryExpr>(N<IndexExpr>(clone(idx->getExpr()), N<IdExpr>(var)),
                              b->getOp(), b->getRhs(), true)))));
      }
    }
    return transform(N<ExprStmt>(N<CallExpr>(N<DotExpr>(idx->getExpr(), "__setitem__"),
                                             idx->getIndex(), stmt->getRhs())));
  }

  if (auto dot = cast<DotExpr>(stmt->getLhs())) {
    // Case: a.x = b
    dot->expr = transform(dot->getExpr(), true);
    return transform(N<AssignMemberStmt>(
        dot->getExpr(), dot->member, transform(stmt->getRhs()), stmt->getTypeExpr()));
  }

  // Case: a (: t) = b
  auto e = cast<IdExpr>(stmt->getLhs());
  if (!e) {
    E(Error::ASSIGN_INVALID, stmt->getLhs());
    return nullptr;
  }
  // Never do undef checks on assignments!
  e->setAttribute(Attr::ExprNoUndefCheck);

  // Ensure that captured values are in a Capsule
  if (ctx->inFunction() && stmt->getRhs() && !mustExist) {
    if (auto b =
            ctx->getBase()->func->getAttribute<BindingsAttribute>(Attr::Bindings)) {
      const auto &bd = b->bindings[e->getValue()];
      if (bd.isNonlocal) {
        if (stmt->getTypeExpr())
          stmt->type =
              N<IndexExpr>(N<IdExpr>(StdlibTypes::Capsule), stmt->getTypeExpr());
        else
          stmt->type = N<IdExpr>(StdlibTypes::Capsule);
      }
    }
  }

  bool isThreadLocal = false;
  auto typeExpr = transformType(stmt->getTypeExpr());
  if (typeExpr && extractType(typeExpr)->is(StdlibTypes::ThreadLocal)) {
    isThreadLocal = true;
    if (auto ti = cast<IndexExpr>(stmt->getTypeExpr())) {
      typeExpr = transformType(ti->getIndex());
    } else {
      typeExpr = nullptr;
    }
  }

  // Make sure that existing values that cannot be shadowed are only updated
  // mustExist |= val && !ctx->isOuter(val);
  if (mustExist) {
    auto val = ctx->find(e->getValue(), getTime());
    if (!val)
      E(Error::ASSIGN_LOCAL_REFERENCE, e, e->getValue(), e->getSrcInfo());

    auto s = N<AssignStmt>(stmt->getLhs(), stmt->getRhs(), typeExpr);
    if (!ctx->getBase()->isType() && ctx->getBase()->func->hasAttribute(Attr::Atomic))
      s->setAtomicUpdate();
    else
      s->setUpdate();
    if (auto u = transformUpdate(s)) {
      return u;
    } else {
      return s; // delay
    }
  }

  // Construct collection literals with their declared union storage (union_*_layout).
  if (typeExpr && (cast<ListExpr>(stmt->getRhs()) || cast<SetExpr>(stmt->getRhs()) ||
                   cast<DictExpr>(stmt->getRhs())))
    stmt->getRhs()->setExpectedType(extractType(typeExpr));
  stmt->rhs = transform(stmt->getRhs(), true);
  stmt->type = typeExpr;

  // Generate new canonical variable name for this assignment and add it to the context
  std::string canonical;
  if (endswith(e->getValue(), VAR_USED_SUFFIX)) {
    auto f = ctx->forceFind(e->getValue().substr(
        0, e->getValue().size() - std::string(VAR_USED_SUFFIX).size()));
    canonical = f->canonicalName + VAR_USED_SUFFIX;
  } else {
    canonical = ctx->generateCanonicalName(e->getValue());
  }
  auto assign =
      N<AssignStmt>(N<IdExpr>(canonical), stmt->getRhs(), stmt->getTypeExpr());
  assign->getLhs()->cloneAttributesFrom(stmt->getLhs());
  assign->getLhs()->setType(stmt->getLhs()->getType()
                                ? stmt->getLhs()->getType()->shared_from_this()
                                : instantiateUnbound(assign->getLhs()->getSrcInfo()));
  if (isThreadLocal)
    assign->setThreadLocal();
  if (!stmt->getRhs() && !stmt->getTypeExpr() && ctx->find(StdlibTypes::NoneType)) {
    // All declarations that are not handled are to be marked with NoneType later on
    // (useful for dangling declarations that are not initialized afterwards due to
    //  static check)
    assign->getLhs()->getType()->getLink()->defaultType =
        getStdLibType(StdlibTypes::NoneType)->shared_from_this();
    ctx->getBase()->pendingDefaults[1].insert(
        assign->getLhs()->getType()->shared_from_this());
  }
  if (stmt->getTypeExpr()) {
    auto t = extractType(stmt->getTypeExpr());
    unify(assign->getLhs()->getType(),
          instantiateType(stmt->getTypeExpr()->getSrcInfo(), t));
  }
  auto val = std::make_shared<TypecheckItem>(
      canonical, ctx->getBaseName(), ctx->getModule(),
      assign->getLhs()->getType()->shared_from_this(), ctx->state.blockLevel);
  val->time = getTime();
  val->setSrcInfo(getSrcInfo());
  ctx->add(e->getValue(), val);
  ctx->addAlwaysVisible(val);

  if (assign->getRhs()) { // not a declaration!
    // Inferred chain temporaries preserve compile-time comparison operands.
    if (stmt->hasAttribute(Attr::MaybeLiteral)) {
      if (auto unbound = assign->getLhs()->getType()->getUnbound())
        unbound->staticKind = assign->getRhs()->getType()->getStaticKind();
      assign->setAttribute(Attr::MaybeLiteral);
    }
    // Check if we can wrap the expression (e.g., `a: float = 3` -> `a = float(3)`)
    if (wrapExpr(&assign->rhs, assign->getLhs()->getType())) {
      unify(assign->getLhs()->getType(), assign->getRhs()->getType());
    }

    // Generalize non-variable types. That way we can support cases like:
    // `a = foo(x, ...); a(1); a('s')`
    if (!val->isVar()) {
      val->type = val->type->generalize(ctx->state.typecheckLevel - 1);
      // See capture_function_partial_proper_realize test
      assign->getLhs()->setType(val->type);
      assign->getRhs()->setType(val->type);
    }
  }

  // Mark declarations or generalized type/functions as done
  if ((!assign->getRhs() || assign->getRhs()->isDone()) &&
      assign->getLhs()->getType()->canRealize()) {
    if (auto r = realize(assign->getLhs()->getType())) {
      // overwrite types to remove dangling unbounds with some partials...
      assign->getLhs()->setType(r->shared_from_this());
      if (assign->getRhs())
        assign->getRhs()->setType(r->shared_from_this());
      assign->setDone();
    }
  } else if (assign->getRhs() && !val->isVar() && !val->type->hasUnbounds(false)) {
    assign->setDone();
  }

  // Register all toplevel variables as global in JIT mode
  //   OR if they are in imported module (not toplevel)
  bool isGlobal = (ctx->cache->compiler->getOptions()->jit && val->isGlobal() &&
                   !val->isGeneric()) ||
                  (canonical == VAR_ARGV) || (canonical == VAR_ARGC) ||
                  (val->isGlobal() && val->getModule() != "");
  if (isGlobal && val->isVar()) {
    registerGlobal(canonical);
    if (ctx->cache->compiler->getOptions()->jit) {
      getImport(STDLIB_IMPORT)->ctx->addToplevel(getUnmangledName(val->getName()), val);
    }
  }

  return assign;
}

/// Transform binding updates. Special handling is done for atomic or in-place
/// statements (e.g., `a += b`).
/// See @c transformInplaceUpdate and @c wrapExpr for details.
Stmt *TypecheckVisitor::transformUpdate(AssignStmt *stmt) {
  if (stmt->getLhs())
    stmt->getLhs()->setAttribute(Attr::ExprNoNarrow);
  stmt->lhs = transform(stmt->getLhs());
  bool lhsImm = false;
  auto lhsPath = extractNarrowingPath(stmt->getLhs(), &lhsImm);

  // Check inplace updates
  auto [inPlace, inPlaceStmt] = transformInplaceUpdate(stmt);
  if (inPlace) {
    if (lhsPath)
      killNarrowingPath(*lhsPath);
    return inPlaceStmt;
  }

  stmt->rhs = transform(stmt->getRhs());
  if (lhsPath && stmt->getRhs()) {
    killNarrowingPath(*lhsPath);
    if (!stmt->getTypeExpr()) {
      // No type update, try to refresh stale flag
      // TODO: refactor so that this logic does not repeat 5x in code
      auto *lhsCls = extractClassType(stmt->getLhs());
      auto *rhsTyp = stmt->getRhs()->getType();
      auto *rhsCls = rhsTyp ? getUnderlyingStaticType(rhsTyp)->getClass() : nullptr;
      if (lhsCls && lhsCls->canRealize() && rhsCls && rhsCls->canRealize()) {
        std::optional<TypeContext::NarrowingFact> assignFact;
        if (lhsCls->is(StdlibTypes::Optional) && !rhsCls->is(StdlibTypes::Optional) &&
            !rhsCls->is(StdlibTypes::NoneType)) {
          if (auto *inner = extractClassGeneric(lhsCls)->getClass();
              inner && inner->canRealize()) {
            bool ok = rhsCls->realizedName() == inner->realizedName();
            if (!ok && getClass(inner)->hasRTTI() && getClass(rhsCls)->hasRTTI()) {
              for (auto &m : getMRO(rhsCls)) {
                if (m->unify(inner, nullptr) >= 0) {
                  ok = true;
                  break;
                }
              }
            }
            if (ok) {
              assignFact = {rhsCls->shared_from_this(), false, lhsImm};
            }
          }
        } else if (lhsCls->is(StdlibTypes::Any) && !rhsCls->is(StdlibTypes::Any) &&
                   !rhsCls->is(StdlibTypes::NoneType)) {
          assignFact = {rhsCls->shared_from_this(), false, lhsImm};
        } else if (getClass(lhsCls)->hasRTTI() && getClass(rhsCls)->hasRTTI() &&
                   lhsCls->name != rhsCls->name) {
          for (auto &m : getMRO(rhsCls)) {
            if (m->unify(lhsCls, nullptr) >= 0) {
              assignFact = {rhsCls->shared_from_this(), false, lhsImm};
              break;
            }
          }
        }
        if (assignFact) {
          ctx->state.narrowings[*lhsPath] = *assignFact;
          if (ctx->state.activeStmtEffect)
            ctx->state.activeStmtEffect->added[*lhsPath] = *assignFact;
        }
      }
    }
  }
  stmt->type = transformType(stmt->getTypeExpr());
  if (stmt->getTypeExpr()) {
    unify(stmt->getLhs()->getType(), instantiateType(stmt->getTypeExpr()->getSrcInfo(),
                                                     extractType(stmt->getTypeExpr())));
  }

  // Annotation-only updates refine the variable's type, not its value.
  if (!stmt->getRhs()) {
    if (realize(stmt->getLhs()->getType()))
      stmt->setDone();
    return nullptr;
  }

  // Case: wrap expressions if needed (e.g. floats or optionals)
  if (wrapExpr(&stmt->rhs, stmt->getLhs()->getType()))
    unify(stmt->getRhs()->getType(), stmt->getLhs()->getType());
  if (stmt->getRhs()->isDone() && realize(stmt->getLhs()->getType()))
    stmt->setDone();

  return nullptr;
}

/// Typecheck instance member assignments (e.g., `a.b = c`) and handle optional
/// instances. Disallow tuple updates.
/// @example
///   `opt.foo = bar` -> `unwrap(opt).foo = wrap(bar)`
/// See @c wrapExpr for more examples.
void TypecheckVisitor::visit(AssignMemberStmt *stmt) {
  stmt->lhs = transform(stmt->getLhs());

  if (auto lhsClass = extractClassType(stmt->getLhs())) {
    // enum_reassign_err: use the existing member globals, without a second
    // registry of enum names in the class cache.
    if (isEnum(lhsClass) && !startswith(stmt->getMember(), "__"))
      if (auto var = in(getClass(lhsClass)->classVars, stmt->getMember());
          var && ctx->forceFind(*var)->getType()->is(lhsClass->name))
        E(Error::CUSTOM, stmt, "cannot reassign enumeration member '{}'",
          stmt->getMember());
    auto member = findMember(lhsClass, stmt->getMember());
    if (!member) {
      // Case: property setters
      auto setters = findMethod(
          lhsClass, fmt::format("{}{}", FN_SETTER_SUFFIX, stmt->getMember()));
      if (!setters.empty()) {
        resultStmt =
            transform(N<ExprStmt>(N<CallExpr>(N<IdExpr>(setters.front()->getFuncName()),
                                              stmt->getLhs(), stmt->getRhs())));
        return;
      }
      // Case: class variables
      if (auto cls = getClass(lhsClass))
        if (auto var = in(cls->classVars, stmt->getMember())) {
          auto a = N<AssignStmt>(N<IdExpr>(*var), transform(stmt->getRhs()));
          a->setUpdate();
          resultStmt = transform(a);
          return;
        }
    }
    if (!member && lhsClass->is(StdlibTypes::Optional)) {
      // Unwrap optional and look up there
      resultStmt = transform(N<AssignMemberStmt>(
          N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), stmt->getLhs()), stmt->getMember(),
          stmt->getRhs()));
      return;
    }
    // Case: transform `pyobj.member = value` to `pyobj._setattr("member", value)`.
    // Mirrors the read path in @c getClassMember, deferring the attribute write to
    // CPython at runtime.
    if (!member && lhsClass->is(StdlibTypes::PyObject)) {
      resultStmt = transform(
          N<ExprStmt>(N<CallExpr>(N<DotExpr>(stmt->getLhs(), "_setattr"),
                                  N<StringExpr>(stmt->getMember()), stmt->getRhs())));
      return;
    }
    // Case: __setattr__ support. Ensure that only Literal[str] arguments are accepted.
    if (!member) {
      auto u = instantiateUnbound(), v = instantiateUnbound();
      u->staticKind = LiteralKind::String;
      if (auto m =
              findBestMethod(lhsClass, "__setattr__", {lhsClass, u.get(), v.get()})) {
        if (std::ranges::any_of(m->funcGenerics, [&](const auto &generic) {
              return getUnmangledName(generic.name) != "Self" &&
                     generic.getType()->getStaticKind() == LiteralKind::String;
            })) {
          resultStmt = transform(N<ExprStmt>(
              N<CallExpr>(N<DotExpr>(stmt->getLhs(), "__setattr__"),
                          N<StringExpr>(stmt->getMember()), stmt->getRhs())));
          return;
        }
      }
    }

    if (!member) {
      E(Error::DOT_NO_ATTR, stmt->getLhs(), lhsClass->prettyString(),
        stmt->getMember());
      return;
    }
    if (lhsClass->isRecord()) // prevent tuple member assignment
      E(Error::ASSIGN_UNEXPECTED_FROZEN, stmt->getLhs());

    stmt->rhs = transform(stmt->getRhs());
    if (auto lhsPath = extractNarrowingPath(stmt->getLhs())) {
      lhsPath->fields.push_back(stmt->getMember());
      killNarrowingPath(*lhsPath);
    }
    killNarrowingField(stmt->getMember());
    stmt->type = transformType(stmt->getTypeExpr());
    if (stmt->getTypeExpr()) {
      unify(stmt->getRhs()->getType(),
            instantiateType(stmt->getTypeExpr()->getSrcInfo(),
                            extractType(stmt->getTypeExpr())));
    }

    auto ftyp = instantiateClassField(*member, lhsClass);
    if (!ftyp->canRealize() && member->typeExpr) {
      unify(ftyp.get(), extractType(withClassGenerics(lhsClass, [&]() {
              return transform(clean_clone(member->typeExpr));
            })));
    }

    if (!wrapExpr(&stmt->rhs, ftyp.get()))
      return;
    unify(stmt->getRhs()->getType(), ftyp.get());

    if (stmt->getRhs()->isDone())
      stmt->setDone();
  }
}

/// Transform in-place and atomic updates.
/// @example
///   `a += b` -> `a.__iadd__(a, b)` if `__iadd__` exists
///   Capsule operations:
///   `a = b` -> a.val[0] = b
///   `a += b` -> a.val[0] += b
///   Atomic operations (when the needed magics are available):
///   `a = b`         -> `type(a).__atomic_xchg__(__ptr__(a), b)`
///   `a += b`        -> `type(a).__atomic_add__(__ptr__(a), b)`
///   `a = min(a, b)` -> `type(a).__atomic_min__(__ptr__(a), b)` (same for `max`)
/// @return a tuple indicating whether (1) the update statement can be replaced with an
///         expression, and (2) the replacement expression.
std::pair<bool, Stmt *> TypecheckVisitor::transformInplaceUpdate(AssignStmt *stmt) {
  // Case: capsule operations
  if (auto c = cast<CallExpr>(stmt->getLhs());
      c && isFunctionExpr(c->getExpr(), getMangledMethod("", StdlibTypes::Capsule, "_get"))) {
    return {
        true,
        transform(N<AssignStmt>(
            N<IndexExpr>(N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Capsule, "_ptr")),
                                     c->begin()->getExpr()),
                         N<IntExpr>(0)),
            stmt->getRhs()))};
  }

  // Case: in-place updates (e.g., `a += b`).
  // They are stored as `Update(a, Binary(a + b, inPlace=true))`
  auto bin = cast<BinaryExpr>(stmt->getRhs());
  if (bin && bin->isInPlace()) {
    bin->lexpr = transform(bin->getLhs());
    bin->rexpr = transform(bin->getRhs());

    if (!stmt->getRhs()->getType())
      stmt->getRhs()->setType(instantiateUnbound());
    if (bin->getLhs()->getClassType() && bin->getRhs()->getClassType()) {
      if (auto transformed = transformBinaryInplaceMagic(bin, stmt->isAtomicUpdate())) {
        unify(stmt->getRhs()->getType(), transformed->getType());
        return {true, transform(N<ExprStmt>(transformed))};
      } else if (!stmt->isAtomicUpdate()) {
        // If atomic, call normal magic and then use __atomic_xchg__ below
        return {false, nullptr};
      }
    } else { // Delay
      unify(stmt->getLhs()->getType(),
            unify(stmt->getRhs()->getType(), instantiateUnbound()));
      return {true, nullptr};
    }
  }

  // Case: atomic min/max operations.
  // Note: check only `a = min(a, b)`; does NOT check `a = min(b, a)`
  auto lhsClass = extractClassType(stmt->getLhs());
  auto call = cast<CallExpr>(stmt->getRhs());
  auto lei = cast<IdExpr>(stmt->getLhs());
  auto cei = call ? cast<IdExpr>(call->getExpr()) : nullptr;
  if (stmt->isAtomicUpdate() && call && lei && cei &&
      (cei->getValue() == "min" || cei->getValue() == "max") && call->size() == 2) {
    call->front().value = transform(call->front());
    if (cast<IdExpr>(call->front()) &&
        cast<IdExpr>(call->front())->getValue() == lei->getValue()) {
      // `type(a).__atomic_min__(__ptr__(a), b)`
      auto ptrTyp =
          instantiateType(stmt->getLhs()->getSrcInfo(), getStdLibType(StdlibTypes::Ptr),
                          std::vector<types::Type *>{lhsClass});
      (*call)[1].value = transform((*call)[1]);
      auto rhsTyp = extractClassType((*call)[1].value);
      if (auto method =
              findBestMethod(lhsClass, fmt::format("__atomic_{}__", cei->getValue()),
                             {ptrTyp.get(), rhsTyp})) {
        return {true,
                transform(N<ExprStmt>(N<CallExpr>(
                    N<IdExpr>(method->getFuncName()),
                    N<CallExpr>(N<IdExpr>(StdlibTypes::PtrOf), stmt->getLhs()), (*call)[1])))};
      }
    }
  }

  // Case: atomic assignments
  if (stmt->isAtomicUpdate() && lhsClass) {
    // `type(a).__atomic_xchg__(__ptr__(a), b)`
    stmt->rhs = transform(stmt->getRhs());
    if (auto rhsClass = stmt->getRhs()->getClassType()) {
      auto ptrType =
          instantiateType(stmt->getLhs()->getSrcInfo(), getStdLibType(StdlibTypes::Ptr),
                          std::vector<types::Type *>{lhsClass});
      if (auto m =
              findBestMethod(lhsClass, "__atomic_xchg__", {ptrType.get(), rhsClass})) {
        return {true, transform(N<ExprStmt>(
                          N<CallExpr>(N<IdExpr>(m->getFuncName()),
                                      N<CallExpr>(N<IdExpr>(StdlibTypes::PtrOf), stmt->getLhs()),
                                      stmt->getRhs())))};
      }
    }
  }

  return {false, nullptr};
}

} // namespace codon::ast

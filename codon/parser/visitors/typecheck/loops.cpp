// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <string>
#include <tuple>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;
namespace codon::ast {

using namespace types;
using namespace matcher;

/// Ensure that `break` is in a loop.
/// Transform if a loop break variable is available
/// (e.g., a break within loop-else block).
/// @example
///   `break` -> `no_break = False; break`

void TypecheckVisitor::visit(BreakStmt *stmt) {
  if (!ctx->getBase()->getLoop())
    E(Error::EXPECTED_LOOP, stmt, "break");
  ctx->getBase()->getLoop()->flat = false;
  if (!ctx->getBase()->getLoop()->breakVar.empty()) {
    resultStmt =
        N<SuiteStmt>(transform(N<AssignStmt>(
                         N<IdExpr>(ctx->getBase()->getLoop()->breakVar),
                         N<BoolExpr>(false), nullptr, AssignStmt::UpdateMode::Update)),
                     N<BreakStmt>());
  } else {
    stmt->setDone();
    if (!ctx->state.staticLoops.back().empty()) {
      auto a = N<AssignStmt>(N<IdExpr>(ctx->state.staticLoops.back()), N<BoolExpr>(false));
      a->setUpdate();
      resultStmt = transform(N<SuiteStmt>(a, stmt));
    }
  }
}

/// Ensure that `continue` is in a loop
void TypecheckVisitor::visit(ContinueStmt *stmt) {
  if (!ctx->getBase()->getLoop())
    E(Error::EXPECTED_LOOP, stmt, "continue");
  ctx->getBase()->getLoop()->flat = false;

  stmt->setDone();
  if (!ctx->state.staticLoops.back().empty()) {
    resultStmt = N<BreakStmt>();
    resultStmt->setDone();
  }
}

/// Transform a while loop.
/// @example
///   `while cond: ...`           ->  `while cond: ...`
///   `while cond: ... else: ...` -> ```no_break = True
///                                     while cond:
///                                       ...
///                                     if no_break: ...```
void TypecheckVisitor::visit(WhileStmt *stmt) {
  // Check for while-else clause
  std::string breakVar;
  if (stmt->getElse() && stmt->getElse()->firstInBlock()) {
    // no_break = True
    breakVar = getTemporaryVar("no_break");
    prependStmts->push_back(
        transform(N<AssignStmt>(N<IdExpr>(breakVar), N<BoolExpr>(true))));
  }

  ctx->state.staticLoops.push_back(stmt->gotoVar.empty() ? "" : stmt->gotoVar);
  ctx->getBase()->loops.emplace_back(breakVar);

  killLoopMutations(stmt); // to avoid loop mutations messing up with narrowings

  stmt->getCond()->setExpectedType(getStdLibType(StdlibTypes::Bool));
  stmt->cond = transform(stmt->getCond());
  auto cf = extractConditionFacts(stmt->getCond());
  wrapExpr(&stmt->cond, getStdLibType(StdlibTypes::Bool));

  auto savedNarrowings = ctx->state.narrowings;
  auto *outerEffect = ctx->state.activeStmtEffect;
  ctx->state.activeStmtEffect = nullptr;
  applyNarrowingFacts(cf.onTrue);

  ctx->state.blockLevel++;
  stmt->suite = SuiteStmt::wrap(transform(stmt->getSuite()));
  ctx->state.blockLevel--;
  ctx->state.staticLoops.pop_back();

  auto afterLoop = std::move(ctx->state.narrowings);
  ctx->state.activeStmtEffect = outerEffect;
  ctx->state.narrowings = std::move(savedNarrowings);
  for (auto it = ctx->state.narrowings.begin(); it != ctx->state.narrowings.end();) {
    auto aft = afterLoop.find(it->first);
    if (aft == afterLoop.end()) {
      auto p = it->first;
      it = ctx->state.narrowings.erase(it);
      if (outerEffect)
        outerEffect->killed.push_back(p);
    } else {
      if (aft->second.stale) {
        it->second.stale = true;
        if (outerEffect)
          outerEffect->callsOccurred = true;
      }
      ++it;
    }
  }

  // Complete while-else clause
  if (stmt->getElse() && stmt->getElse()->firstInBlock()) {
    auto es = stmt->getElse();
    stmt->elseSuite = nullptr;
    resultStmt = transform(N<SuiteStmt>(stmt, N<IfStmt>(N<IdExpr>(breakVar), es)));
  }
  ctx->getBase()->loops.pop_back();

  if (stmt->getCond()->isDone() && stmt->getSuite()->isDone())
    stmt->setDone();
}

/// Typecheck for statements. Wrap the iterator expression with `__iter__` if needed.
/// See @c transformHeterogenousTupleFor for iterating heterogenous tuples.
void TypecheckVisitor::visit(ForStmt *stmt) {
  stmt->decorator = transformForDecorator(stmt->getDecorator());

  if (auto fc = cast<CallExpr>(stmt->getDecorator())) {
    if (auto fi = cast<IdExpr>(fc->getExpr());
        fi && fi->getType()->getFunc() &&
        fi->getType()->getFunc()->getFuncName() ==
            getMangledFunc("std.openmp", "for_par")) {
      if (auto n = extractFuncGeneric(fi->getType(), 3)->getBoolStatic();
          n && n->value) {
        prependStmts->push_back(
            transform(N<ImportStmt>(N<IdExpr>("gpu"), nullptr, std::vector<Param>{},
                                    nullptr, getTemporaryVar("_"))));
      }
    }
  }

  std::string breakVar;
  // Needs in-advance transformation to prevent name clashes with the iterator variable
  stmt->getIter()->setAttribute(
      Attr::ExprNoSpecial); // do not expand special calls here,
                            // might be needed for static loops!
  stmt->iter = transform(stmt->getIter());

  // Check for for-else clause
  Stmt *assign = nullptr;
  if (stmt->getElse() && stmt->getElse()->firstInBlock()) {
    breakVar = getTemporaryVar("no_break");
    assign = transform(N<AssignStmt>(N<IdExpr>(breakVar), N<BoolExpr>(true)));
  }

  // Extract the iterator type of the for
  auto iterType = extractClassType(stmt->getIter());
  if (!iterType)
    return; // wait until the iterator is known

  auto [delay, staticLoop] = transformStaticForLoop(stmt);
  if (delay)
    return;
  if (staticLoop) {
    resultStmt = staticLoop;
    return;
  }

  // Case: iterating a non-generator. Wrap with `__iter__`
  bool isGenerator =
      iterType->name == (stmt->isAsync() ? StdlibTypes::AsyncGenerator : StdlibTypes::Generator);
  if (!isGenerator && !stmt->isWrapped()) {
    stmt->iter = transform(N<CallExpr>(
        N<DotExpr>(stmt->getIter(), stmt->isAsync() ? "__aiter__" : "__iter__")));
    iterType = extractClassType(stmt->getIter());
    stmt->wrapped = true;
    if (!iterType)
      return;
    isGenerator = iterType->name == (stmt->isAsync() ? StdlibTypes::AsyncGenerator : StdlibTypes::Generator);
  }

  // Delay target unpacking until the yielded type is known. A compiler-owned
  // tuple temporary needs neither a copy nor a runtime check for matching arity.
  if (!cast<IdExpr>(stmt->getVar())) {
    auto var = N<IdExpr>(ctx->cache->getTemporaryVar("for"));
    if (isGenerator)
      var->setType(extractClassGeneric(iterType)->shared_from_this());
    auto ns = unpackAssignment(stmt->getVar(), var, true);
    stmt->suite = N<SuiteStmt>(ns, stmt->getSuite());
    stmt->var = var;
  }

  ctx->getBase()->loops.emplace_back(breakVar);
  auto var = cast<IdExpr>(stmt->getVar());
  seqassert(var, "corrupt for variable: {}", *(stmt->getVar()));

  if (!var->hasAttribute(Attr::ExprDominated) &&
      !var->hasAttribute(Attr::ExprDominatedUsed)) {
    ctx->addVar(
        getUnmangledName(var->getValue()), ctx->generateCanonicalName(var->getValue()),
        stmt->getVar()->getType() ? stmt->getVar()->getType()->shared_from_this()
                                  : instantiateUnbound(),
        getTime());
  } else if (var->hasAttribute(Attr::ExprDominatedUsed)) {
    var->eraseAttribute(Attr::ExprDominatedUsed);
    var->setAttribute(Attr::ExprDominated);
    stmt->suite = N<SuiteStmt>(
        N<AssignStmt>(N<IdExpr>(fmt::format("{}{}", var->getValue(), VAR_USED_SUFFIX)),
                      N<BoolExpr>(true), nullptr, AssignStmt::UpdateMode::Update),
        stmt->getSuite());
  }
  if (stmt->getVar())
    stmt->getVar()->setAttribute(Attr::ExprNoNarrow);
  stmt->var = transform(stmt->getVar());
  if (auto *vid = cast<IdExpr>(stmt->getVar()))
    killNarrowingPath({vid->getValue(), {}});

  // Unify iterator variable and the iterator type
  if (iterType && !isGenerator)
    E(Error::EXPECTED_GENERATOR, stmt->getIter());
  if (iterType)
    unify(stmt->getVar()->getType(), extractClassGeneric(iterType));

  killLoopMutations(stmt);
  auto savedNarrowings = ctx->state.narrowings;
  auto *outerEffect = ctx->state.activeStmtEffect;
  ctx->state.activeStmtEffect = nullptr;

  ctx->state.staticLoops.emplace_back();
  ctx->state.blockLevel++;
  stmt->suite = SuiteStmt::wrap(transform(stmt->getSuite()));
  ctx->state.blockLevel--;
  ctx->state.staticLoops.pop_back();

  auto afterLoop = std::move(ctx->state.narrowings);
  ctx->state.activeStmtEffect = outerEffect;
  ctx->state.narrowings = std::move(savedNarrowings);
  for (auto it = ctx->state.narrowings.begin(); it != ctx->state.narrowings.end();) {
    auto aft = afterLoop.find(it->first);
    if (aft == afterLoop.end()) {
      auto p = it->first;
      it = ctx->state.narrowings.erase(it);
      if (outerEffect)
        outerEffect->killed.push_back(p);
    } else {
      if (aft->second.stale) {
        it->second.stale = true;
        if (outerEffect)
          outerEffect->callsOccurred = true;
      }
      ++it;
    }
  }

  if (ctx->getBase()->getLoop()->flat)
    stmt->flat = true;

  // Complete for-else clause
  if (stmt->getElse() && stmt->getElse()->firstInBlock()) {
    auto es = stmt->getElse();
    stmt->elseSuite = nullptr;
    resultStmt =
        transform(N<SuiteStmt>(assign, stmt, N<IfStmt>(N<IdExpr>(breakVar), es)));
    stmt->elseSuite = nullptr;
  }

  ctx->getBase()->loops.pop_back();

  if (stmt->getIter()->isDone() && stmt->getSuite()->isDone())
    stmt->setDone();
}

/// Transform and check for OpenMP decorator.
/// @example
///   `@par(num_threads=2, openmp="schedule(static)")` ->
///   `for_par(num_threads=2, schedule="static")`
Expr *TypecheckVisitor::transformForDecorator(Expr *decorator) {
  if (!decorator)
    return nullptr;
  Expr *callee = decorator;
  if (auto c = cast<CallExpr>(callee))
    callee = c->getExpr();
  auto ci = cast<IdExpr>(transform(callee));
  if (!ci || !startswith(ci->getValue(), getMangledFunc("std.openmp", "for_par"))) {
    E(Error::LOOP_DECORATOR, decorator);
  }

  std::vector<CallArg> args;
  std::string openmp;
  std::vector<CallArg> omp;
  if (auto c = cast<CallExpr>(decorator))
    for (auto &a : *c) {
      if (a.getName() == "openmp" ||
          (a.getName().empty() && openmp.empty() && cast<StringExpr>(a.getExpr()))) {
        auto ompOrErr =
            parseOpenMP(ctx->cache, cast<StringExpr>(a.getExpr())->getValue(),
                        a.value->getSrcInfo());
        if (!ompOrErr)
          throw exc::ParserException(ompOrErr.takeError());
        omp = *ompOrErr;
      } else {
        args.emplace_back(a.getName(), transform(a.getExpr()));
      }
    }
  for (auto &a : omp)
    args.emplace_back(a.getName(), transform(a.getExpr()));
  return transform(N<CallExpr>(transform(N<IdExpr>("for_par")), args));
}

/// Handle static for constructs.
/// @example
///   `for i in statictuple(1, x): <suite>` ->
///   ```loop = True
///      while loop:
///        while loop:
///          i: Literal[int] = 1; <suite>; break
///        while loop:
///          i = x; <suite>; break
///        break
/// If a loop is flat, while wrappers are removed.
/// A separate suite is generated for each static iteration.
std::pair<bool, Stmt *> TypecheckVisitor::transformStaticForLoop(const ForStmt *stmt) {
  auto loopVar = getTemporaryVar("loop");
  auto suite = clean_clone(stmt->getSuite());
  auto [ok, delay, preamble, items] = transformStaticLoopCall(
      stmt->getVar(), stmt->getIter(), [&](Stmt *assigns) {
        Stmt *ret = nullptr;
        if (!stmt->flat) {
          auto brk = N<BreakStmt>();
          brk->setDone(); // Avoid transforming this one to skip extra checks
          // var [: Static] := expr; suite...
          auto loop = N<WhileStmt>(N<IdExpr>(loopVar),
                                   N<SuiteStmt>(assigns, clone(suite), brk));
          loop->gotoVar = loopVar;
          ret = loop;
        } else {
          ret = N<SuiteStmt>(assigns, clone(stmt->getSuite()));
        }
        return ret;
      });
  if (!ok)
    return {false, nullptr};
  if (delay)
    return {true, nullptr};

  // Close the loop
  auto block = N<SuiteStmt>();
  block->addStmt(preamble);
  for (auto &i : items)
    block->addStmt(cast<Stmt>(i));
  Stmt *loop = nullptr;
  if (!stmt->flat) {
    ctx->state.blockLevel++;
    if (stmt->getElse()) {
      auto end = N<BreakStmt>();
      end->setDone();
      block->addStmt(end);
    } else {
      auto end = N<AssignStmt>(N<IdExpr>(loopVar), N<BoolExpr>(false));
      end->setUpdate();
      block->addStmt(end);
    }
    auto result = N<SuiteStmt>(N<AssignStmt>(N<IdExpr>(loopVar), N<BoolExpr>(true)),
                               N<WhileStmt>(N<IdExpr>(loopVar), block));
    if (stmt->getElse())
      result->addStmt(N<IfStmt>(N<IdExpr>(loopVar), clean_clone(stmt->getElse())));
    loop = transform(result);
    ctx->state.blockLevel--;
  } else {
    if (stmt->getElse())
      block->addStmt(clean_clone(stmt->getElse()));
    loop = transform(block);
  }
  return {false, loop};
}

std::tuple<bool, bool, Stmt *, std::vector<ASTNode *>>
TypecheckVisitor::transformStaticLoopCall(Expr *varExpr, Expr *iter,
                                          const std::function<ASTNode *(Stmt *)> &wrap,
                                          bool allowNonHeterogenous) {
  if (!iter->getClassType())
    return {true, true, nullptr, {}};

  std::vector<std::string> vars{};
  if (auto ei = cast<IdExpr>(varExpr)) {
    vars.push_back(ei->getValue());
  } else {
    Items<Expr *> *list = nullptr;
    if (auto el = cast<ListExpr>(varExpr))
      list = el;
    else if (auto et = cast<TupleExpr>(varExpr))
      list = et;
    if (list) {
      for (const auto &it : *list)
        if (auto eli = cast<IdExpr>(it)) {
          vars.push_back(eli->getValue());
        } else {
          return {false, false, nullptr, {}};
        }
    } else {
      return {false, false, nullptr, {}};
    }
  }

  Stmt *preamble = nullptr;
  iter = getHeadExpr(iter);
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  std::vector<Stmt *> block;
  if (fn &&
      startswith(fn->getValue(), getMangledFunc("std.internal.static", "tuple"))) {
    block = populateStaticTupleLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "range", 1))) {
    block = populateSimpleStaticRangeLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "range"))) {
    block = populateStaticRangeLoop(iter, vars);
  } else if (fn &&
             startswith(fn->getValue(), getMangledMethod("std.internal.static",
                                                         "function", "overloads"))) {
    block = populateStaticFnOverloadsLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "enumerate"))) {
    block = populateStaticEnumerateLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "vars"))) {
    block = populateStaticVarsLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "methods"))) {
    block = populateStaticMethodsLoop(iter, vars);
  } else if (fn && startswith(fn->getValue(),
                              getMangledFunc("std.internal.static", "vars_types"))) {
    block = populateStaticVarTypesLoop(iter, vars);
  } else {
    if (iter->getType()->is(StdlibTypes::Tuple)) {
      // Maybe heterogenous?
      if (!iter->getType()->canRealize())
        return {true, true, nullptr, {}}; // wait until the tuple is fully realizable
      if (!isHeterogenous(iter->getClassType()) && !allowNonHeterogenous &&
          (iter->getClassType()->size() || cast<IdExpr>(varExpr)))
        return {false, false, nullptr, {}};
      block = populateStaticHeterogenousTupleLoop(iter, vars);
      preamble = block.back();
      block.pop_back();
    } else {
      return {false, false, nullptr, {}};
    }
  }
  std::vector<ASTNode *> wrapBlock;
  wrapBlock.reserve(block.size());
  for (auto b : block) {
    wrapBlock.push_back(wrap(b));
  }
  return {true, false, preamble, wrapBlock};
}

} // namespace codon::ast

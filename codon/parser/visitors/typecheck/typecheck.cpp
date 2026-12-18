// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "typecheck.h"

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <utility>
#include <vector>

#include "codon/cir/pyextension.h"
#include "codon/cir/util/irtools.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/ctx.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;
using namespace matcher;

/// Simplify an AST node. Load standard library if needed.
/// @param cache     Pointer to the shared cache ( @c Cache )
/// @param file      Filename to be used for error reporting
/// @param barebones Use the bare-bones standard library for faster testing
/// @param defines   User-defined static values (typically passed as `codon run -DX=Y`).
///                  Each value is passed as a string.
Stmt *TypecheckVisitor::apply(
    Cache *cache, Stmt *node, const std::string &file,
    const std::unordered_map<std::string, std::string> &defines,
    const std::unordered_map<std::string, std::string> &earlyDefines, bool barebones) {
  auto preamble = cache->N<SuiteStmt>();
  seqassertn(cache->module, "cache's module is not set");

  // Load standard library if it has not been loaded
  if (!in(cache->imports, STDLIB_IMPORT))
    loadStdLibrary(cache, preamble, earlyDefines, barebones);

  // Set up the context and the cache
  auto ctx = std::make_shared<TypeContext>(cache, file);
  cache->imports[file].update(MAIN_IMPORT, file, ctx);
  cache->imports[MAIN_IMPORT] = cache->imports[file];
  ctx->setFilename(file);
  ctx->setModule({ImportFile::PACKAGE, file, MODULE_MAIN});

  // Prepare the code
  auto tv = TypecheckVisitor(ctx, preamble);
  auto *suite = tv.N<SuiteStmt>();
  auto &stmts = suite->items;
  // Load compile-time defines (e.g., codon run -DFOO=1 ...)
  for (auto &d : defines) {
    if (startswith(d.second, "str:")) {
      stmts.push_back(tv.N<AssignStmt>(tv.N<IdExpr>(d.first),
                                       tv.N<StringExpr>(d.second.substr(4)),
                                       tv.N<IdExpr>(StdlibTypes::LiteralStr)));
    } else if (startswith(d.second, "bool:")) {
      stmts.push_back(tv.N<AssignStmt>(
          tv.N<IdExpr>(d.first), tv.N<BoolExpr>(d.second == "bool:True" ? true : false),
          tv.N<IdExpr>(StdlibTypes::LiteralBool)));
    } else {
      stmts.push_back(tv.N<AssignStmt>(
          tv.N<IdExpr>(d.first),
          tv.N<IntExpr>(startswith(d.second, "int:") ? d.second.substr(4) : d.second),
          tv.N<IdExpr>(StdlibTypes::LiteralInt)));
    }
  }
  // Set up __name__
  stmts.push_back(
      tv.N<AssignStmt>(tv.N<IdExpr>("__name__"), tv.N<StringExpr>(MODULE_MAIN)));
  stmts.push_back(tv.N<AssignStmt>(tv.N<IdExpr>("__file__"), tv.N<StringExpr>(file)));
  stmts.push_back(node);

  if (auto err = ScopingVisitor::apply(cache, suite, &ctx->globalShadows))
    throw exc::ParserException(std::move(err));
  tv.preregisterClasses(suite);
  // LOG(">> {}", suite->toPythonString(true, 2));
  auto n = tv.inferTypes(suite, true);
  if (!n) {
    auto errors = tv.findTypecheckErrors(suite);
    // LOG("-> {}", suite->toString(2));
    throw exc::ParserException(errors);
  }

  suite = tv.N<SuiteStmt>();
  suite->items.push_back(preamble);
  suite->items.push_back(n);

  if (!cache->compiler->getOptions()->pyext)
    tv.prepareVTables();

  if (!ctx->cache->errors.empty())
    throw exc::ParserException(ctx->cache->errors);

  return suite;
}

void TypecheckVisitor::loadStdLibrary(
    Cache *cache, SuiteStmt *preamble,
    const std::unordered_map<std::string, std::string> &earlyDefines, bool barebones) {
  // Load the internal.__init__
  auto stdlib = std::make_shared<TypeContext>(cache, STDLIB_IMPORT);
  auto stdlibPath = getImportFile(cache, STDLIB_INTERNAL_MODULE, "", true);
  const std::string initFile = "__init__.codon";
  if (!stdlibPath || !endswith(stdlibPath->path, initFile))
    E(Error::COMPILER_NO_STDLIB);

  /// Use __init_test__ for faster testing (e.g., #%% name,barebones)
  /// TODO: get rid of it one day...
  if (barebones) {
    stdlibPath->path =
        stdlibPath->path.substr(0, stdlibPath->path.size() - initFile.size()) +
        "__init_test__.codon";
  }
  stdlib->setFilename(stdlibPath->path);
  cache->imports[stdlibPath->path].update(STDLIB_IMPORT, stdlibPath->path, stdlib);
  cache->imports[STDLIB_IMPORT] = cache->imports[stdlibPath->path];

  // Load the standard library
  stdlib->isStdlibLoading = true;
  stdlib->setModule({ImportFile::STDLIB, stdlibPath->path, "__init__"});
  stdlib->setFilename(stdlibPath->path);

  // 1. Core definitions
  cache->classes[VAR_CLASS_TOPLEVEL] = Cache::Class();
  auto coreOrErr =
      parseCode(stdlib->cache, stdlibPath->path, "from internal.core import *");
  if (!coreOrErr)
    throw exc::ParserException(coreOrErr.takeError());
  auto *core = *coreOrErr;
  if (auto err = ScopingVisitor::apply(stdlib->cache, core))
    throw exc::ParserException(std::move(err));
  auto tv = TypecheckVisitor(stdlib, preamble);
  if (auto n = tv.inferTypes(core, true)) {
    core = n;
  } else {
    auto errors = tv.findTypecheckErrors(core);
    throw exc::ParserException(errors);
  }
  preamble->addStmt(core);

  // 2. Load early compile-time defines (for standard library)
  for (auto &d : earlyDefines) {
    AssignStmt *s = nullptr;
    if (startswith(d.second, "str:")) {
      s = tv.N<AssignStmt>(tv.N<IdExpr>(d.first), tv.N<StringExpr>(d.second.substr(4)),
                           tv.N<IdExpr>(StdlibTypes::LiteralStr));
    } else if (startswith(d.second, "bool:")) {
      s = tv.N<AssignStmt>(tv.N<IdExpr>(d.first),
                           tv.N<BoolExpr>(d.second == "bool:True" ? true : false),
                           tv.N<IdExpr>(StdlibTypes::LiteralBool));
    } else {
      s = tv.N<AssignStmt>(
          tv.N<IdExpr>(d.first),
          tv.N<IntExpr>(startswith(d.second, "int:") ? d.second.substr(4) : d.second),
          tv.N<IdExpr>(StdlibTypes::LiteralInt));
    }
    auto def = tv.transform(s);
    preamble->addStmt(def);
  }

  // 3. Load stdlib
  auto stdOrErr = parseFile(stdlib->cache, stdlibPath->path);
  if (!stdOrErr)
    throw exc::ParserException(stdOrErr.takeError());
  auto std = *stdOrErr;
  if (auto err = ScopingVisitor::apply(stdlib->cache, std, &stdlib->globalShadows))
    throw exc::ParserException(std::move(err));
  tv = TypecheckVisitor(stdlib, preamble);
  tv.preregisterClasses(std);
  if (auto n = tv.inferTypes(std, true)) {
    std = n;
  } else {
    auto errors = tv.findTypecheckErrors(std);
    throw exc::ParserException(errors);
  }
  preamble->addStmt(std);
  stdlib->isStdlibLoading = false;
}

/// Simplify an AST node. Assumes that the standard library is loaded.
Stmt *TypecheckVisitor::apply(const std::shared_ptr<TypeContext> &ctx, Stmt *node,
                              const std::string &file, bool sweepForceRealize) {
  ctx->prepareCheckpoint();
  auto oldFilename = ctx->getFilename();
  ctx->setFilename(file);
  auto preamble = ctx->cache->N<ast::SuiteStmt>();
  auto tv = TypecheckVisitor(ctx, preamble);
  auto n = tv.inferTypes(node, sweepForceRealize);
  ctx->setFilename(oldFilename);
  if (!n) {
    auto errors = tv.findTypecheckErrors(node);
    throw exc::ParserException(errors);
  }
  if (!ctx->cache->errors.empty())
    throw exc::ParserException(ctx->cache->errors);

  auto suite = ctx->cache->N<SuiteStmt>(preamble);
  suite->addStmt(n);
  return suite;
}

/**************************************************************************************/

TypecheckVisitor::TypecheckVisitor(std::shared_ptr<TypeContext> ctx, SuiteStmt *pre,
                                   const std::shared_ptr<std::vector<Stmt *>> &stmts)
    : ctx(std::move(ctx)), resultExpr(nullptr), resultStmt(nullptr) {
  preamble = pre ? pre : this->ctx->cache->N<SuiteStmt>();
  prependStmts = stmts ? stmts : std::make_shared<std::vector<Stmt *>>();
}

/**************************************************************************************/

Expr *TypecheckVisitor::transform(Expr *expr) { return transform(expr, true); }

/// Transform an expression node.
Expr *TypecheckVisitor::transform(Expr *expr, bool allowTypes) {
  if (!expr)
    return nullptr;

  if (!expr->getType())
    expr->setType(instantiateUnbound());

  if (!expr->isDone()) {
    TypecheckVisitor v(ctx, preamble, prependStmts);
    v.setSrcInfo(expr->getSrcInfo());
    ctx->pushNode(expr);
    expr->accept(v);
    ctx->popNode();
    if (v.resultExpr) {
      for (auto it = expr->attributes_begin(); it != expr->attributes_end(); ++it) {
        const auto *attr = expr->getAttribute(*it);
        if (!v.resultExpr->hasAttribute(*it))
          v.resultExpr->setAttribute(*it, attr->clone());
      }
      v.resultExpr->setOrigExpr(expr->getOrigExpr() ? expr->getOrigExpr() : expr);
      expr = v.resultExpr;
      if (!expr->getType())
        expr->setType(instantiateUnbound());
    }
    if (!allowTypes && expr && isTypeExpr(expr))
      E(Error::UNEXPECTED_TYPE, expr, "type");
    if (expr->isDone())
      ctx->changedNodes++;
  }
  if (expr) {
    if (!expr->hasAttribute(Attr::ExprDoNotRealize)) {
      if (auto p = realizeExprType(expr->getType())) {
        unify(expr->getType(), p);
      }
    }
    LOG_TYPECHECK("[expr] {}: {}{}", getSrcInfo(), *(expr),
                  expr->isDone() ? "[done]" : "");
  }
  return expr;
}

/// Transform a type expression node.
/// Special case: replace `None` with `NoneType`
/// @throw @c ParserException if a node is not a type (use @c transform instead).
Expr *TypecheckVisitor::transformType(Expr *expr, bool simple) {
  // In annotations, the builtin type describes arbitrary class values
  if (auto id = cast<IdExpr>(expr); id) {
    auto builtin = ctx->find(id->getValue(), getTime());
    if (builtin && builtin->getName() == StdlibTypes::Type) {
      auto annotation = N<IdExpr>(StdlibTypes::Type);
      annotation->setType(instantiateType(getStdLibType(StdlibTypes::Type)));
      annotation->setDone();
      return annotation;
    }
  }
  if (cast<NoneExpr>(expr)) {
    auto ne = N<IdExpr>(StdlibTypes::NoneType);
    ne->setSrcInfo(expr->getSrcInfo());
    expr = ne;
  }
  // Keep realization deferred in nested type arguments even if they aren't simple.
  SetInScope defer(&ctx->deferTypeRealization, simple || ctx->deferTypeRealization);
  SetInScope simpleTypes(&ctx->simpleTypes, simple);
  expr = transform(expr);
  if (expr) {
    if (expr->getType()->getStaticKind()) {
      ;
    } else if (isTypeExpr(expr)) {
      expr->setType(instantiateType(expr->getType()));
    } else if (expr->getType()->getUnbound() &&
               !expr->getType()->getUnbound()->genericName.empty()) {
      // generic!
      expr->setType(instantiateType(expr->getType()));
    } else if (expr->getType()->getUnbound() && expr->getType()->getUnbound()->trait) {
      // generic (is type)!
      expr->setType(instantiateType(expr->getType()));
    } else {
      E(Error::EXPECTED_TYPE, expr, "type");
    }
  }
  return expr;
}

void TypecheckVisitor::defaultVisit(Expr *e) {
  seqassert(false, "unexpected AST node {}", e->toString());
}

/// Transform a statement node.
Stmt *TypecheckVisitor::transform(Stmt *stmt) {
  if (!stmt || stmt->isDone())
    return stmt;

  TypecheckVisitor v(ctx, preamble);
  v.setSrcInfo(stmt->getSrcInfo());
  ctx->pushNode(stmt);

  int64_t time = 0;
  if (auto a = stmt->getAttribute<ir::IntValueAttribute>(Attr::ExprTime))
    time = a->value;
  auto oldTime = ctx->time;
  ctx->time = time;
  stmt->accept(v);
  ctx->time = oldTime;
  ctx->popNode();
  if (v.resultStmt)
    stmt = v.resultStmt;
  if (!v.prependStmts->empty()) {
    if (stmt)
      v.prependStmts->push_back(stmt);
    bool done = true;
    for (auto &s : *(v.prependStmts))
      done &= s->isDone();
    stmt = N<SuiteStmt>(*v.prependStmts);
    if (done)
      stmt->setDone();
  }
  if (stmt->isDone())
    ctx->changedNodes++;
  return stmt;
}

void TypecheckVisitor::defaultVisit(Stmt *s) {
  seqassert(false, "unexpected AST node {}", s->toString());
}

/**************************************************************************************/

/// Typecheck statement expressions.
void TypecheckVisitor::visit(StmtExpr *expr) {
  auto done = true;
  for (auto &s : *expr) {
    s = transform(s);
    done &= s->isDone();
  }
  expr->expr = transform(expr->getExpr());
  unify(expr->getType(), expr->getExpr()->getType());
  if (done && expr->getExpr()->isDone())
    expr->setDone();
}

/// Typecheck a list of statements.
void TypecheckVisitor::visit(SuiteStmt *stmt) {
  std::vector<Stmt *> stmts; // for filtering out nullptr statements
  auto done = true;

  std::vector<Stmt *> prepend;
  if (auto b = stmt->getAttribute<BindingsAttribute>(Attr::Bindings)) {
    for (const auto &[n, bd] : sorted_view(b->bindings)) {
      prepend.push_back(N<AssignStmt>(N<IdExpr>(n), nullptr));
      if (bd.count > 0)
        prepend.push_back(N<AssignStmt>(
            N<IdExpr>(fmt::format("{}{}", n, VAR_USED_SUFFIX)), N<BoolExpr>(false)));
    }
    stmt->eraseAttribute(Attr::Bindings);
  }
  if (!prepend.empty())
    stmt->items.insert(stmt->items.begin(), prepend.begin(), prepend.end());
  for (auto *s : *stmt) {
    if (ctx->returnEarly) {
      // If returnEarly is set (e.g., in the function) ignore the rest
      break;
    }
    if (!s)
      continue;
    if (s->isDone()) {
      if (auto it = ctx->stmtEffects.find(s); it != ctx->stmtEffects.end())
        applyStmtEffect(it->second);
      stmts.push_back(s);
      continue;
    }
    TypeContext::StmtNarrowingEffect eff;
    TypeContext::StmtNarrowingEffect *prevEff = ctx->activeStmtEffect;
    ctx->activeStmtEffect = &eff;
    s = transform(s);
    ctx->activeStmtEffect = prevEff;
    if (s) {
      if (prevEff && !eff.empty()) {
        for (const auto &p : eff.killed)
          prevEff->killed.push_back(p);
        for (const auto &f : eff.killedFields)
          prevEff->killedFields.push_back(f);
        prevEff->callsOccurred |= eff.callsOccurred;
        for (const auto &[p, f] : eff.added)
          prevEff->added[p] = f;
      }
      Stmt *effectTarget = nullptr;
      if (!cast<SuiteStmt>(s)) {
        done &= s->isDone();
        stmts.push_back(s);
        if (s->isDone())
          effectTarget = s;
      } else {
        for (auto *ss : *cast<SuiteStmt>(s)) {
          if (ss) {
            done &= ss->isDone();
            stmts.push_back(ss);
            effectTarget = ss;
          }
        }
        if (!s->isDone() || (effectTarget && !effectTarget->isDone()))
          effectTarget = nullptr;
      }
      if (effectTarget && !eff.empty()) {
        auto &stored = ctx->stmtEffects[effectTarget];
        for (const auto &p : eff.killed)
          stored.killed.push_back(p);
        for (const auto &f : eff.killedFields)
          stored.killedFields.push_back(f);
        stored.callsOccurred |= eff.callsOccurred;
        for (const auto &[p, f] : eff.added)
          stored.added[p] = f;
      }
    }
  }
  stmt->items = stmts;
  if (done)
    stmt->setDone();
}

/// Typecheck expression statements.
void TypecheckVisitor::visit(ExprStmt *stmt) {
  stmt->expr = transform(stmt->getExpr());
  if (stmt->getExpr()->isDone())
    stmt->setDone();
}

void TypecheckVisitor::visit(CustomStmt *stmt) {
  if (stmt->getSuite()) {
    auto fn = in(ctx->cache->customBlockStmts, stmt->getKeyword());
    seqassert(fn, "unknown keyword {}", stmt->getKeyword());
    resultStmt = fn->second(this, stmt);
  } else {
    auto fn = in(ctx->cache->customExprStmts, stmt->getKeyword());
    seqassert(fn, "unknown keyword {}", stmt->getKeyword());
    resultStmt = (*fn)(this, stmt);
  }
}

void TypecheckVisitor::visit(CommentStmt *stmt) { stmt->setDone(); }

void TypecheckVisitor::visit(DirectiveStmt *stmt) {
  if (stmt->getKey() == "auto_python") {
    ctx->autoPython = stmt->getValue() == "1";
    compilationWarning(
        fmt::format("directive '{}' = {}", stmt->getKey(), ctx->autoPython),
        stmt->getSrcInfo().file, stmt->getSrcInfo().line, stmt->getSrcInfo().col);
  } else {
    compilationWarning(fmt::format("unknown directive '{}'", stmt->getKey()),
                       stmt->getSrcInfo().file, stmt->getSrcInfo().line,
                       stmt->getSrcInfo().col);
  }
  stmt->setDone();
}

/**************************************************************************************/

/// Select the best method indicated of an object that matches the given argument
/// types. See @c findMatchingMethods for details.
types::FuncType *
TypecheckVisitor::findBestMethod(ClassType *typ, const std::string &member,
                                 const std::vector<types::Type *> &args) {
  std::vector<CallArg> callArgs;
  for (auto &a : args) {
    callArgs.emplace_back("", N<NoneExpr>()); // dummy expression
    callArgs.back().value->setType(a->shared_from_this());
  }
  auto methods = findMethod(typ, member);
  auto m = findMatchingMethods(typ, methods, callArgs);
  return m.empty() ? nullptr : m[0];
}

/// Select the best method indicated of an object that matches the given argument
/// types. See @c findMatchingMethods for details.
types::FuncType *TypecheckVisitor::findBestMethod(ClassType *typ,
                                                  const std::string &member,
                                                  const std::vector<Expr *> &args) {
  std::vector<CallArg> callArgs;
  for (auto &a : args)
    callArgs.emplace_back("", a);
  auto methods = findMethod(typ, member);
  auto m = findMatchingMethods(typ, methods, callArgs);
  return m.empty() ? nullptr : m[0];
}

/// Select the best method indicated of an object that matches the given argument
/// types. See @c findMatchingMethods for details.
types::FuncType *TypecheckVisitor::findBestMethod(
    ClassType *typ, const std::string &member,
    const std::vector<std::pair<std::string, types::Type *>> &args) {
  std::vector<CallArg> callArgs;
  for (auto &[n, a] : args) {
    callArgs.emplace_back(n, N<NoneExpr>()); // dummy expression
    callArgs.back().value->setType(a->shared_from_this());
  }
  auto methods = findMethod(typ, member);
  auto m = findMatchingMethods(typ, methods, callArgs);
  return m.empty() ? nullptr : m[0];
}

/// Types captured by a partial, indexed by AST parameter (including generics).
/// The trailing *args tuple is separate from the fixed captured arguments.
std::vector<Type *> TypecheckVisitor::getPartialArgTypes(FuncType *fn,
                                                         ClassType *part) const {
  std::vector<Type *> result(fn->ast->size(), nullptr);
  if (part) {
    const auto known = part->getPartialMask();
    auto captured = extractClassGeneric(part, 1)->getClass();
    for (size_t i = 0, pi = 0; i < known.size(); ++i)
      if ((*fn->ast)[i].isValue() && (known[i] == ClassType::PartialFlag::Included ||
                                      known[i] == ClassType::PartialFlag::Default))
        result[i] = (*captured)[pi++];
  }
  return result;
}

Expr *TypecheckVisitor::getCallDefault(const Param &parameter) {
  // An unannotated None default participates in optional inference at calls.
  if (cast<NoneExpr>(parameter.getDefault()) && !parameter.getType())
    return transform(N<CallExpr>(N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Optional),
                                                    N<IdExpr>(StdlibTypes::NoneType))));
  return transform(clean_clone(parameter.getDefault()));
}

Type *TypecheckVisitor::getCallArgType(FuncType *fn, size_t parameterIndex,
                                       size_t valueIndex, Type *actual) {
  auto expected = extractFuncArgType(fn, valueIndex);

  // Calls and callable constraints must select the same concrete union member.
  if (auto u = expected->getUnion(); u && u->canRealize()) {
    auto signature = getFunction(fn->getFuncName())->getType();
    // Check if there is a binding for this name to safeguard against cases
    // where specialized arg is being reassigned to another type within union
    auto bindings = fn->ast->getAttribute<BindingsAttribute>(Attr::Bindings);
    auto binding =
        bindings
            ? in(bindings->bindings,
                 getUnmangledName((*fn->ast)[parameterIndex].getNameWithStars().second))
            : nullptr;
    // Handle union specialization
    if (actual->canRealize() && extractFuncArgType(signature, valueIndex)->getUnion() &&
        (!binding || (binding->count == 1 && !binding->isNonlocal)) &&
        !fn->ast->hasAttribute(Attr::LLVM) && !fn->ast->hasAttribute(Attr::C))
      for (auto member : u->getRealizationTypes())
        if (member->unify(actual, nullptr) >= 0)
          return actual;
  }
  return expected;
}

/// Match the same parameter slots as callReorderArguments(), applying the same
/// argument coercions as typecheckCallArgs().
/// Probes avoid transformations/instantiations.
/// preserveUnions is indexed by supplied arguments, not reordered parameters.
int TypecheckVisitor::canCall(FuncType *fn, const std::vector<CallArg> &args,
                              ClassType *part, std::vector<bool> *preserveUnions,
                              Type::Unification *us, bool probing,
                              std::vector<bool> *fixedDictArgs) {
  if (!us)
    return matchCallableImpl(fn, args, nullptr, nullptr, part, preserveUnions, false,
                             fixedDictArgs);
  auto changes = us;
  if (fixedDictArgs)
    fixedDictArgs->assign(args.size(), false);
  auto argumentType = [&](size_t index, Type *expected) -> TypePtr {
    auto *argument = args[index].getExpr();
    if (cast<DictExpr>(argument)) {
      auto *argExpected = argument->getExpectedType();
      auto *literalType = argExpected ? argExpected : expected;
      bool fixed = literalType && literalType->is(StdlibTypes::FixedDict);
      if (fixedDictArgs)
        (*fixedDictArgs)[index] = fixed;
      return instantiateType(
          getStdLibType(fixed ? StdlibTypes::FixedDict : StdlibTypes::Dict));
    }
    return argument->getType()->shared_from_this();
  };
  if (preserveUnions)
    preserveUnions->assign(args.size(), false);
  auto captured = getPartialArgTypes(fn, part);
  const auto known = part ? part->getPartialMask() : "";
  const auto &niGenerics = fn->ast->getNonInferrableGenerics();
  return reorderNamedArgs(
      fn, args,
      [&](int star, int kwstar, const CallArgSlots &slots, bool partial) {
        return withClassGenerics(
            fn,
            [&]() {
              int providedGenerics = 0;
              std::vector<TypePtr> replacements;
              auto wrap = [&](Type *actual, Type *expected) -> TypePtr {
                auto [done, wrapped, conversion] = canWrapExpr(actual, expected, fn);
                if (!conversion && !expected->getStaticKind())
                  // special case: @no_argument_wrap prevents needed static wrapping
                  wrapped = getUnderlyingStaticType(actual)->shared_from_this();
                if (!wrapped)
                  wrapped = actual->shared_from_this();
                if (wrapped->unify(expected, changes) < 0)
                  return nullptr;
                return expected->getClass() ? expected->shared_from_this() : wrapped;
              };
              for (size_t si = 0, vi = 0, gi = 0; si < slots.size(); ++si) {
                const auto &param = (*fn->ast)[si];
                if (param.isGeneric()) {
                  auto expected = extractFuncGeneric(fn, gi++);
                  if (!slots[si].empty()) {
                    auto value = args[slots[si][0]].getExpr();
                    if ((!expected->getStaticKind() && !isTypeExpr(value)) ||
                        (expected->getStaticKind() &&
                         !value->getType()->getStaticKind()))
                      return -1;
                    if (extractType(value)->unify(expected, changes) < 0)
                      return -1;
                    ++providedGenerics;
                  } else if (!partial && expected->getUnbound() &&
                             in(niGenerics, param.getName()) && !param.getDefault()) {
                    return -1;
                  }
                  continue;
                }
                auto expected = extractFuncArgType(fn, vi++);
                TypePtr actual;
                if (si == star || si == kwstar) {
                  std::vector<Type *> values;
                  std::vector<std::string> names;
                  std::unordered_set<std::string> supplied;
                  for (auto index : slots[si])
                    supplied.insert(args[index].name);
                  if (part && si == star) {
                    auto tuple = extractClassGeneric(part, 1)->getClass();
                    for (const auto &g :
                         tuple->generics.back().type->getClass()->generics)
                      values.push_back(g.getType());
                  } else if (part && si == kwstar) {
                    auto kwargs = extractClassGeneric(part, 2);
                    const auto &keys =
                        ctx->cache->generatedTupleNames[getIntLiteral(kwargs)];
                    auto tuple = extractClassGeneric(kwargs, 1)->getClass();
                    for (size_t i = 0; i < keys.size(); ++i)
                      if (!in(supplied, keys[i])) {
                        names.push_back(keys[i]);
                        values.push_back((*tuple)[i]);
                      }
                  }
                  const bool literalTuple = si == star && isLiteralTupleParam(param);
                  auto ann = param.getType() && !literalTuple
                                 ? extractType(transform(clone(param.getType())))
                                 : nullptr;
                  std::vector<TypePtr> literalTypes;
                  for (auto index : slots[si]) {
                    literalTypes.push_back(argumentType(index, ann));
                    values.push_back(literalTypes.back().get());
                    if (si == kwstar)
                      names.push_back(args[index].name);
                  }
                  // Typed variadics coerce each element before building their tuple.
                  std::vector<TypePtr> wrapped;
                  if (ann) {
                    for (auto &value : values) {
                      auto converted = wrap(value, ann);
                      if (!converted)
                        return -1;
                      value = converted.get();
                      wrapped.push_back(converted);
                    }
                  }
                  actual = literalTuple
                               ? makeLiteralTupleType(values)
                               : instantiateType(generateTuple(values.size()), values);
                  if (si == kwstar) {
                    auto id = std::make_shared<IntStaticType>(ctx->cache,
                                                              generateKwId(names));
                    actual = instantiateType(getStdLibType(StdlibTypes::FixedDict),
                                             {id.get(), actual.get()});
                  }
                } else if (!slots[si].empty()) {
                  const auto index = slots[si][0];
                  actual = argumentType(index, expected);
                  if (preserveUnions && actual->getUnion() && expected->getUnion() &&
                      actual->unify(expected, nullptr) >= 0)
                    (*preserveUnions)[index] = true;
                } else if (captured[si]) {
                  actual = captured[si]->shared_from_this();
                } else if (!probing && param.getDefault()) {
                  actual = getCallDefault(param)->getType()->shared_from_this();
                } else if (!probing && startswith(param.getName(), "$")) {
                  actual =
                      transform(N<IdExpr>(getUnmangledName(param.getName()).substr(1)))
                          ->getType()
                          ->shared_from_this();
                }
                if (!actual)
                  continue;
                auto selected = getCallArgType(fn, si, vi - 1,
                                               getUnderlyingStaticType(actual.get()));
                if (!wrap(actual.get(), selected))
                  return -1;
                if (!probing && selected != expected) {
                  // The signature is private; preserve the call's union specialization.
                  if (replacements.empty())
                    replacements.resize(fn->size(), nullptr);
                  replacements[vi - 1] = selected->shared_from_this();
                  if (!fn->ast->getReturn() && fn->getRetType()->canRealize())
                    fn->generics[1].type = instantiateType(
                        getFunction(fn->getFuncName())->getType()->getRetType());
                }
              }
              if (!replacements.empty())
                fn->replaceArgTypes(replacements);
              // Defaults are applied after argument inference, just as at real calls.
              if (!probing && !partial)
                for (size_t si = 0, gi = 0; si < slots.size(); ++si)
                  if ((*fn->ast)[si].isGeneric()) {
                    auto expected = extractFuncGeneric(fn, gi++);
                    if (expected->getUnbound() && (*fn->ast)[si].getDefault())
                      if (extractType(
                              transform(clean_clone((*fn->ast)[si].getDefault())))
                              ->unify(expected, changes) < 0)
                        return -1;
                  }
              return int(providedGenerics == fn->funcGenerics.size());
            },
            true);
      },
      {}, known);
}

/// Shared entry for CallableTrait, Callable adapters, and static call probes.
int TypecheckVisitor::matchCallable(Type *type, const std::vector<CallArg> &args,
                                    Type *returnType, Type::Unification *us,
                                    ClassType *captured,
                                    std::vector<bool> *preserveUnions) {
  return matchCallableImpl(type, args, returnType, us, captured, preserveUnions, false);
}

int TypecheckVisitor::matchCallableImpl(Type *type, const std::vector<CallArg> &args,
                                        Type *returnType, Type::Unification *us,
                                        ClassType *captured,
                                        std::vector<bool> *preserveUnions,
                                        bool instantiated,
                                        std::vector<bool> *fixedLiterals) {
  // Nested CallableTrait::unify calls carry the journal, but no matching options.
  // Keep their probe mode here, without adding state to Unification or the context.
  static thread_local llvm::SmallVector<Type::Unification *, 8> probes;
  Type::Unification probe;
  auto changes = us ? us : &probe;
  if (!us)
    probes.push_back(changes);
  const bool probing =
      !us || std::find(probes.begin(), probes.end(), changes) != probes.end();
  auto match = [&]() -> int {
    auto cls = type->getClass();
    if (!cls || (!cls->is(StdlibTypes::Function) && !cls->getPartial() &&
                 !cls->is(StdlibTypes::TypeWrap)))
      return -1;
    TypePtr function;
    auto part = captured ? captured : cls->getPartial();
    if (auto partial = cls->getPartial()) {
      auto generic = partial->getPartialFunc()->generalize(0);
      function = instantiateType(generic.get());
    } else if (cls->is(StdlibTypes::TypeWrap)) {
      auto methods = findMethod(cls, "__call_no_self__");
      if (methods.empty())
        return -1;
      function = instantiateType(methods.front(), cls);
    } else if (cls->getFunc()) {
      // Overload candidates are already private instantiations with receiver
      // generics bound. The probe journal still undoes any argument bindings.
      function = instantiated ? cls->shared_from_this() : instantiateType(cls);
    }
    if (function) {
      auto fn = function->getFunc();
      auto score =
          canCall(fn, args, part, preserveUnions, changes, probing, fixedLiterals);
      if (score < 0)
        return -1;
      if (!probing && returnType && fn->canRealize()) {
        auto realized = realize(fn);
        if (!realized ||
            fn->getRetType()->unify(realized->getFunc()->getRetType(), changes) < 0)
          return -1;
      }
      return !returnType || returnType->unify(fn->getRetType(), changes) >= 0 ? score
                                                                              : -1;
    }
    // Function pointers have a fixed ABI and no AST parameters/defaults to reorder.
    auto parameters = extractClassGeneric(cls)->getClass();
    if (parameters->size() != args.size())
      return -1;
    for (size_t i = 0; i < args.size(); ++i)
      if (!args[i].name.empty() ||
          args[i].getExpr()->getType()->unify((*parameters)[i], changes) < 0)
        return -1;
    return !returnType || returnType->unify(extractClassGeneric(cls, 1), changes) >= 0
               ? 1
               : -1;
  };
  auto undo = [&]() {
    if (!us) {
      probes.pop_back();
      probe.undo();
    }
  };
  int score;
  try {
    score = match();
  } catch (...) {
    undo();
    throw;
  }
  undo();
  return score;
}

/// Select the best method among the provided methods given the list of arguments.
/// See @c reorderNamedArgs for details.
std::vector<types::FuncType *> TypecheckVisitor::findMatchingMethods(
    types::ClassType *typ, const std::vector<types::FuncType *> &methods,
    const std::vector<CallArg> &args, types::ClassType *part) {
  // Pick the last method that accepts the given arguments.
  std::vector<types::FuncType *> results;
  const bool pendingLiterals = std::ranges::any_of(args, [](const auto &argument) {
    return cast<DictExpr>(argument.getExpr()) != nullptr;
  });
  std::vector<bool> fixed(pendingLiterals ? args.size() : 0, true);
  for (const auto &mi : methods) {
    if (!mi)
      continue; // avoid overloads that have not been seen yet
    // Captured/partial arguments need the full reorder path. Other calls can
    // reject impossible shapes before allocating a type
    if (!part && !(typ && typ->getPartial()) && !acceptsCallShape(mi, args))
      continue;
    auto method = instantiateType(mi, typ);
    std::vector<bool> candidateFixed;
    int score = matchCallableImpl(method.get(), args, nullptr, nullptr, part, nullptr,
                                  true, pendingLiterals ? &candidateFixed : nullptr);
    if (score != -1) {
      results.push_back(mi);
      for (size_t i = 0; i < fixed.size(); ++i)
        fixed[i] = fixed[i] && i < candidateFixed.size() && candidateFixed[i];
    }
  }
  // Ordinary dict interpretation wins if any viable overload accepts it.
  // Keep only the representation hint; parameter binding does the expansion.
  for (size_t i = 0; i < args.size(); ++i)
    if (auto *literal = cast<DictExpr>(args[i].getExpr());
        literal && (results.size() != 1 || fixed[i]))
      literal->setExpectedType(getStdLibType(
          !results.empty() && fixed[i] ? StdlibTypes::FixedDict : StdlibTypes::Dict));
  return results;
}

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
      (expectedClass->is(StdlibTypes::Tuple) || expectedClass->is(StdlibTypes::NTuple))) {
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

  else if (expectedClass && !expectedClass->is(StdlibTypes::Any) && exprClass &&
           exprClass->is(StdlibTypes::Any)) {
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
           !exprClass->is(expectedClass->name) && !isEllipsis) {
    // Select proper overload for type
    auto *method =
        findBestMethod(exprClass, "__iter__", std::vector<Type *>{exprClass});
    if (!method)
      return {false, nullptr, nullptr};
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
    auto [_, tp, fnp] =
        canWrapExpr(exprClass, expectedUnwrap, callee, allowUnwrap, isEllipsis);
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
    auto [_, tp, fnp] =
        canWrapExpr(exprUnwrap, expectedClass, callee, allowUnwrap, isEllipsis);
    type = instantiateType(tp ? tp.get() : extractClassGeneric(exprClass));
    fn = [this, fnp](Expr *expr) -> Expr * {
      return N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), fnp ? fnp(expr) : expr);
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
    auto expectedArgs = extractClassGeneric(expectedClass)->getClass();
    std::vector<CallArg> callArgs;
    for (const auto &argument : expectedArgs->generics) {
      auto value = N<NoneExpr>();
      value->setType(argument.type);
      callArgs.emplace_back(value);
    }
    if (matchCallable(exprClass, callArgs, extractClassGeneric(expectedClass, 1)) < 0)
      return {false, nullptr, nullptr};

    type = expectedType->shared_from_this();
    fn = [this, type, callArgs](Expr *expr) -> Expr * {
      auto exprClass = expr->getType()->getClass();
      auto expectedClass = type->getClass();
      auto expectedArgs = extractClassGeneric(expectedClass)->getClass();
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
        type = t->shared_from_this();
        fn = [this, type](Expr *expr) -> Expr * {
          return N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_new"), expr,
                             N<IdExpr>(type->realizedName()));
        };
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

  auto canUnionAccept = [&](ClassType *src, ClassType *dstUnion) -> bool {
    if (!dstUnion || !dstUnion->getUnion() || !dstUnion->canRealize())
      return false;
    auto acceptsOne = [&](ClassType *s) -> bool {
      for (auto *m : dstUnion->getUnion()->getRealizationTypes()) {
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
  };
  auto isSafeCovariantWidening = [&](ClassType *src, ClassType *dst) -> bool {
    if (!src || !dst)
      return false;
    // T -> Any or Optional[T}]
    if (dst->is(StdlibTypes::Optional) || dst->is(StdlibTypes::Any))
      return true;
    // T -> Union[..., T, ...]
    if (dst->getUnion())
      return canUnionAccept(src, dst);
    // Depth checking will do further checks
    if (src->is(StdlibTypes::Tuple) && dst->is(StdlibTypes::Tuple))
      return true;
    // Depth checking will do further checks
    if (getClass(src)->hasRTTI() && getClass(dst)->hasRTTI())
      return true;
    return false;
  };

  if (!fn && exprClass && expectedClass && exprClass->is(StdlibTypes::Optional) &&
      expectedClass->is(StdlibTypes::Optional) &&
      exprClass->unify(expectedClass, nullptr) < 0) {
    // Optional[Derived] -> Optional[Base]
    auto *srcInner = extractClassGeneric(exprClass)->getClass();
    auto *dstInner = extractClassGeneric(expectedClass)->getClass();
    if (srcInner && dstInner && srcInner->unify(dstInner, nullptr) < 0 &&
        isSafeCovariantWidening(srcInner, dstInner)) {
      auto [cw, nt, innerFn] =
          canWrapExpr(srcInner, dstInner, callee, /*allowUnwrap*/ false, false);
      if (cw && nt && innerFn && nt->unify(dstInner, nullptr) >= 0) {
        type = expectedClass->shared_from_this();
        auto dstPayload = dstInner->shared_from_this();
        fn = [this, type, dstPayload, innerFn](Expr *expr) -> Expr * {
          Stmt *bind = nullptr;
          Expr *base = expr;
          if (hasSideEffect(expr)) {
            auto tmp = getTemporaryVar("opt");
            bind = N<AssignStmt>(N<IdExpr>(tmp), expr);
            base = N<IdExpr>(tmp);
          }
          Expr *hasCall = N<CallExpr>(
              N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__has__")),
              clone(base));
          Expr *valCall = N<CallExpr>(
              N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__val__")),
              clone(base));
          Expr *present =
              N<CallExpr>(N<IdExpr>(StdlibTypes::Optional), innerFn(valCall));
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
      }
    }
  }

  if (!fn && exprClass && expectedClass && exprClass->is(StdlibTypes::Tuple) &&
      expectedClass->is(StdlibTypes::Tuple) && !exprClass->generics.empty() &&
      exprClass->generics.size() == expectedClass->generics.size() &&
      exprClass->unify(expectedClass, nullptr) < 0) {
    // Tuple depth subtyping
    size_t n = exprClass->generics.size();
    std::vector<std::function<Expr *(Expr *)>> elemFns(n, nullptr);
    std::vector<TypePtr> elemExpected(n, nullptr);
    bool ok = true, anyWrapped = false;
    for (size_t i = 0; i < n; i++) {
      auto *srcElem = extractClassGeneric(exprClass, i)->getClass();
      auto *dstElem = extractClassGeneric(expectedClass, i)->getClass();
      if (!srcElem || !dstElem) {
        ok = false;
        break;
      }
      elemExpected[i] = dstElem->shared_from_this();
      if (srcElem->unify(dstElem, nullptr) >= 0)
        continue;
      if (!isSafeCovariantWidening(srcElem, dstElem)) {
        ok = false;
        break;
      }
      auto [cw, nt, efn] =
          canWrapExpr(srcElem, dstElem, callee, /*allowUnwrap*/ false, false);
      if (!cw || !nt || !efn || nt->unify(dstElem, nullptr) < 0) {
        ok = false;
        break;
      }
      elemFns[i] = std::move(efn);
      anyWrapped = true;
    }
    if (ok && anyWrapped) {
      type = expectedClass->shared_from_this();
      fn = [this, elemFns, elemExpected, n](Expr *expr) -> Expr * {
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
    }
  }

  return {true, type, fn};
}

/// Unpack a Tuple or KwTuple expression into (name, type) vector.
/// Name is empty when handling Tuple; otherwise it matches names of KwTuple.
std::shared_ptr<std::vector<std::pair<std::string, types::Type *>>>
TypecheckVisitor::unpackTupleTypes(const Expr *expr) {
  auto ret = std::make_shared<std::vector<std::pair<std::string, types::Type *>>>();
  if (auto tup = cast<TupleExpr>(expr->getOrigExpr())) {
    for (auto &a : *tup) {
      a = transform(a);
      if (!a->getClassType())
        return nullptr;
      ret->emplace_back("", a->getType());
    }
  } else if (cast<CallExpr>(expr->getOrigExpr())) {
    auto val = extractClassType(expr->getType());
    if (!val || !val->is(StdlibTypes::FixedDict) ||
        !extractClassGeneric(val, 1)->getClass() ||
        !extractClassGeneric(val)->canRealize())
      return nullptr;
    auto id = getIntLiteral(val);
    seqassert(id >= 0 && id < ctx->cache->generatedTupleNames.size(), "bad id: {}", id);
    auto names = ctx->cache->generatedTupleNames[id];
    auto types = extractClassGeneric(val, 1)->getClass();
    seqassert(startswith(types->name, StdlibTypes::Tuple), "bad FixedDict argument");
    for (size_t i = 0; i < types->generics.size(); i++) {
      if (!extractClassGeneric(types, i))
        return nullptr;
      ret->emplace_back(names[i], extractClassGeneric(types, i));
    }
  } else {
    return nullptr;
  }
  return ret;
}

bool TypecheckVisitor::isLiteralTupleParam(const Param &parameter) const {
  auto *annotation = parameter.getType();
  if (!annotation || !annotation->getType() ||
      parameter.getNameWithStars().first != 1)
    return false;
  return extractType(annotation)->is(StdlibTypes::LiteralTuple);
}

TypePtr TypecheckVisitor::makeLiteralTupleType(const std::vector<Type *> &elements,
                                               ClassType *storage) {
  auto inferred =
      storage ? nullptr : instantiateType(generateTuple(elements.size()), elements);
  auto pack = std::make_shared<ClassType>(storage ? storage : inferred->getClass());
  pack->literalTuple = true;
  for (size_t i = 0; i < elements.size(); ++i) {
    if (auto *literal = elements[i]->getStatic()) {
      pack->generics[i].type = literal->shared_from_this();
      pack->generics[i].staticKind = literal->getStaticKind();
    }
  }
  return pack;
}

TypePtr TypecheckVisitor::getTupleStorageType(ClassType *tuple) const {
  auto storage = std::make_shared<ClassType>(tuple);
  storage->literalTuple = false;
  for (auto &element : storage->generics) {
    element.type = getUnderlyingStaticType(element.getType())->shared_from_this();
    element.staticKind = LiteralKind::Runtime;
  }
  return storage;
}

Expr *TypecheckVisitor::castTupleRepresentation(Expr *value, Type *target) {
  auto *annotation = N<IdExpr>(target->realizedName());
  annotation->setType(instantiateTypeVar(target));
  annotation->setDone();
  return N<CallExpr>(
      N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_force_value_cast")), value,
      annotation);
}

std::vector<TypecheckVisitor::RecordField>
TypecheckVisitor::getRecordFields(types::ClassType *type) const {
  std::vector<RecordField> fields;
  if (type->is(StdlibTypes::FixedDict)) {
    auto id = getIntLiteral(type);
    seqassert(id >= 0 && id < ctx->cache->generatedTupleNames.size(), "bad id: {}", id);
    const auto &names = ctx->cache->generatedTupleNames[id];
    for (size_t index = 0; index < names.size(); ++index)
      fields.push_back({names[index], {"_values", fmt::format("item{}", index + 1)}});
  } else {
    for (const auto &field : getClassFields(type))
      fields.push_back({field.name, {field.name}});
  }
  return fields;
}

Expr *TypecheckVisitor::getRecordField(Expr *expr, const RecordField &field) {
  for (const auto &member : field.path)
    expr = N<DotExpr>(expr, member);
  return expr;
}

std::vector<std::pair<std::string, Expr *>>
TypecheckVisitor::extractRecord(Expr *expr) {
  std::vector<std::pair<std::string, Expr *>> ret;
  for (const auto &field : getRecordFields(expr->getClassType()))
    ret.emplace_back(field.name, getRecordField(expr, field));
  return ret;
}

std::vector<Cache::Class::ClassField>
TypecheckVisitor::getClassFields(types::ClassType *t) const {
  // Tuple has MAX_TUPLE fields; copy only the requested prefix, not the whole table.
  const auto &f = getClass(t->name)->fields;
  if (t->is(StdlibTypes::Tuple))
    return std::vector<Cache::Class::ClassField>(f.begin(),
                                                 f.begin() + t->generics.size());
  return f;
}

std::vector<types::TypePtr>
TypecheckVisitor::getClassFieldTypes(types::ClassType *cls) {
  return withClassGenerics(cls, [&]() {
    std::vector<types::TypePtr> result;
    for (auto &field : getClassFields(cls)) {
      auto ftyp = instantiateClassField(field, cls);
      if (!ftyp->canRealize() && field.typeExpr) {
        auto t = extractType(transform(clean_clone(field.typeExpr)));
        unify(ftyp.get(), t);
      }
      result.push_back(ftyp);
    }
    return result;
  });
}

types::TypePtr
TypecheckVisitor::instantiateClassField(const Cache::Class::ClassField &field,
                                        types::ClassType *cls) {
  if (field.type) {
    auto type = instantiateType(field.getType(), cls);
    if (cls->literalTuple)
      return getUnderlyingStaticType(type.get())->shared_from_this();
    return type;
  }
  // Auto-deduced fields
  if (cls->canRealize())
    if (auto *r = in(getClass(cls)->realizations, cls->ClassType::realizedName()))
      for (const auto &[name, type] : (*r)->fields)
        if (name == field.name)
          return type;
  return instantiateUnbound();
}

types::Type *TypecheckVisitor::extractType(types::Type *t) const {
  while (t && t->is(StdlibTypes::Type) && !isMetaclassType(t))
    t = extractClassGeneric(t);
  return t;
}

types::Type *TypecheckVisitor::extractType(Expr *e) const {
  if (isId(e, StdlibTypes::Type))
    return e->getType();
  if (auto i = cast<InstantiateExpr>(e))
    if (isId(i->getExpr(), StdlibTypes::Type))
      // The expression for type[T] has type[type[T]], but the annotation
      // describes values of type[T]. Strip the outer wrapper.
      return extractClassGeneric(e->getType());
  return extractType(e->getType());
}

types::Type *TypecheckVisitor::extractType(const std::string &s) const {
  auto c = ctx->forceFind(s);
  return (s == StdlibTypes::Type) ? c->getType() : extractType(c->getType());
}

types::ClassType *TypecheckVisitor::extractClassType(Expr *e) const {
  auto t = extractType(e);
  return t->getClass();
}

types::ClassType *TypecheckVisitor::extractClassType(types::Type *t) const {
  return extractType(t)->getClass();
}

types::ClassType *TypecheckVisitor::extractClassType(const std::string &s) const {
  return extractType(s)->getClass();
}

bool TypecheckVisitor::isUnbound(types::Type *t) { return t->getUnbound() != nullptr; }

bool TypecheckVisitor::isUnbound(const Expr *e) { return isUnbound(e->getType()); }

bool TypecheckVisitor::hasOverloads(const std::string &root) const {
  auto i = in(ctx->cache->overloads, root);
  return i && i->size() > 1;
}

std::vector<std::string> TypecheckVisitor::getOverloads(const std::string &root) const {
  auto i = in(ctx->cache->overloads, root);
  seqassert(i, "bad root");
  return *i;
}

std::string TypecheckVisitor::getUnmangledName(const std::string &s) const {
  return getUnmangledNameRef(s);
}

const std::string &TypecheckVisitor::getUnmangledNameRef(const std::string &s) const {
  auto found = ctx->cache->reverseIdentifierLookup.find(s);
  return found == ctx->cache->reverseIdentifierLookup.end() ? s : found->second;
}

std::string TypecheckVisitor::getUserFacingName(const std::string &s) const {
  auto n = getUnmangledName(s);
  if (startswith(n, "$"))
    n = n.substr(1);
  return n;
}

Cache::Class *TypecheckVisitor::getClass(const std::string &t) const {
  return in(ctx->cache->classes, t);
}

Cache::Class *TypecheckVisitor::getClass(types::Type *t) const {
  Cache::Class *cp = nullptr;
  if (t) {
    if (auto c = t->getClass())
      cp = getClass(c->name);
  }
  seqassert(cp, "bad class");
  return cp;
}

Cache::Function *TypecheckVisitor::getFunction(const std::string &n) const {
  auto i = in(ctx->cache->functions, n);
  return i;
}

Cache::Function *TypecheckVisitor::getFunction(types::Type *t) const {
  seqassert(t->getFunc(), "bad function");
  return getFunction(t->getFunc()->getFuncName());
}

Cache::Class::ClassRealization *
TypecheckVisitor::getClassRealization(types::Type *t) const {
  seqassert(t->canRealize(), "bad class");
  auto i = in(getClass(t)->realizations, t->getClass()->realizedName());
  seqassert(i, "bad class realization: {}", t->debugString(2));
  return i->get();
}

std::string TypecheckVisitor::getRootName(const types::FuncType *t) const {
  auto i = in(ctx->cache->functions, t->getFuncName());
  seqassert(i && !i->rootName.empty(), "bad function");
  return i->rootName;
}

bool TypecheckVisitor::isTypeExpr(const Expr *e) {
  return e && e->getType() && e->getType()->is(StdlibTypes::Type);
}

bool TypecheckVisitor::isFunctionExpr(const Expr *e, const std::string &fnName) {
  bool isF = e && e->getType() && e->getType()->getFunc();
  if (!fnName.empty())
    return isF && e->getType()->getFunc()->getFuncName() == fnName;
  return isF;
}

Cache::Module *TypecheckVisitor::getImport(const std::string &s) const {
  auto i = in(ctx->cache->imports, s);
  seqassert(i, "bad import");
  return i;
}

bool TypecheckVisitor::isDispatch(const std::string &s) {
  return endswith(s, FN_DISPATCH_SUFFIX);
}

bool TypecheckVisitor::isDispatch(const FunctionStmt *ast) {
  return ast && isDispatch(ast->name);
}

bool TypecheckVisitor::isDispatch(types::Type *f) {
  return f->getFunc() && isDispatch(f->getFunc()->ast);
}

bool TypecheckVisitor::isHeterogenous(types::Type *type) {
  if (!type->getClass() || !type->getClass()->isRecord())
    return false;
  std::vector<TypePtr> fs;
  if (type->is(StdlibTypes::Tuple) && !type->getClass()->literalTuple) {
    for (auto &g : type->getClass()->generics)
      fs.push_back(g.getType()->shared_from_this());
  } else {
    fs = getClassFieldTypes(type->getClass());
  }
  if (fs.size() > 1) {
    std::string first = fs[0]->realizedName();
    for (int i = 1; i < fs.size(); i++)
      if (fs[i]->realizedName() != first)
        return true;
  }
  return false;
}

llvm::SmallVector<std::string_view, 8>
TypecheckVisitor::addClassGenerics(types::ClassType *typ, bool func, bool onlyMangled,
                                   bool instantiate) {
  llvm::SmallVector<std::string_view, 8> added;
  auto addGen = [&](const types::ClassType::Generic &g) {
    auto t = g.type;
    if (instantiate) {
      if (auto l = t->getLink())
        if (l->kind == types::LinkType::Generic) {
          auto lx = std::make_shared<types::LinkType>(*l);
          lx->kind = types::LinkType::Unbound;
          t = lx;
        }
    }
    seqassert(!g.staticKind || t->getStaticKind(), "{} not a static: {}", g.name,
              *(g.type));
    if (!g.staticKind && (!t->is(StdlibTypes::Type) || isMetaclassType(t.get())))
      t = instantiateTypeVar(t.get());
    const auto &n = onlyMangled ? g.name.str() : getUnmangledNameRef(g.name.str());
    auto v = ctx->addType(n, g.name, t);
    added.push_back(n);
    if (n != g.name)
      added.push_back(g.name.str());
    v->generic = true;
  };

  if (func && typ->getFunc()) {
    auto tf = typ->getFunc();
    for (auto parent = tf->funcParent; parent;) {
      if (auto f = parent->getFunc()) {
        // Add parent function generics
        for (auto &g : f->funcGenerics)
          addGen(g);
        parent = f->funcParent;
      } else {
        // Add parent class generics
        seqassert(parent->getClass(), "not a class: {}", *parent);
        for (auto &g : parent->getClass()->generics)
          addGen(g);
        break;
      }
    }
    for (auto &g : tf->funcGenerics)
      addGen(g);
  } else {
    for (auto &g : typ->generics)
      addGen(g);
  }
  return added;
}

types::TypePtr TypecheckVisitor::instantiateTypeVar(types::Type *t) {
  // A local variable named "type" must not replace the standard type constructor.
  return instantiateType(getStdLibType(StdlibTypes::Type), {t});
}

void TypecheckVisitor::registerGlobal(const std::string &name) const {
  if (!in(ctx->cache->globals, name)) {
    ctx->cache->globals[name] = nullptr;
  }
}

types::ClassType *TypecheckVisitor::getStdLibType(const std::string &type) const {
  auto core = ctx->cache->typeCtx->Context<TypecheckItem>::find(type);
  auto t = (core ? core : getImport(STDLIB_IMPORT)->ctx->forceFind(type))->getType();
  if (type == StdlibTypes::Type)
    return t->getClass();
  return extractClassType(t);
}

/// Create the concrete type metaclass without the type[T] wrapper's generic.
std::shared_ptr<types::ClassType> TypecheckVisitor::getMetaclassType() const {
  auto metaclass = std::make_shared<ClassType>(getStdLibType(StdlibTypes::Type));
  metaclass->generics.clear();
  return metaclass;
}

/// Identify the concrete, zero-argument type metaclass.
bool TypecheckVisitor::isMetaclassType(types::Type *type) {
  return type && type->is(StdlibTypes::Type) && type->getClass()->generics.empty();
}

types::Type *TypecheckVisitor::extractClassGeneric(types::Type *t, size_t idx) const {
  seqassert(t->getClass() && idx < t->getClass()->generics.size(), "bad class");
  return t->getClass()->generics[idx].type.get();
}

types::Type *TypecheckVisitor::extractFuncGeneric(types::Type *t, size_t idx) const {
  seqassert(t->getFunc() && idx < t->getFunc()->funcGenerics.size(), "bad function");
  return t->getFunc()->funcGenerics[idx].type.get();
}

types::Type *TypecheckVisitor::extractFuncArgType(types::Type *t, size_t idx) const {
  seqassert(t->getFunc(), "bad function");
  return extractClassGeneric(extractClassGeneric(t), idx);
}

std::string TypecheckVisitor::getClassMethod(types::Type *typ,
                                             const std::string &member) const {
  if (auto cls = getClass(typ)) {
    if (auto t = in(cls->methods, member))
      return *t;
  }
  seqassertn(false, "cannot find '{}' in '{}'", member, *typ);
  return "";
}

std::string TypecheckVisitor::getTemporaryVar(const std::string &s) const {
  return ctx->cache->getTemporaryVar(s);
}

std::string TypecheckVisitor::getStrLiteral(types::Type *t, size_t pos) const {
  seqassert(t && t->getClass(), "not a class");
  if (t->getStrStatic())
    return t->getStrStatic()->value;
  auto ct = extractClassGeneric(t, pos);
  seqassert(ct->canRealize() && ct->getStrStatic(), "not a string literal");
  return ct->getStrStatic()->value;
}

int64_t TypecheckVisitor::getIntLiteral(types::Type *t, size_t pos) const {
  seqassert(t && t->getClass(), "not a class");
  if (t->getIntStatic())
    return t->getIntStatic()->value;
  auto ct = extractClassGeneric(t, pos);
  seqassert(ct->canRealize() && ct->getIntStatic(), "not a int literal");
  return ct->getIntStatic()->value;
}

bool TypecheckVisitor::getBoolLiteral(types::Type *t, size_t pos) const {
  seqassert(t && t->getClass(), "not a class");
  if (t->getBoolStatic())
    return t->getBoolStatic()->value;
  auto ct = extractClassGeneric(t, pos);
  seqassert(ct->canRealize() && ct->getBoolStatic(), "not a bool literal");
  return ct->getBoolStatic()->value;
}

Expr *TypecheckVisitor::getParamType(Type *t) {
  if (!t)
    return nullptr;
  if (t->is(StdlibTypes::Type)) {
    return N<IdExpr>(StdlibTypes::Type);
  } else if (auto st = t->getStaticKind()) {
    return N<IdExpr>(Type::stringFromLiteral(st));
  } else {
    return nullptr;
  }
}

bool TypecheckVisitor::hasSideEffect(Expr *e) {
  return !match(e, MOr(M<IdExpr>(), M<DotExpr>(M<IdExpr>(), M_), M<InstantiateExpr>(),
                       M<BoolExpr>(), M<IntExpr>(), M<StringExpr>(), M<NoneExpr>(),
                       M<FloatExpr>(), M<EllipsisExpr>(), M<YieldExpr>()));
}

Expr *TypecheckVisitor::getHeadExpr(Expr *e) {
  while (auto se = cast<StmtExpr>(e))
    e = se->getExpr();
  return e;
}

bool TypecheckVisitor::isImportFn(const std::string &s) {
  return startswith(s, "%_import_");
}

int64_t TypecheckVisitor::getTime() const { return ctx->time; }

types::Type *TypecheckVisitor::getUnderlyingStaticType(types::Type *t) const {
  if (t->getStatic()) {
    return t->getStatic()->getNonStaticType();
  } else if (auto c = t->getStaticKind()) {
    return getStdLibType(
        Type::stringFromLiteral(c).substr(StdlibTypes::Literal.size()));
  }
  return t;
}

types::TypePtr TypecheckVisitor::getSelfType(types::Type *t) const {
  if (auto *receiver = getUnderlyingStaticType(t)->getClass()) {
    // python_pybridge: Function methods take a runtime function pointer. Binding
    // Self to a compile-time FuncType would erase their self argument from CIR.
    // TODO: why?!
    if (receiver->getFunc())
      return std::make_shared<ClassType>(receiver);
    if (receiver->literalTuple)
      return getTupleStorageType(receiver);
    return receiver->shared_from_this();
  }
  return nullptr;
}

std::shared_ptr<types::LinkType>
TypecheckVisitor::instantiateUnbound(const SrcInfo &srcInfo, int level) const {
  auto typ = std::make_shared<types::LinkType>(
      ctx->cache, types::LinkType::Unbound, ctx->cache->unboundCount++, level, nullptr);
  typ->setSrcInfo(srcInfo);
  return typ;
}

std::shared_ptr<types::LinkType>
TypecheckVisitor::instantiateUnbound(const SrcInfo &srcInfo) const {
  return instantiateUnbound(srcInfo, ctx->typecheckLevel);
}

std::shared_ptr<types::LinkType> TypecheckVisitor::instantiateUnbound() const {
  return instantiateUnbound(getSrcInfo(), ctx->typecheckLevel);
}

types::TypePtr TypecheckVisitor::instantiateType(const SrcInfo &srcInfo,
                                                 types::Type *type,
                                                 types::ClassType *generics) const {
  seqassert(type, "type is null");
  types::InstantiationCache genericCache;
  if (generics) {
    generics = getUnderlyingStaticType(generics)->getClass();
    auto bindGenerics = [&](ClassType *scope) {
      for (const auto &g : scope->generics)
        if (g.type &&
            !(g.type->getLink() && g.type->getLink()->kind == LinkType::Generic))
          genericCache[g.id] = g.type;
    };
    bindGenerics(generics);
    if (auto *function = type->getFunc()) {
      // The method belongs to its defining class, not the type's class.
      // If they are different, check if the parent type has any generics
      // that should be added.
      auto *parent = function->getParentType();
      while (parent && parent->getFunc())
        parent = parent->getFunc()->getParentType();
      if (auto *enclosing = parent ? parent->getClass() : nullptr;
          enclosing && !enclosing->generics.empty() &&
          enclosing->name != generics->name)
        if (auto *receiver = getClass(generics->name))
          for (const auto &base : receiver->mro)
            if (base->name == enclosing->name) {
              auto specialized = base->instantiate(
                  ctx->typecheckLevel, &ctx->cache->unboundCount, &genericCache);
              bindGenerics(specialized->getClass());
              break;
            }
      // Self binds to the static receiver, including non-polymorphic Tuple types.
      for (const auto &generic : function->funcGenerics)
        if (getUnmangledName(generic.name) == "Self")
          genericCache[generic.id] = getSelfType(generics);
    }
  }
  auto t = type->instantiate(ctx->typecheckLevel, &(ctx->cache->unboundCount),
                             &genericCache);
  for (auto &[id, val] : genericCache) {
    if (auto l = val->getLink()) {
      val->setSrcInfo(srcInfo);
      if (l->defaultType) {
        ctx->getBase()->pendingDefaults[0].insert(val);
      }
    }
  }
  return t;
}

types::TypePtr
TypecheckVisitor::instantiateType(const SrcInfo &srcInfo, types::Type *root,
                                  const std::vector<types::Type *> &generics) const {
  auto c = root->getClass();
  seqassert(c, "root class is null");
  // dummy generic type
  auto g = std::make_shared<types::ClassType>(ctx->cache, "");
  if (generics.size() != c->generics.size()) {
    E(Error::GENERICS_MISMATCH, srcInfo, getUserFacingName(c->name), c->generics.size(),
      generics.size());
  }
  for (int i = 0; i < c->generics.size(); i++) {
    auto t = generics[i];
    seqassert(c->generics[i].type, "generic is null");
    if (!c->generics[i].staticKind && t->getStatic())
      t = t->getStatic()->getNonStaticType();
    g->generics.emplace_back("", t->shared_from_this(), c->generics[i].id,
                             c->generics[i].staticKind);
  }
  return instantiateType(srcInfo, root, g.get());
}

std::vector<types::FuncType *> TypecheckVisitor::findMethod(types::ClassType *type,
                                                            const std::string &method) {
  std::vector<types::FuncType *> vv;

  auto populate = [&](const auto &cls) {
    auto t = in(cls.methods, method);
    if (!t)
      return;

    auto ovIt = ctx->cache->overloads.find(*t);
    if (ovIt == ctx->cache->overloads.end())
      return;
    const auto &mt = ovIt->second;
    for (int mti = static_cast<int>(mt.size()) - 1; mti >= 0; --mti) {
      const auto &exactMethod = mt[mti];
      auto f = getFunction(exactMethod);
      if (isDispatch(exactMethod) || !f->getType())
        continue;
      vv.emplace_back(f->getType());
    }
  };
  if (type && type->is(StdlibTypes::Tuple) && method == "__new__" &&
      !type->generics.empty()) {
    generateTuple(type->generics.size());
    auto mc = getClass(StdlibTypes::Tuple);
    populate(*mc);
    for (auto f : vv)
      if (f->size() == type->generics.size())
        return {f};
    return {};
  }
  if (auto cls = getClass(type)) {
    for (const auto &pc : cls->mro) {
      auto mc =
          getClass(pc->name == StdlibTypes::NTuple ? StdlibTypes::Tuple : pc->name);
      populate(*mc);
    }
  }
  return vv;
}

Cache::Class::ClassField *
TypecheckVisitor::findMember(types::ClassType *type, const std::string &member) const {
  if (auto cls = getClass(type)) {
    for (const auto &pc : cls->mro) {
      auto mc = getClass(pc.get());
      for (auto &mm : mc->fields) {
        if (pc->is(StdlibTypes::Tuple) &&
            (&mm - &(mc->fields[0])) >= type->generics.size())
          break;
        if (mm.name == member)
          return &mm;
      }
    }
  }
  return nullptr;
}

std::vector<types::TypePtr> TypecheckVisitor::getBaseClasses(types::ClassType *type) {
  const auto &mros = getClass(type)->mro;
  std::vector<TypePtr> bases;
  for (auto &mro : getClass(type)->mro) {
    auto t = instantiateType(mro.get(), type);
    bases.push_back(t);
  }
  return bases;
}

bool TypecheckVisitor::acceptsCallShape(const FuncType *func,
                                        const std::vector<CallArg> &args) const {
  // Ellipsis/captured calls have additional slot rules. Leave them to the
  // existing full matcher, without making a speculative arity decision here.
  for (const auto &arg : args)
    if (cast<EllipsisExpr>(arg.value))
      return true;
  const auto &layout = func->ast->getCallLayout();
  size_t positional = 0;
  for (const auto &arg : args)
    positional += arg.name.empty();
  if (positional > layout.positionalLimit && layout.star == -1)
    return false;
  llvm::SmallVector<int, 8> namedSlots;
  for (const auto &arg : args) {
    if (arg.name.empty())
      continue;
    int slot = -1;
    for (auto i = layout.keywords.rbegin(); i != layout.keywords.rend(); ++i)
      if (i->first == arg.name) {
        slot = i->second;
        break;
      }
    if (slot == -1) {
      if (layout.kwstar == -1)
        return false;
    } else {
      if (slot < std::min<size_t>(positional, layout.positionalLimit))
        return false;
      namedSlots.push_back(slot);
    }
  }
  for (auto slot : layout.requiredValues)
    if (slot >= positional &&
        std::find(namedSlots.begin(), namedSlots.end(), slot) == namedSlots.end())
      return false;
  return true;
}

int TypecheckVisitor::reorderNamedArgs(const types::FuncType *func,
                                       const std::vector<CallArg> &args,
                                       const ReorderDoneFn &onDone,
                                       const ReorderErrorFn &onError,
                                       const std::string &known) const {
  // Preserve argument ordering/scoring for ordinary calls and partials. Probe
  // callers leave onError empty, avoiding diagnostic construction on rejection.
  bool partial = !args.empty() && args.back().name.empty() &&
                 cast<EllipsisExpr>(args.back().value) &&
                 cast<EllipsisExpr>(args.back().value)->isPartial();
  const auto &layout = func->ast->getCallLayout();
  const int starArgIndex = layout.star, kwstarArgIndex = layout.kwstar;
  const int positionalLimit = layout.positionalLimit;
  int score = layout.variadicPenalty +
              2 * static_cast<int>(func->ast->size() - func->funcGenerics.size());
  CallArgSlots slots(func->ast->size());
  seqassert(known.empty() || slots.size() == known.size(), "bad 'known' string");
  llvm::SmallVector<int, 4> extra;
  using NamedArgs = llvm::SmallVector<std::pair<std::string_view, int>, 8>;
  NamedArgs namedArgs, extraNamedArgs;
  for (int ai = 0, si = 0; ai < args.size() - partial; ++ai) {
    if (args[ai].name.empty()) {
      while (!known.empty() && si < slots.size() &&
             known[si] == ClassType::PartialFlag::Included)
        ++si;
      if (si < positionalLimit)
        slots[si++].push_back(ai);
      else
        extra.push_back(ai);
    } else {
      auto previous =
          std::find_if(namedArgs.begin(), namedArgs.end(),
                       [&](const auto &v) { return v.first == args[ai].name; });
      if (previous == namedArgs.end())
        namedArgs.emplace_back(args[ai].name, ai);
      else
        previous->second = ai; // same last-value behavior as the original map
    }
  }
  for (auto index :
       {std::max(starArgIndex, kwstarArgIndex), std::min(starArgIndex, kwstarArgIndex)})
    if (index != -1 && !slots[index].empty()) {
      extra.insert(extra.begin(), index);
      slots[index].clear();
    }
  for (const auto &[name, argument] : namedArgs) {
    int slot = -1;
    for (auto i = layout.keywords.rbegin(); i != layout.keywords.rend(); ++i)
      if (i->first == name &&
          (known.empty() || known[i->second] != ClassType::PartialFlag::Included)) {
        slot = i->second;
        break;
      }
    if (slot == -1) {
      extraNamedArgs.emplace_back(name, argument);
    } else if (slots[slot].empty()) {
      slots[slot].push_back(argument);
    } else {
      if (!onError)
        return -1;
      return onError(Error::CALL_REPEATED_NAME, args[argument].value->getSrcInfo(),
                     Emsg(Error::CALL_REPEATED_NAME, name));
    }
  }
  if (!extra.empty() && starArgIndex == -1) {
    if (!onError)
      return -1;
    return onError(Error::CALL_ARGS_MANY, getSrcInfo(),
                   Emsg(Error::CALL_ARGS_MANY, getUserFacingName(func->ast->getName()),
                        positionalLimit, args.size() - partial));
  }
  if (starArgIndex != -1)
    slots[starArgIndex].assign(extra.begin(), extra.end());
  if (!extraNamedArgs.empty() && kwstarArgIndex == -1) {
    if (!onError)
      return -1;
    return onError(Error::CALL_ARGS_INVALID,
                   args[extraNamedArgs.front().second].value->getSrcInfo(),
                   Emsg(Error::CALL_ARGS_INVALID, extraNamedArgs.front().first,
                        getUnmangledName(func->ast->getName())));
  }
  if (kwstarArgIndex != -1)
    for (const auto &[name, argument] : extraNamedArgs)
      slots[kwstarArgIndex].push_back(argument);
  for (int i = 0; i < slots.size(); ++i) {
    if (!slots[i].empty() || i == starArgIndex || i == kwstarArgIndex)
      continue;
    const auto &parameter = (*func->ast)[i];
    if (layout.optional[i] || (parameter.isValue() && !known.empty() &&
                               known[i] == ClassType::PartialFlag::Included)) {
      score -= 2;
    } else if (!partial && parameter.isValue()) {
      if (!onError)
        return -1;
      auto [stars, name] = parameter.getNameWithStars();
      return onError(
          Error::CALL_ARGS_MISSING, getSrcInfo(),
          parameter.kind == Param::KeywordOnly
              ? fmt::format("{}() missing 1 required keyword-only argument: '{}'",
                            getUnmangledName(func->ast->getName()),
                            getUnmangledName(name))
              : Emsg(Error::CALL_ARGS_MISSING, getUnmangledName(func->ast->getName()),
                     getUnmangledName(name)));
    }
  }
  auto result = onDone(starArgIndex, kwstarArgIndex, slots, partial);
  return result != -1 ? score + result : -1;
}

bool TypecheckVisitor::isCanonicalName(const std::string &name) {
  return name.rfind('.') != std::string::npos;
}

types::FuncType *TypecheckVisitor::extractFunction(types::Type *t) {
  if (auto f = t->getFunc())
    return f;
  if (auto p = t->getPartial())
    return p->getPartialFunc();
  return nullptr;
}

class SearchVisitor : public CallbackASTVisitor<void, void> {
  std::function<bool(Expr *)> exprPredicate;
  std::function<bool(Stmt *)> stmtPredicate;

public:
  std::vector<ASTNode *> result;

public:
  SearchVisitor(const std::function<bool(Expr *)> &exprPredicate,
                const std::function<bool(Stmt *)> &stmtPredicate)
      : exprPredicate(exprPredicate), stmtPredicate(stmtPredicate) {}
  void transform(Expr *expr) override {
    if (expr && exprPredicate(expr)) {
      result.push_back(expr);
    } else {
      SearchVisitor v(exprPredicate, stmtPredicate);
      if (expr)
        expr->accept(v);
      result.insert(result.end(), v.result.begin(), v.result.end());
    }
  }
  void transform(Stmt *stmt) override {
    if (stmt && stmtPredicate(stmt)) {
      SearchVisitor v(exprPredicate, stmtPredicate);
      stmt->accept(v);
      result.insert(result.end(), v.result.begin(), v.result.end());
    }
  }
};

ParserErrors TypecheckVisitor::findTypecheckErrors(Stmt *n) const {
  SearchVisitor v([](const Expr *e) { return !e->isDone(); },
                  [](const Stmt *s) { return !s->isDone(); });
  v.transform(n);
  std::vector<ErrorMessage> errors;
  for (auto e : v.result) {
    auto code = ctx->cache->getContent(e->getSrcInfo());
    if (!code.empty()) {
      errors.emplace_back(fmt::format("cannot typecheck '{}'", code), e->getSrcInfo());
      // LOG("-> {}", e->toString(2));
    } else {
      errors.emplace_back(fmt::format("cannot typecheck the expression"),
                          e->getSrcInfo());
    }
  }
  return ParserErrors(errors);
}

/***** Cython-like code generation *****/

const std::string CYTHON_MODULE = "std.internal.python";
const std::string CYTHON_WRAP = "_PyWrap";
const std::string CYTHON_ITER = "_PyWrap.IterWrap";

void TypecheckVisitor::validatePythonExportOverloads(
    const std::vector<std::string> &overloads, types::ClassType *parentClass) {
  for (const auto &method : overloads) {
    auto *cfn = getFunction(method);
    if (isDispatch(method) || !cfn->type)
      continue;
    if (parentClass && isHeterogenous(parentClass) &&
        cfn->ast->hasAttribute(Attr::AutoGenerated) &&
        (endswith(cfn->ast->name, ".__iter__:0") ||
         endswith(cfn->ast->name, ".__getitem__:0")))
      continue;
    types::TypePtr instantiated =
        parentClass ? instantiateType(cfn->getType(), parentClass) : cfn->type;
    auto *fn = instantiated->getFunc();
    size_t idx = 0;
    for (const auto &arg : *fn->ast) {
      if (arg.isGeneric())
        continue;
      if (idx < fn->size()) {
        auto *type = (*fn)[idx];
        if (!type->canRealize() && type->getClass())
          E(Error::CUSTOM, arg.getSrcInfo(),
            "type of Python extension argument '{}' is not fully specified",
            getUnmangledName(arg.getNameWithStars().second));
      }
      idx++;
    }
  }
}

ir::PyType TypecheckVisitor::cythonizeClass(const std::string &name) {
  auto c = getClass(name);
  auto ci = getImport(c->module);
  if (!ci->name.empty())
    return {"", ""};
  if (!in(c->methods, "__to_py__") || !in(c->methods, "__from_py__"))
    return {"", ""};

  LOG_USER("[py] Cythonizing {} ({})", getUserFacingName(name), name);
  ir::PyType py{getUnmangledName(name), c->ast->getDocstr()};

  auto tc = extractType(ctx->forceFind(name)->getType());
  if (!tc->canRealize())
    E(Error::CUSTOM, c->ast, "cannot realize '{}' for Python export",
      getUnmangledName(name));
  tc = realize(tc);
  seqassertn(tc, "cannot realize '{}'", name);

  // 1. Replace to_py / from_py with _PyWrap.wrap_to_py/from_py
  if (auto ofnn = in(c->methods, "__to_py__")) {
    auto fnn = getOverloads(*ofnn).front(); // default first overload!
    auto fna = getFunction(fnn)->ast;
    fna->suite = SuiteStmt::wrap(N<ReturnStmt>(N<CallExpr>(
        N<IdExpr>(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_to_py")),
        N<IdExpr>(fna->begin()->name))));
  }
  if (auto ofnn = in(c->methods, "__from_py__")) {
    auto fnn = getOverloads(*ofnn).front(); // default first overload!
    auto fna = getFunction(fnn)->ast;
    fna->suite = SuiteStmt::wrap(N<ReturnStmt>(N<CallExpr>(
        N<IdExpr>(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_from_py")),
        N<IdExpr>(fna->begin()->name), N<IdExpr>(name))));
  }
  for (auto &n : std::vector<std::string>{"__from_py__", "__to_py__"}) {
    auto fnn = getOverloads(*in(c->methods, n)).front();
    auto fn = getFunction(fnn);
    ir::Func *oldIR = nullptr;
    if (!fn->realizations.empty())
      oldIR = sorted_view(fn->realizations).front().second->ir;
    fn->realizations.clear();
    auto tf = realize(fn->type);
    seqassertn(tf, "cannot re-realize '{}'", fnn);
    if (oldIR) {
      std::vector<ir::Value *> args;
      for (auto it = oldIR->arg_begin(); it != oldIR->arg_end(); ++it) {
        args.push_back(ctx->cache->module->Nr<ir::VarValue>(*it));
      }
      cast<ir::BodiedFunc>(oldIR)->setBody(ir::util::series(
          ir::util::call(sorted_view(fn->realizations).front().second->ir, args)));
    }
  }
  for (const auto &[_, r] :
       sorted_view(getFunction(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "py_type"))
                       ->realizations)) {
    if (r->type->funcGenerics[0].type->unify(tc, nullptr) >= 0) {
      py.typePtrHook = r->ir;
      break;
    }
  }

  // 2. Handle methods
  auto methods = c->methods;
  for (const auto &[n, ofnn] : sorted_view(methods)) {
    auto canonicalName = getOverloads(ofnn).back();
    auto fn = getFunction(canonicalName);
    if (getOverloads(ofnn).size() == 1 && fn->ast->hasAttribute(Attr::AutoGenerated))
      continue;
    auto fna = fn->ast;
    bool isMethod = fna->hasAttribute(Attr::Method);
    bool isProperty = fna->hasAttribute(Attr::Property);

    std::string call = getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_multiple");
    bool isMagic = false;
    if (startswith(n, "__") && endswith(n, "__")) {
      auto m = n.substr(2, n.size() - 4);
      if (m == "new" && c->ast->hasAttribute(Attr::Tuple))
        m = "init";
      auto cls = getClass(getMangledClass(CYTHON_MODULE, CYTHON_WRAP));
      if (auto i = in(cls->methods, "wrap_magic_" + m)) {
        call = getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_magic_" + m);
        isMagic = true;
      }
    }
    if (isProperty)
      call = getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_get");

    auto generics = std::vector<types::TypePtr>{tc->shared_from_this()};
    if (isProperty) {
      generics.push_back(instantiateStatic(getUnmangledName(canonicalName)));
    } else if (!isMagic) {
      generics.push_back(instantiateStatic(n));
      generics.push_back(instantiateStatic(static_cast<int64_t>(isMethod)));
    }
    if (!isProperty && n != "__iter__")
      validatePythonExportOverloads(getOverloads(ofnn), tc->getClass());
    auto f = realizeIRFunc(getFunction(call)->getType(), generics);
    if (!f)
      continue;

    LOG_USER("[py] {} -> {} (method={}; property={})", n, call, isMethod, isProperty);
    if (isProperty) {
      py.getset.push_back({getUnmangledName(canonicalName), "", f, nullptr});
    } else if (n == "__repr__") {
      py.repr = f;
    } else if (n == "__add__") {
      py.add = f;
    } else if (n == "__iadd__") {
      py.iadd = f;
    } else if (n == "__sub__") {
      py.sub = f;
    } else if (n == "__isub__") {
      py.isub = f;
    } else if (n == "__mul__") {
      py.mul = f;
    } else if (n == "__imul__") {
      py.imul = f;
    } else if (n == "__mod__") {
      py.mod = f;
    } else if (n == "__imod__") {
      py.imod = f;
    } else if (n == "__divmod__") {
      py.divmod = f;
    } else if (n == "__pow__") {
      py.pow = f;
    } else if (n == "__ipow__") {
      py.ipow = f;
    } else if (n == "__neg__") {
      py.neg = f;
    } else if (n == "__pos__") {
      py.pos = f;
    } else if (n == "__abs__") {
      py.abs = f;
    } else if (n == "__bool__") {
      py.bool_ = f;
    } else if (n == "__invert__") {
      py.invert = f;
    } else if (n == "__lshift__") {
      py.lshift = f;
    } else if (n == "__ilshift__") {
      py.ilshift = f;
    } else if (n == "__rshift__") {
      py.rshift = f;
    } else if (n == "__irshift__") {
      py.irshift = f;
    } else if (n == "__and__") {
      py.and_ = f;
    } else if (n == "__iand__") {
      py.iand = f;
    } else if (n == "__xor__") {
      py.xor_ = f;
    } else if (n == "__ixor__") {
      py.ixor = f;
    } else if (n == "__or__") {
      py.or_ = f;
    } else if (n == "__ior__") {
      py.ior = f;
    } else if (n == "__int__") {
      py.int_ = f;
    } else if (n == "__float__") {
      py.float_ = f;
    } else if (n == "__floordiv__") {
      py.floordiv = f;
    } else if (n == "__ifloordiv__") {
      py.ifloordiv = f;
    } else if (n == "__truediv__") {
      py.truediv = f;
    } else if (n == "__itruediv__") {
      py.itruediv = f;
    } else if (n == "__index__") {
      py.index = f;
    } else if (n == "__matmul__") {
      py.matmul = f;
    } else if (n == "__imatmul__") {
      py.imatmul = f;
    } else if (n == "__len__") {
      py.len = f;
    } else if (n == "__getitem__") {
      py.getitem = f;
    } else if (n == "__setitem__") {
      py.setitem = f;
    } else if (n == "__contains__") {
      py.contains = f;
    } else if (n == "__hash__") {
      py.hash = f;
    } else if (n == "__call__") {
      py.call = f;
    } else if (n == "__str__") {
      py.str = f;
    } else if (n == "__iter__") {
      py.iter = f;
    } else if (n == "__del__") {
      py.del = f;
    } else if (n == "__init__" ||
               (c->ast->hasAttribute(Attr::Tuple) && n == "__new__")) {
      py.init = f;
    } else {
      py.methods.push_back(ir::PyFunction{
          n, fna->getDocstr(), f,
          fna->hasAttribute(Attr::Method) ? ir::PyFunction::Type::METHOD
                                          : ir::PyFunction::Type::CLASS,
          // always use FASTCALL for now; works even for 0- or 1- arg methods
          2});
      py.methods.back().keywords = true;
    }
  }

  for (auto &m : py.methods) {
    if (in(std::set<std::string>{"__lt__", "__le__", "__eq__", "__ne__", "__gt__",
                                 "__ge__"},
           m.name)) {
      py.cmp = realizeIRFunc(
          ctx->forceFind(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_cmp"))
              ->type->getFunc(),
          {tc->shared_from_this()});
      break;
    }
  }

  if (c->realizations.size() != 1)
    E(Error::CUSTOM, c->ast, "cannot pythonize generic class '{}'", name);
  auto r = sorted_view(c->realizations).front().second;
  py.type = r->ir;
  seqassertn(!r->type->is(StdlibTypes::Tuple), "tuples not yet done");
  for (auto &mn : r->fields | std::views::keys) {
    /// TODO: handle PyMember for tuples
    // Generate getters & setters
    auto generics =
        std::vector<types::TypePtr>{tc->shared_from_this(), instantiateStatic(mn)};
    auto gf = realizeIRFunc(
        getFunction(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_get"))
            ->getType(),
        generics);
    ir::Func *sf = nullptr;
    if (!c->ast->hasAttribute(Attr::Tuple))
      sf = realizeIRFunc(
          getFunction(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_set"))
              ->getType(),
          generics);
    py.getset.push_back({mn, "", gf, sf});
    LOG_USER("[py] member -> {} . {}", name, mn);
  }
  return py;
}

ir::PyType TypecheckVisitor::cythonizeIterator(const std::string &name) {
  LOG_USER("[py] iterfn: {}", name);
  ir::PyType py{name, ""};
  auto cr = ctx->cache->classes[CYTHON_ITER].realizations[name];
  auto tc = cr->getType();
  for (const auto &[_, r] :
       sorted_view(getFunction(getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "py_type"))
                       ->realizations)) {
    if (extractFuncGeneric(r->getType())->unify(tc, nullptr) >= 0) {
      py.typePtrHook = r->ir;
      break;
    }
  }

  for (auto &n : std::vector<std::string>{"_iter", "_iternext"}) {
    auto fnn = getOverloads(getClass(CYTHON_ITER)->methods[n]).front();
    TypePtr t;
    if (n == "_iter") {
      t = instantiateType(getFunction(fnn)->getType(), tc->getClass());
    } else {
      auto ut = extractClassGeneric(tc)->getClass();
      if (!ut)
        continue;
      auto fn = findBestMethod(ut, "__iter__", std::vector<types::Type *>{ut});
      if (!fn)
        continue;
      auto fnt = realize(instantiateType(fn, ut));
      if (!fnt)
        continue;
      t = instantiateType(getFunction(fnn)->getType(), tc->getClass());
      unify(extractFuncGeneric(t->getFunc()), fnt->getFunc()->getRetType());
    }
    if (auto rtv = realize(t.get())) {
      auto f =
          getFunction(rtv->getFunc()->getFuncName())->realizations[rtv->realizedName()];
      if (n == "_iter")
        py.iter = f->ir;
      else
        py.iternext = f->ir;
    }
  }
  py.type = cr->ir;
  return py;
}

ir::PyFunction TypecheckVisitor::cythonizeFunction(const std::string &name) {
  if (auto f = getFunction(name); f->isToplevel) {
    if (auto func = ctx->cache->typeCtx->find(f->ast->getName()))
      if (auto *ft = func->getType()->getFunc())
        validatePythonExportOverloads(getOverloads(getRootName(ft)));
    auto fnName = getMangledMethod(CYTHON_MODULE, CYTHON_WRAP, "wrap_multiple");
    auto generics = std::vector<types::TypePtr>{
        getStdLibType(StdlibTypes::NoneType)->shared_from_this(),
        instantiateStatic(f->ast->getName()),
        instantiateStatic(static_cast<int64_t>(0))};
    if (auto ir = realizeIRFunc(getFunction(fnName)->getType(), generics)) {
      LOG_USER("[py] toplevel -> {} ({}): ({})", getUserFacingName(name), name,
               f->getType()->debugString(2));
      ir::PyFunction fn{getUnmangledName(name), f->ast->getDocstr(), ir,
                        ir::PyFunction::Type::TOPLEVEL,
                        static_cast<int>(f->ast->size())};
      fn.keywords = true;
      return fn;
    }
  }
  return {"", ""};
}

std::optional<TypeContext::NarrowingPath>
TypecheckVisitor::extractNarrowingPath(Expr *e, bool *immutableOut) const {
  if (!e)
    return std::nullopt;

  auto unwrapExpr = [](Expr *cur) -> Expr * {
    while (cur) {
      if (auto *se = cast<StmtExpr>(cur)) {
        cur = se->getExpr();
        continue;
      }
      if (auto *ce = cast<CallExpr>(cur); ce && !ce->empty()) {
        auto *id = cast<IdExpr>(ce->getExpr());
        if (id && id->getType() && id->getType()->getFunc()) {
          const auto &fn = id->getType()->getFunc()->getFuncName();
          if (isNarrowingExtractor(fn) ||
              startswith(fn, getMangledMethod("", StdlibTypes::Capsule, "_get"))) {
            cur = (*ce)[0].getExpr();
            continue;
          }
        }
      }
      break;
    }
    return cur;
  };

  std::vector<std::string> fields;
  std::vector<Expr *> receivers;
  Expr *cur = unwrapExpr(e); // remove all extractors and StmtExpr wrappers
  while (auto *dot = cast<DotExpr>(cur)) {
    fields.push_back(dot->getMember());
    receivers.push_back(dot->getExpr());
    cur = unwrapExpr(dot->getExpr());
  }
  auto *id = cast<IdExpr>(cur);
  if (!id)
    return std::nullopt; // not needed for anything that's not a simple chain
  auto val = ctx->find(id->getValue(), getTime());
  if (!val)
    val = ctx->find(id->getValue());
  if (!val || !val->isVar())
    return std::nullopt;

  std::ranges::reverse(fields);
  if (immutableOut) {
    bool imm = !val->isGlobal() && !val->getType()->is(StdlibTypes::Capsule);
    for (auto *recv : receivers) {
      if (!imm)
        break;
      auto *cls = recv->getClassType();
      if (!cls || !cls->isRecord())
        imm = false;
    }
    *immutableOut = imm;
  }
  return TypeContext::NarrowingPath{val->canonicalName, std::move(fields)};
}

TypeContext::ConditionFacts TypecheckVisitor::extractConditionFacts(Expr *e) {
  if (!e)
    return {};
  if (auto it = ctx->condFacts.find(e); it != ctx->condFacts.end())
    return it->second;
  if (auto *head = getHeadExpr(e); head != e) {
    if (auto it = ctx->condFacts.find(head); it != ctx->condFacts.end())
      return it->second;
  }
  // Optional truthiness: `if x:` / `if (x := expr):` guarantees `x is not None`.
  auto *head = getHeadExpr(e);
  auto *cls = head ? head->getClassType() : nullptr;
  if (cls && cls->is(StdlibTypes::Optional) && cls->canRealize()) {
    auto *inner = extractClassGeneric(cls)->getClass();
    if (inner && !inner->is(StdlibTypes::NoneType) && inner->canRealize()) {
      bool imm = false;
      if (auto path = extractNarrowingPath(e, &imm)) {
        TypeContext::ConditionFacts facts;
        facts.onTrue[*path] = {inner->shared_from_this(), false, imm};
        // If inner type has no custom __bool__, bool(opt) is strictly equivalent to
        // `opt is not None`, so `not opt` implies `opt is None`.
        if (findMethod(inner, "__bool__").empty()) {
          facts.onFalse[*path] = {
              getStdLibType(StdlibTypes::NoneType)->shared_from_this(), false, imm};
        }
        return facts;
      }
    }
  }
  // Direct bound calls to Any._isinstance / Optional._isinstance / RTTIType._isinstance
  if (auto *ce = cast<CallExpr>(head); ce && !ce->empty()) {
    if (auto *fn =
            ce->getExpr()->getType() ? ce->getExpr()->getType()->getFunc() : nullptr) {
      const auto &fnName = fn->getFuncName();
      static const auto anyIsInst =
          getMangledMethod("", StdlibTypes::Any, "_isinstance");
      static const auto optIsInst =
          getMangledMethod("", StdlibTypes::Optional, "_isinstance");
      static const auto rttiIsInst =
          getMangledMethod("", StdlibTypes::RTTIType, "_isinstance");
      if (startswith(fnName, anyIsInst) || startswith(fnName, optIsInst) ||
          startswith(fnName, rttiIsInst)) {
        auto *objExpr = (*ce)[0].getExpr();
        auto *objCls = objExpr ? extractClassType(objExpr) : nullptr;
        Type *targetType = nullptr;
        if (ce->size() >= 2 && (*ce)[1].getExpr() && isTypeExpr((*ce)[1].getExpr())) {
          targetType = extractType((*ce)[1].getExpr());
        } else {
          for (const auto &g : fn->funcGenerics) {
            auto uname = getUnmangledName(g.name);
            if (uname == "T" || uname == "U") {
              targetType = g.getType();
              break;
            }
          }
        }
        if (objCls && objCls->canRealize() && targetType && targetType->canRealize()) {
          bool imm = false;
          if (auto path = extractNarrowingPath(objExpr, &imm)) {
            TypeContext::ConditionFacts facts;
            facts.onTrue[*path] = {targetType->shared_from_this(), false, imm};
            if (objCls->is(StdlibTypes::Optional) &&
                targetType->is(StdlibTypes::NoneType)) {
              if (auto *inner = extractClassGeneric(objCls)->getClass();
                  inner && !inner->is(StdlibTypes::NoneType) && inner->canRealize()) {
                facts.onFalse[*path] = {inner->shared_from_this(), false, imm};
              }
            }
            return facts;
          }
        }
      }
    }
  }
  return {};
}

Expr *TypecheckVisitor::applyNarrowingRead(Expr *e,
                                           const TypeContext::NarrowingPath &path) {
  if (!e || ctx->suppressNarrowing || e->hasAttribute(Attr::ExprNoNarrow))
    return nullptr;
  auto it = ctx->narrowings.find(path);
  if (it == ctx->narrowings.end())
    return nullptr;
  const auto &fact = it->second;
  if (!fact.targetType || !fact.targetType->canRealize() ||
      fact.targetType->is(StdlibTypes::NoneType))
    return nullptr;

  auto *curCls = extractClassType(e);
  if (!curCls || !curCls->canRealize())
    return nullptr;
  // Already done!
  if (curCls->realizedName() == fact.targetType->realizedName())
    return nullptr;

  e->setAttribute(Attr::ExprNoNarrow);
  if (auto *head = getHeadExpr(e); head != e)
    head->setAttribute(Attr::ExprNoNarrow);

  auto *targetId = N<IdExpr>(fact.targetType->realizedName());
  Expr *wrapped = nullptr;
  if (curCls->is(StdlibTypes::Optional)) {
    auto *inner = extractClassGeneric(curCls)->getClass();
    bool sameAsInner =
        inner && inner->realizedName() == fact.targetType->realizedName();
    if (!fact.stale) {
      if (sameAsInner) {
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__val__")), e);
      } else {
        // e.g., Optional[Base] -> Derived or Optional[Any] -> int
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "_getinstance")), e,
            targetId);
      }
    } else {
      if (sameAsInner) {
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__unwrap__")), e);
      } else {
        Expr *unwrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__unwrap__")), e);
        if (inner && inner->is(StdlibTypes::Any)) {
          wrapped =
              N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "__cast__")),
                          unwrapped, targetId);
        } else if (inner && inner->getUnion()) {
          wrapped = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get"),
                                unwrapped, targetId);
        } else {
          wrapped = N<CallExpr>(
              N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_cast")),
              unwrapped, targetId);
        }
      }
    }
  } else if (curCls->is(StdlibTypes::Any)) {
    if (!fact.stale) {
      wrapped =
          N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "_getinstance")),
                      e, targetId);
    } else {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "__cast__")), e, targetId);
    }
  } else if (curCls->getUnion()) {
    bool directMember = false; // false if we have subclasses or Anys there
    for (auto *m : curCls->getUnion()->getRealizationTypes()) {
      if (m->realizedName() == fact.targetType->realizedName()) {
        directMember = true;
        break;
      }
    }
    if (!fact.stale && directMember) {
      wrapped = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get_data"), e,
                            targetId);
    } else {
      wrapped =
          N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get"), e, targetId);
    }
  } else if (getClass(curCls)->hasRTTI() && fact.targetType->getClass() &&
             getClass(fact.targetType->getClass())->hasRTTI()) {
    if (!fact.stale) {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_getinstance")), e,
          targetId);
    } else {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_cast")), e, targetId);
    }
  } else {
    return nullptr;
  }

  wrapped->setSrcInfo(e->getSrcInfo());
  auto *res = transform(wrapped);
  if (res)
    res->setAttribute(Attr::AutoGenerated);
  return res;
}

void TypecheckVisitor::applyNarrowingFacts(const TypeContext::NarrowingMap &facts) {
  for (const auto &[path, fact] : facts) {
    ctx->narrowings[path] = fact;
  }
}

void TypecheckVisitor::killNarrowingPath(const TypeContext::NarrowingPath &path) {
  for (auto it = ctx->narrowings.begin(); it != ctx->narrowings.end();) {
    if (path.isPrefixOf(it->first))
      it = ctx->narrowings.erase(it);
    else
      ++it;
  }
  if (ctx->activeStmtEffect)
    ctx->activeStmtEffect->killed.push_back(path);
}

void TypecheckVisitor::killNarrowingField(const std::string &field) {
  for (auto &[path, fact] : ctx->narrowings) {
    if (!fact.immutablePath && path.hasField(field))
      fact.stale = true;
  }
  if (ctx->activeStmtEffect)
    ctx->activeStmtEffect->killedFields.push_back(field);
}

void TypecheckVisitor::downgradeNarrowingsOnCall() {
  for (auto &[path, fact] : ctx->narrowings) {
    if (!fact.immutablePath)
      fact.stale = true;
  }
  if (ctx->activeStmtEffect)
    ctx->activeStmtEffect->callsOccurred = true;
}

void TypecheckVisitor::applyStmtEffect(const TypeContext::StmtNarrowingEffect &eff) {
  for (const auto &p : eff.killed)
    killNarrowingPath(p);
  for (const auto &f : eff.killedFields)
    killNarrowingField(f);
  if (eff.callsOccurred)
    downgradeNarrowingsOnCall();
  applyNarrowingFacts(eff.added);
  if (ctx->activeStmtEffect) {
    for (const auto &[p, f] : eff.added)
      ctx->activeStmtEffect->added[p] = f;
  }
}

Expr *TypecheckVisitor::peelNarrowingRead(Expr *e) {
  auto *ce = cast<CallExpr>(e);
  if (!ce || !ce->hasAttribute(Attr::AutoGenerated) || ce->empty())
    return nullptr;
  Expr *cur = (*ce)[0].getExpr();
  while (cur && !cur->hasAttribute(Attr::ExprNoNarrow)) {
    auto *inner = cast<CallExpr>(cur);
    if (!inner || inner->empty())
      return nullptr;
    cur = (*inner)[0].getExpr();
  }
  return (cur && cur->hasAttribute(Attr::ExprNoNarrow)) ? cur : nullptr;
}

bool TypecheckVisitor::isNarrowingExtractor(const std::string &fnName,
                                            bool includeRTTI) {
  if (startswith(fnName, getMangledMethod("", StdlibTypes::Optional, "__val__")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Optional, "__unwrap__")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Optional, "_getinstance")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Any, "__unwrap__")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Any, "__cast__")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Any, "_getinstance")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Union, "_get_data")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Union, "_get")))
    return true;
  if (includeRTTI &&
      (startswith(fnName,
                  getMangledMethod("", StdlibTypes::RTTIType, "_getinstance")) ||
       startswith(fnName, getMangledMethod("", StdlibTypes::RTTIType, "_cast"))))
    return true;
  return false;
}

bool TypecheckVisitor::isNarrowingCheck(const std::string &fnName, bool includeRTTI) {
  if (startswith(fnName, getMangledMethod("", StdlibTypes::Optional, "__has__")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Optional, "_isinstance")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Any, "_isinstance")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Union, "_get_tag")) ||
      startswith(fnName, getMangledMethod("", StdlibTypes::Union, "_isinstance")))
    return true;
  if (includeRTTI &&
      startswith(fnName, getMangledMethod("", StdlibTypes::RTTIType, "_isinstance")))
    return true;
  return false;
}

bool TypecheckVisitor::isPureNarrowingCall(const types::FuncType *fn) {
  if (!fn || !fn->ast)
    return false;
  if (fn->ast->hasAttribute(Attr::Internal))
    return true;
  if (auto *fa =
          fn->ast->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)) {
    static const std::string kPure = getMangledFunc("", "pure");
    static const std::string kNoSide =
        getMangledFunc("std.internal.attributes", "no_side_effect");
    static const std::string kMemNone =
        getMangledFunc("std.internal.attributes", "llvm_memory_none");
    if (in(fa->attributes, kPure) || in(fa->attributes, kNoSide) ||
        in(fa->attributes, kMemNone))
      return true;
  }
  const auto &name = fn->getFuncName();
  return isNarrowingExtractor(name) || isNarrowingCheck(name) ||
         startswith(name, getMangledMethod("", StdlibTypes::Bool, "__bool__")) ||
         startswith(name, getMangledMethod("", StdlibTypes::Bool, "__invert__")) ||
         startswith(name, getMangledMethod("", StdlibTypes::Type, "_is")) ||
         startswith(name, getMangledMethod("", StdlibTypes::Capsule, "_get")) ||
         startswith(name, getMangledMethod("", StdlibTypes::Internal, "undef"));
}

bool TypecheckVisitor::stmtAlwaysExits(const Stmt *s) {
  if (!s)
    return false;
  if (cast<ReturnStmt>(s) || cast<ThrowStmt>(s) || cast<BreakStmt>(s) ||
      cast<ContinueStmt>(s))
    return true;
  if (auto *suite = cast<SuiteStmt>(s)) {
    for (auto *item : *suite)
      if (stmtAlwaysExits(item))
        return true;
    return false;
  }
  if (auto *ifs = cast<IfStmt>(s)) {
    return ifs->getIf() && ifs->getElse() && stmtAlwaysExits(ifs->getIf()) &&
           stmtAlwaysExits(ifs->getElse());
  }
  return false;
}

void TypecheckVisitor::killLoopMutations(const Stmt *loop) {
  if (!loop || ctx->narrowings.empty())
    return;
  auto *muts = loop->getAttribute<LoopMutationsAttribute>(Attr::LoopMutations);
  if (!muts)
    return;

  for (auto it = ctx->narrowings.begin(); it != ctx->narrowings.end();) {
    const auto &root = it->first.root;
    bool killed = in(muts->vars, root) || in(muts->vars, getUnmangledName(root));
    if (!killed && !it->second.immutablePath) {
      for (const auto &f : it->first.fields) {
        if (in(muts->fields, f)) {
          killed = true;
          break;
        }
      }
    }
    if (killed) {
      auto killedPath = it->first;
      it = ctx->narrowings.erase(it);
      if (ctx->activeStmtEffect)
        ctx->activeStmtEffect->killed.push_back(killedPath);
    } else {
      if (muts->hasCalls && !it->second.immutablePath) {
        it->second.stale = true;
        if (ctx->activeStmtEffect)
          ctx->activeStmtEffect->callsOccurred = true;
      }
      ++it;
    }
  }
}

} // namespace codon::ast

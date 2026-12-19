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

/// Return the length of a static string, the number of union members, or the
/// number of fields in a record as a static integer.
Expr *TypecheckVisitor::transformStaticLen(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Int;

  expr->begin()->value = transform(expr->begin()->getExpr());
  auto typ = extractType(expr->begin()->getExpr());

  if (auto ss = typ->getStrStatic()) {
    // Case: staticlen on static strings
    return transform(N<IntExpr>(utf8_strlen(ss->value)));
  }
  if (!typ->getClass())
    return nullptr;
  if (typ->getUnion()) {
    if (realize(typ))
      return transform(N<IntExpr>(typ->getUnion()->getRealizationTypes().size()));
    return nullptr;
  }
  if (!typ->getClass()->isRecord())
    E(Error::EXPECTED_TUPLE, expr->begin()->getExpr());
  return transform(N<IntExpr>(getClassFields(typ->getClass()).size()));
}

/// Transform static.realized function to a fully realized type identifier.
Expr *TypecheckVisitor::transformRealizedFn(CallExpr *expr) {
  auto fn = extractType((*expr)[0].getExpr()->getType())->shared_from_this();
  if (auto fns = fn->getStrStatic()) {
    // First argument can just be a literal string of function canonical name
    auto val = ctx->find(fns->value);
    if (val && val->isFunc())
      fn = instantiateType(val->getType());
  } else {
    auto pt = (*expr)[0].getExpr()->getType()->getPartial();
    if (!fn->getFunc() && pt && pt->isPartialEmpty()) {
      auto pft = pt->getPartialFunc()->generalize(0);
      fn = instantiateType(pft.get());
    }
  }
  if (!fn->getFunc())
    E(Error::CALL_REALIZED_FN, (*expr)[0].getExpr());
  auto argt = (*expr)[1].getExpr()->getType()->getClass();
  if (!argt)
    return nullptr;
  seqassert(argt->name == StdlibTypes::Tuple, "not a tuple");
  std::vector<CallArg> callArgs;
  for (const auto &argument : argt->generics) {
    auto type = argument.getType();
    if (type->is(StdlibTypes::TypeWrap))
      type = extractClassGeneric(type);
    auto value = N<NoneExpr>();
    value->setType(type->shared_from_this());
    callArgs.emplace_back(value);
  }
  Type::Unification changes;
  if (canCall(fn->getFunc(), callArgs, nullptr, nullptr, &changes) < 0)
    E(Error::CALL_REALIZED_FN, (*expr)[0].getExpr());
  if (auto f = realize(fn.get())) {
    auto e = N<IdExpr>(f->getFunc()->realizedName());
    e->setType(f->shared_from_this());
    e->setDone();
    return e;
  }
  return nullptr;
}

/// Transform __static_print__ function to a fully realized type identifier.
Expr *TypecheckVisitor::transformStaticPrintFn(CallExpr *expr) const {
  for (auto &a : *cast<CallExpr>(expr->begin()->getExpr())) {
    fmt::print(stderr, "[print] {}: {} ({}){}\n", getSrcInfo(),
               a.getExpr()->getType() ? a.getExpr()->getType()->debugString(2) : "-",
               a.getExpr()->getType() ? a.getExpr()->getType()->realizedName() : "-",
               a.getExpr()->getType() && a.getExpr()->getType()->getStatic() ? " [static]"
                                                                             : "");
  }
  return nullptr;
}

/// Transform static.has_rtti to a static boolean that indicates RTTI status of a
/// type.
Expr *TypecheckVisitor::transformHasRttiFn(const CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  auto t = extractFuncGeneric(expr->getExpr()->getType())->getClass();
  if (!t)
    return nullptr;
  return transform(N<BoolExpr>(getClass(t)->hasRTTI()));
}

// Transform internal.static calls
Expr *TypecheckVisitor::transformStaticFnCanCall(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  auto typ = extractClassType((*expr)[0].getExpr());
  if (!typ)
    return nullptr;

  auto inargs = unpackTupleTypes((*expr)[1].getExpr());
  auto kwargs = unpackTupleTypes((*expr)[2].getExpr());
  seqassert(inargs && kwargs, "bad call to fn_can_call");

  std::vector<CallArg> callArgs;
  for (auto &[v, t] : *inargs) {
    callArgs.emplace_back(v, N<NoneExpr>()); // dummy expression
    callArgs.back().getExpr()->setType(t->shared_from_this());
  }
  for (auto &[v, t] : *kwargs) {
    callArgs.emplace_back(v, N<NoneExpr>()); // dummy expression
    callArgs.back().getExpr()->setType(t->shared_from_this());
  }
  if (!typ->is(StdlibTypes::Function) && !typ->getPartial() &&
      !typ->is(StdlibTypes::TypeWrap)) {
    compilationWarning("cannot use fn_can_call on non-functions", getSrcInfo().file,
                       getSrcInfo().line, getSrcInfo().col);
    return transform(N<BoolExpr>(false));
  }
  return transform(N<BoolExpr>(matchCallable(typ, callArgs) >= 0));
}

Expr *TypecheckVisitor::transformStaticFnArgHasType(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  auto fn = extractFunction(expr->begin()->getExpr()->getType());
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  auto idx = extractFuncGeneric(expr->getExpr()->getType())->getIntStatic();
  seqassert(idx, "expected a static integer");
  if (idx->value < 0 || idx->value >= fn->size())
    return transform(N<BoolExpr>(false));
  return transform(N<BoolExpr>((*fn)[idx->value]->canRealize()));
}

Expr *TypecheckVisitor::transformStaticFnArgGetType(CallExpr *expr) {
  auto fn = extractFunction(expr->begin()->getExpr()->getType());
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  auto idx = extractFuncGeneric(expr->getExpr()->getType())->getIntStatic();
  seqassert(idx, "expected a static integer");
  if (idx->value < 0 || idx->value >= fn->size() || !(*fn)[idx->value]->canRealize())
    E(Error::CUSTOM, getSrcInfo(), "argument does not have type");
  return transform(N<IdExpr>((*fn)[idx->value]->realizedName()));
}

Expr *TypecheckVisitor::transformStaticFnArgs(CallExpr *expr) {
  auto fn = extractFunction(expr->begin()->value->getType());
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  std::vector<Expr *> v;
  v.reserve(fn->ast->size());
  for (const auto &a : *fn->ast) {
    if (a.isGeneric())
      continue;
    auto [_, n] = a.getNameWithStars();
    n = getUnmangledName(n);
    v.push_back(N<StringExpr>(n));
  }
  return transform(N<TupleExpr>(v));
}

Expr *TypecheckVisitor::transformStaticFnArgKind(CallExpr *expr) {
  if (auto unbound = expr->getType()->getUnbound())
    unbound->staticKind = LiteralKind::String;

  auto function = extractFunction(expr->begin()->getExpr()->getType());
  if (!function)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  auto index = extractFuncGeneric(expr->getExpr()->getType())->getIntStatic();
  seqassert(index, "expected a static integer");
  int64_t argumentIndex = 0;
  for (const auto &argument : *function->ast) {
    if (argument.isGeneric())
      continue;
    if (argumentIndex++ != index->value)
      continue;
    auto stars = argument.getNameWithStars().first;
    std::string kind;
    if (stars == 2)
      kind = "var_keyword";
    else if (stars == 1)
      kind = "var_positional";
    else if (argument.kind == Param::PositionalOnly)
      kind = "positional_only";
    else if (argument.kind == Param::KeywordOnly)
      kind = "keyword_only";
    else
      kind = "positional_or_keyword";
    return transform(N<StringExpr>(kind));
  }
  E(Error::CUSTOM, getSrcInfo(), "argument out of bounds");
  return nullptr;
}

Expr *TypecheckVisitor::transformStaticFnHasDefault(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;

  auto fn = extractFunction(expr->begin()->getExpr()->getType());
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  auto idx = extractFuncGeneric(expr->getExpr()->getType())->getIntStatic();
  seqassert(idx, "expected a static integer");
  int64_t argumentIndex = 0;
  for (const auto &argument : *fn->ast) {
    if (argument.isGeneric())
      continue;
    if (argumentIndex++ == idx->value)
      return transform(N<BoolExpr>(argument.getDefault() != nullptr));
  }
  E(Error::CUSTOM, getSrcInfo(), "argument out of bounds");
  return nullptr;
}

Expr *TypecheckVisitor::transformStaticFnGetDefault(CallExpr *expr) {
  auto fn = extractFunction(expr->begin()->getExpr()->getType());
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());
  auto idx = extractFuncGeneric(expr->getExpr()->getType())->getIntStatic();
  seqassert(idx, "expected a static integer");
  int64_t argumentIndex = 0;
  for (const auto &argument : *fn->ast) {
    if (argument.isGeneric())
      continue;
    if (argumentIndex++ == idx->value)
      return transform(argument.getDefault());
  }
  E(Error::CUSTOM, getSrcInfo(), "argument out of bounds");
  return nullptr;
}

Expr *TypecheckVisitor::transformStaticFnWrapCallArgs(CallExpr *expr) {
  auto typ = expr->begin()->getExpr()->getClassType();
  if (!typ)
    return nullptr;

  auto fn = extractFunction(extractType(expr->begin()->getExpr()->getType()));
  if (!fn)
    E(Error::CUSTOM, getSrcInfo(), "expected a function, got '{}'",
      expr->begin()->getExpr()->getType()->prettyString());

  auto tempCall =
      transform(N<CallExpr>((*expr)[0].getExpr(), N<StarExpr>((*expr)[1].getExpr()),
                            N<KeywordStarExpr>((*expr)[2].getExpr())));
  if (!tempCall->isDone())
    return nullptr;

  std::vector<Stmt *> stmts;
  while (auto suite = cast<StmtExpr>(tempCall)) {
    stmts.insert(stmts.end(), suite->items.begin(), suite->items.end());
    tempCall = suite->getExpr();
  }
  auto call = cast<CallExpr>(tempCall);
  seqassert(call, "expected wrapped function call: {}", *tempCall);
  stmts.push_back(N<ExprStmt>(call->getExpr()));
  std::vector<Expr *> tupArgs;
  for (auto &a : *call)
    tupArgs.push_back(a.getExpr());
  return transform(N<StmtExpr>(stmts, N<TupleExpr>(tupArgs)));
}

Expr *TypecheckVisitor::transformStaticVars(CallExpr *expr) {
  auto t = extractFuncGeneric(expr->getExpr()->getType());
  if (!t || !t->getClass())
    return nullptr;
  auto withIdx = getBoolLiteral(t);

  types::ClassType *typ = nullptr;
  std::vector<Expr *> tupleItems;
  auto e = transform(expr->begin()->getExpr());
  if (!((typ = e->getClassType())))
    return nullptr;

  size_t idx = 0;
  for (auto &f : getClassFields(typ)) {
    auto k = N<StringExpr>(f.name);
    auto v = N<DotExpr>(expr->begin()->value, f.name);
    if (withIdx) {
      auto i = N<IntExpr>(idx);
      tupleItems.push_back(N<TupleExpr>(std::vector<Expr *>{i, k, v}));
    } else {
      tupleItems.push_back(N<TupleExpr>(std::vector<Expr *>{k, v}));
    }
    idx++;
  }
  return transform(N<TupleExpr>(tupleItems));
}

Expr *TypecheckVisitor::transformStaticChildren(CallExpr *expr) {
  auto t = extractFuncGeneric(expr->getExpr()->getType());
  if (!t || !t->getClass())
    return nullptr;

  std::vector<Expr *> tupleItems;
  auto typ = t->getClass();
  for (const auto &n : sorted_view(getClass(typ)->descendants)) {
    if (n == typ->name)
      continue;
    for (const auto &[cn, cr] : sorted_view(getClass(n)->realizations)) {
      for (auto &b : cr->bases) {
        if (b->realizedName() == typ->realizedName()) {
          tupleItems.push_back(N<IdExpr>(cr->type->realizedName()));
          break;
        }
      }
    }
  }
  return transform(N<TupleExpr>(tupleItems));
}

Expr *TypecheckVisitor::transformStaticTupleType(const CallExpr *expr) {
  auto funcTyp = expr->getExpr()->getType()->getFunc();
  auto t = extractFuncGeneric(funcTyp)->getClass();
  if (!t || !realize(t))
    return nullptr;
  auto n = getIntLiteral(extractFuncGeneric(funcTyp, 1));
  types::TypePtr typ = nullptr;
  auto f = getClassFields(t);
  if (n < 0 || n >= f.size())
    E(Error::CUSTOM, getSrcInfo(), "invalid index");
  auto rt = realize(instantiateClassField(f[n], t));
  if (!rt)
    return nullptr;
  return transform(N<IdExpr>(rt->realizedName()));
}

/// Transform staticlen method to a static integer expression. This method supports
/// only static strings and tuple types.
Expr *TypecheckVisitor::transformStaticFormat(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::String;

  auto funcTyp = expr->getExpr()->getType()->getFunc();
  auto fmt = getStrLiteral(extractFuncGeneric(funcTyp, 0));
  auto arg = getStrLiteral(extractFuncGeneric(funcTyp, 1));
  size_t start = 0;
  fmt::dynamic_format_arg_store<fmt::format_context> store;
  while ((start = fmt.find("%%", start)) != std::string::npos) {
    fmt.replace(start, 2, "{}");
    store.push_back(arg);
    start += 2;
  }
  return transform(N<StringExpr>(fmt::vformat(fmt, store)));
}

/// Transform int() method to a static string expression.
Expr *TypecheckVisitor::transformStaticIntToStr(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::String;

  auto funcTyp = expr->getExpr()->getType()->getFunc();
  auto val = getIntLiteral(extractFuncGeneric(funcTyp, 0));
  return transform(N<StringExpr>(std::to_string(val)));
}

/// Return the native platform used by the standard library.
Expr *TypecheckVisitor::transformStaticPlatform(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::String;

  std::string platform = (
#if defined(_WIN32) || defined(_WIN64)
      "win32"
#elif defined(__linux__)
      "linux"
#elif defined(__APPLE__) && defined(__MACH__)
      "darwin"
#elif defined(__FreeBSD__)
      "freebsd"
#elif defined(__unix__)
      "unix"
#else
      ""
#endif
  );
  if (platform.empty())
    E(Error::CUSTOM, expr->getSrcInfo(), "unsupported platform");
  return transform(N<StringExpr>(platform));
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticTupleLoop(Expr *iter,
                                          const std::vector<std::string> &vars) {
  std::vector<Stmt *> block;
  auto stmt = N<AssignStmt>(N<IdExpr>(vars[0]), nullptr, nullptr);
  auto call = cast<CallExpr>(cast<CallExpr>(iter)->front());
  if (vars.size() != 1)
    E(Error::CUSTOM, getSrcInfo(), "expected one item");
  for (auto &a : *call) {
    stmt->rhs = transform(clean_clone(a.value));
    if (auto st = stmt->rhs->getType()->getStatic()) {
      stmt->type = N<IdExpr>(types::Type::stringFromLiteral(st->getStaticKind()));
    } else {
      stmt->type = nullptr;
    }
    block.push_back(clone(stmt));
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateSimpleStaticRangeLoop(Expr *iter,
                                                const std::vector<std::string> &vars) {
  if (vars.size() != 1)
    E(Error::CUSTOM, getSrcInfo(), "expected one item");
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  auto stmt = N<AssignStmt>(N<IdExpr>(vars[0]), nullptr, nullptr);
  std::vector<Stmt *> block;
  auto ed = getIntLiteral(extractFuncGeneric(fn->getType()));
  if (ed > MAX_STATIC_ITER)
    E(Error::STATIC_RANGE_BOUNDS, fn, MAX_STATIC_ITER, ed);
  for (int64_t i = 0; i < ed; i++) {
    stmt->rhs = N<IntExpr>(i);
    stmt->type = N<IdExpr>(StdlibTypes::LiteralInt);
    block.push_back(clone(stmt));
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticRangeLoop(Expr *iter,
                                          const std::vector<std::string> &vars) {
  if (vars.size() != 1)
    E(Error::CUSTOM, getSrcInfo(), "expected one item");
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  auto stmt = N<AssignStmt>(N<IdExpr>(vars[0]), nullptr, nullptr);
  std::vector<Stmt *> block;
  auto st = getIntLiteral(extractFuncGeneric(fn->getType(), 0));
  auto ed = getIntLiteral(extractFuncGeneric(fn->getType(), 1));
  auto step = getIntLiteral(extractFuncGeneric(fn->getType(), 2));
  if (std::abs(st - ed) / std::abs(step) > MAX_STATIC_ITER)
    E(Error::STATIC_RANGE_BOUNDS, fn, MAX_STATIC_ITER,
      std::abs(st - ed) / std::abs(step));
  for (int64_t i = st; step > 0 ? i < ed : i > ed; i += step) {
    stmt->rhs = N<IntExpr>(i);
    stmt->type = N<IdExpr>(StdlibTypes::LiteralInt);
    block.push_back(clone(stmt));
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticFnOverloadsLoop(Expr *iter,
                                                const std::vector<std::string> &vars) {
  if (vars.size() != 1)
    E(Error::CUSTOM, getSrcInfo(), "expected one item");
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  auto stmt = N<AssignStmt>(N<IdExpr>(vars[0]), nullptr, nullptr);
  std::vector<Stmt *> block;
  auto typ = extractFuncGeneric(fn->getType(), 0)->getClass();
  seqassert(extractFuncGeneric(fn->getType(), 1)->getStrStatic(), "bad static string");
  auto name = getStrLiteral(extractFuncGeneric(fn->getType(), 1));

  std::vector<std::string> overloads;
  if (typ->is(StdlibTypes::NoneType)) {
    if (auto func = ctx->cache->typeCtx->find(name)) {
      auto root = getRootName(func->getType()->getFunc());
      overloads = getOverloads(root);
    }
  } else if (getBoolLiteral(extractFuncGeneric(fn->getType(), 2))) {
    // Look up the most-derived declaration, including inherited methods.
    auto methods = findMethod(typ, name);
    auto method = methods.begin();
    if (name == "__init__") {
      // A generated initializer without fields just forwards to super.
      method = std::find_if(method, methods.end(), [](auto *candidate) {
        auto *ast = candidate->ast;
        return !ast->hasAttribute(Attr::AutoGenerated) || ast->size() != 3 ||
               !startswith((*ast)[1].getName(), "*") ||
               !startswith((*ast)[2].getName(), "**");
      });
    }
    if (method != methods.end())
      overloads = getOverloads(getRootName(*method));
  } else {
    if (auto n = in(getClass(typ)->methods, name))
      overloads = getOverloads(*n);
  }
  if (!overloads.empty()) {
    for (int mti = static_cast<int>(overloads.size()) - 1; mti >= 0; mti--) {
      auto &method = overloads[mti];
      auto cfn = getFunction(method);
      if (isDispatch(method) || !cfn->type)
        continue;
      if (isHeterogenous(typ)) {
        if (cfn->ast->hasAttribute(Attr::AutoGenerated) &&
            (endswith(cfn->ast->name, ".__iter__:0") ||
             endswith(cfn->ast->name, ".__getitem__:0"))) {
          // ignore __getitem__ and other heterogenuous methods
          continue;
        }
      }
      stmt->rhs = N<IdExpr>(method);
      if (!typ->is(StdlibTypes::NoneType)) {
        for (const auto &generic : cfn->getType()->funcGenerics) {
          if (getUnmangledName(generic.name) == "Self") {
            stmt->rhs = N<CallExpr>(
                stmt->rhs,
                std::vector<CallArg>{
                    CallArg("Self", N<IdExpr>(getSelfType(typ)->realizedName())),
                    CallArg(N<EllipsisExpr>(EllipsisExpr::PARTIAL))});
            break;
          }
        }
      }
      block.push_back(clone(stmt));
    }
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticEnumerateLoop(Expr *iter,
                                              const std::vector<std::string> &vars) {
  if (vars.size() != 2)
    E(Error::CUSTOM, getSrcInfo(), "expected two items");
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  std::vector<Stmt *> block;
  auto typ = extractFuncArgType(fn->getType())->getClass();
  if (typ && typ->isRecord()) {
    for (size_t i = 0; i < getClassFields(typ).size(); i++) {
      auto b = N<SuiteStmt>(std::vector<Stmt *>{
          N<AssignStmt>(N<IdExpr>(vars[0]), N<IntExpr>(i),
                        N<IdExpr>(StdlibTypes::LiteralInt)),
          N<AssignStmt>(
              N<IdExpr>(vars[1]),
              N<IndexExpr>(clone((*cast<CallExpr>(iter))[0].value), N<IntExpr>(i)))});
      block.push_back(b);
    }
  } else {
    E(Error::CUSTOM, getSrcInfo(), "static.enumerate needs a tuple");
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticVarsLoop(Expr *iter,
                                         const std::vector<std::string> &vars) {
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  bool withIdx = getBoolLiteral(extractFuncGeneric(fn->getType()));
  if (!withIdx && vars.size() != 2)
    E(Error::CUSTOM, getSrcInfo(), "expected two items");
  else if (withIdx && vars.size() != 3)
    E(Error::CUSTOM, getSrcInfo(), "expected three items");
  std::vector<Stmt *> block;
  auto typ = extractFuncArgType(fn->getType())->getClass();
  size_t idx = 0;
  if (typ->is(StdlibTypes::TypeWrap)) { // type passed!
    for (const auto &[fieldName, fieldVar] :
         sorted_view(getClass(extractClassGeneric(typ))->classVars)) {
      std::vector<Stmt *> stmts;
      if (withIdx) {
        stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[0]), N<IntExpr>(idx),
                                      N<IdExpr>(StdlibTypes::LiteralInt)));
      }
      stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[withIdx]), N<StringExpr>(fieldName),
                                    N<IdExpr>(StdlibTypes::LiteralStr)));
      stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[withIdx + 1]), N<IdExpr>(fieldVar)));
      auto b = N<SuiteStmt>(stmts);
      block.push_back(b);
      idx++;
    }
  } else {
    for (auto &f : getClassFields(typ)) {
      std::vector<Stmt *> stmts;
      if (withIdx) {
        stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[0]), N<IntExpr>(idx),
                                      N<IdExpr>(StdlibTypes::LiteralInt)));
      }
      stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[withIdx]), N<StringExpr>(f.name),
                                    N<IdExpr>(StdlibTypes::LiteralStr)));
      stmts.push_back(
          N<AssignStmt>(N<IdExpr>(vars[withIdx + 1]),
                        N<DotExpr>(clone((*cast<CallExpr>(iter))[0].value), f.name)));
      auto b = N<SuiteStmt>(stmts);
      block.push_back(b);
      idx++;
    }
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticVarTypesLoop(Expr *iter,
                                             const std::vector<std::string> &vars) {
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  auto typ = realize(extractFuncGeneric(fn->getType(), 0)->getClass());
  bool withIdx = getBoolLiteral(extractFuncGeneric(fn->getType(), 1));
  if (!withIdx && vars.size() != 1)
    E(Error::CUSTOM, getSrcInfo(), "expected one item");
  else if (withIdx && vars.size() != 2)
    E(Error::CUSTOM, getSrcInfo(), "expected two items");

  seqassert(typ, "vars_types expects a realizable type, got '{}' instead",
            *(extractFuncGeneric(fn->getType(), 0)));
  std::vector<Stmt *> block;
  if (auto utyp = typ->getUnion()) {
    for (size_t i = 0; i < utyp->getRealizationTypes().size(); i++) {
      std::vector<Stmt *> stmts;
      if (withIdx) {
        stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[0]), N<IntExpr>(i),
                                      N<IdExpr>(StdlibTypes::LiteralInt)));
      }
      stmts.push_back(
          N<AssignStmt>(N<IdExpr>(vars[withIdx]),
                        N<IdExpr>(utyp->getRealizationTypes()[i]->realizedName())));
      auto b = N<SuiteStmt>(stmts);
      block.push_back(b);
    }
  } else {
    size_t idx = 0;
    for (auto &f : getClassFields(typ->getClass())) {
      auto ta = realize(instantiateClassField(f, typ->getClass()));
      seqassert(ta, "cannot realize field '{}'", f.name);
      std::vector<Stmt *> stmts;
      if (withIdx) {
        stmts.push_back(N<AssignStmt>(N<IdExpr>(vars[0]), N<IntExpr>(idx),
                                      N<IdExpr>(StdlibTypes::LiteralInt)));
      }
      stmts.push_back(
          N<AssignStmt>(N<IdExpr>(vars[withIdx]), N<IdExpr>(ta->realizedName())));
      auto b = N<SuiteStmt>(stmts);
      block.push_back(b);
      idx++;
    }
  }
  return block;
}

std::vector<Stmt *>
TypecheckVisitor::populateStaticMethodsLoop(Expr *iter,
                                            const std::vector<std::string> &vars) {
  auto fn =
      cast<CallExpr>(iter) ? cast<IdExpr>(cast<CallExpr>(iter)->getExpr()) : nullptr;
  auto typ = realize(extractFuncGeneric(fn->getType(), 0)->getClass());
  seqassert(typ, "methods expects a realizable type, got '{}' instead",
            *(extractFuncGeneric(fn->getType(), 0)));
  if (typ->is(StdlibTypes::TypeWrap))
    typ = extractClassGeneric(typ)->getClass();
  std::vector<Stmt *> block;
  size_t idx = 0;
  for (const auto &[m, _] : sorted_view(getClass(typ->getClass())->methods)) {
    auto b = N<SuiteStmt>(N<AssignStmt>(N<IdExpr>(vars[0]), N<StringExpr>(m),
                                        N<IdExpr>(StdlibTypes::LiteralStr)));
    block.push_back(b);
  }
  return block;
}

std::vector<Stmt *> TypecheckVisitor::populateStaticHeterogenousTupleLoop(
    Expr *iter, const std::vector<std::string> &vars) {
  std::vector<Stmt *> block;
  std::string tupleVar;
  Stmt *preamble = nullptr;
  if (!cast<IdExpr>(iter)) {
    tupleVar = getTemporaryVar("tuple");
    preamble = N<AssignStmt>(N<IdExpr>(tupleVar), iter);
  } else {
    tupleVar = cast<IdExpr>(iter)->getValue();
  }
  for (size_t i = 0; i < iter->getClassType()->generics.size(); i++) {
    auto s = N<SuiteStmt>();
    if (vars.size() > 1) {
      for (size_t j = 0; j < vars.size(); j++) {
        s->addStmt(
            N<AssignStmt>(N<IdExpr>(vars[j]),
                          N<IndexExpr>(N<IndexExpr>(N<IdExpr>(tupleVar), N<IntExpr>(i)),
                                       N<IntExpr>(j))));
      }
    } else {
      s->addStmt(N<AssignStmt>(N<IdExpr>(vars[0]),
                               N<IndexExpr>(N<IdExpr>(tupleVar), N<IntExpr>(i))));
    }
    block.push_back(s);
  }
  block.push_back(preamble);
  return block;
}

} // namespace codon::ast

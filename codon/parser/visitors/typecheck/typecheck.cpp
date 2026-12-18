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
  cache->imports[file].update(MAIN_IMPORT, ctx);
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

  if (auto err = ScopingVisitor::apply(cache, suite, &ctx->state.globalShadows))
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
  cache->imports[stdlibPath->path].update(STDLIB_IMPORT, stdlib);
  cache->imports[STDLIB_IMPORT] = cache->imports[stdlibPath->path];

  // Load the standard library
  stdlib->state.isStdlibLoading = true;
  stdlib->setModule({ImportFile::STDLIB, stdlibPath->path, "__init__"});
  stdlib->setFilename(stdlibPath->path);

  // 1. Core definitions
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
  if (auto err = ScopingVisitor::apply(stdlib->cache, std, &stdlib->state.globalShadows))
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
  stdlib->state.isStdlibLoading = false;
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
      ctx->state.changedNodes++;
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
  SetInScope defer(&ctx->state.deferTypeRealization, simple || ctx->state.deferTypeRealization);
  SetInScope simpleTypes(&ctx->state.simpleTypes, simple);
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
  auto oldTime = ctx->state.time;
  ctx->state.time = time;
  stmt->accept(v);
  ctx->state.time = oldTime;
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
    ctx->state.changedNodes++;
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
    if (ctx->state.returnEarly) {
      // If returnEarly is set (e.g., in the function) ignore the rest
      break;
    }
    if (!s)
      continue;
    if (s->isDone()) {
      if (auto it = ctx->state.stmtEffects.find(s); it != ctx->state.stmtEffects.end())
        applyStmtEffect(it->second);
      stmts.push_back(s);
      continue;
    }
    TypeContext::StmtNarrowingEffect eff;
    TypeContext::StmtNarrowingEffect *prevEff = ctx->state.activeStmtEffect;
    ctx->state.activeStmtEffect = &eff;
    s = transform(s);
    ctx->state.activeStmtEffect = prevEff;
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
        auto &stored = ctx->state.stmtEffects[effectTarget];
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
    ctx->state.autoPython = stmt->getValue() == "1";
    compilationWarning(
        fmt::format("directive '{}' = {}", stmt->getKey(), ctx->state.autoPython),
        stmt->getSrcInfo().file, stmt->getSrcInfo().line, stmt->getSrcInfo().col);
  } else {
    compilationWarning(fmt::format("unknown directive '{}'", stmt->getKey()),
                       stmt->getSrcInfo().file, stmt->getSrcInfo().line,
                       stmt->getSrcInfo().col);
  }
  stmt->setDone();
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
  auto core = ctx->cache->typeCtx->findLocal(type);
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

int64_t TypecheckVisitor::getTime() const { return ctx->state.time; }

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
  return instantiateUnbound(srcInfo, ctx->state.typecheckLevel);
}

std::shared_ptr<types::LinkType> TypecheckVisitor::instantiateUnbound() const {
  return instantiateUnbound(getSrcInfo(), ctx->state.typecheckLevel);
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
                  ctx->state.typecheckLevel, &ctx->cache->unboundCount, &genericCache);
              bindGenerics(specialized->getClass());
              break;
            }
      // Self binds to the static receiver, including non-polymorphic Tuple types.
      for (const auto &generic : function->funcGenerics)
        if (getUnmangledName(generic.name) == "Self")
          genericCache[generic.id] = getSelfType(generics);
    }
  }
  auto t = type->instantiate(ctx->state.typecheckLevel, &(ctx->cache->unboundCount),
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


} // namespace codon::ast

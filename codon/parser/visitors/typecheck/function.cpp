// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <algorithm>
#include <functional>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_set>

#include "codon/cir/attribute.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;
using namespace matcher;

/// Unify the function return type with `Generator[?]`.
/// The unbound type will be deduced from return/yield statements.
void TypecheckVisitor::visit(LambdaExpr *expr) {
  std::vector<Param> params;
  std::string name = getTemporaryVar("lambda");
  auto *bindings = expr->getAttribute<BindingsAttribute>(Attr::Bindings);
  if (bindings && ctx->inFunction() &&
      std::ranges::any_of(bindings->captures, [&](const auto &capture) {
        auto item = ctx->find(capture.first, getTime());
        return capture.second != BindingsAttribute::Global && item && item->isFunc() &&
               !item->isGlobal();
      })) {
    // Give lambdas the base prefix as nested fns
    // so that find() avoids middle realizations
    name = fmt::format("{}.{}", ctx->getBaseName(), name);
  }
  params.reserve(expr->size());
  for (auto &s : *expr)
    params.emplace_back(s);
  Stmt *f = N<FunctionStmt>(name, nullptr, params,
                            N<SuiteStmt>(N<ReturnStmt>(expr->getExpr())));

  if (auto err = ScopingVisitor::apply(ctx->cache, N<SuiteStmt>(f)))
    throw exc::ParserException(std::move(err));
  if (bindings)
    f->setAttribute(Attr::Bindings, bindings->clone());
  f->setAttribute(Attr::ExprTime, getTime()); // to handle captures properly
  f = transform(f);
  prependStmts->push_back(f);
  resultExpr = transform(N<IdExpr>(name));
}

/// Unify the function return type with `Generator[?]`.
/// The unbound type will be deduced from return/yield statements.
void TypecheckVisitor::visit(YieldExpr *expr) {
  if (!ctx->inFunction())
    E(Error::FN_OUTSIDE_ERROR, expr, "yield");

  unify(ctx->getBase()->returnType.get(),
        instantiateType(getStdLibType(StdlibTypes::Generator), {expr->getType()}));
  if (realize(expr->getType()))
    expr->setDone();
}

/// Typecheck await statements.
void TypecheckVisitor::visit(AwaitExpr *expr) {
  if (!ctx->inFunction())
    E(Error::FN_OUTSIDE_ERROR, expr, "await");
  auto isAsync = ctx->getBase()->func->isAsync();
  if (!isAsync)
    E(Error::FN_OUTSIDE_ERROR, expr, "await");

  expr->expr = transform(expr->getExpr());
  if (!expr->transformed) {
    if (auto c = expr->getExpr()->getType()->getClass()) {
      bool isCoroutine = c->is(StdlibTypes::Coroutine) ||
                         c->is(getMangledClass("std.asyncio", "Future")) ||
                         c->is(getMangledClass("std.asyncio", "Task"));
      if (!isCoroutine) {
        if (!findMethod(c, "__await__").empty()) {
          auto e = transform(N<CallExpr>(N<DotExpr>(expr->getExpr(), "__await__")));
          isCoroutine = e->getType()->is(StdlibTypes::Coroutine) ||
                        e->getType()->is(getMangledClass("std.asyncio", "Future")) ||
                        e->getType()->is(getMangledClass("std.asyncio", "Task")) ||
                        e->getType()->is(StdlibTypes::Generator);
          if (!isCoroutine) {
            E(Error::EXPECTED_TYPE, expr, "awaitable");
          } else {
            expr->expr = e;
            expr->transformed = true;
          }
        } else {
          E(Error::EXPECTED_TYPE, expr, "awaitable");
        }
      }
    }
  }

  if (expr->getExpr()->getType()->getClass())
    unify(expr->getType(), extractClassGeneric(expr->getExpr()->getType()));

  if (expr->getExpr()->isDone())
    expr->setDone();
}

/// Typecheck return statements. Empty return is transformed to `return NoneType()`.
/// Also partialize functions if they are being returned.
/// See @c wrapExpr for more details.
void TypecheckVisitor::visit(ReturnStmt *stmt) {
  if (stmt->hasAttribute(Attr::Internal)) {
    stmt->expr = transform(
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::NoneType, "__new__"))));
    stmt->setDone();
    return;
  }

  if (!ctx->inFunction())
    E(Error::FN_OUTSIDE_ERROR, stmt, "return");
  auto isAsync = ctx->getBase()->func->isAsync();
  bool hasEmptyReturn = !stmt->expr;

  if (!stmt->expr && ctx->getBase()->func->hasAttribute(Attr::IsGenerator)) {
    stmt->setDone();
  } else {
    if (ctx->getBase()->func->hasAttribute(Attr::IsGenerator))
      E(Error::CUSTOM, stmt, "returning values from generators not yet supported");
    if (!stmt->expr)
      stmt->expr = N<CallExpr>(N<IdExpr>(StdlibTypes::NoneType));
    stmt->expr = transform(stmt->getExpr());
    bool canRealize = stmt->getExpr()->getType()->canRealize();

    // Wrap expression to match the return type
    if (!ctx->getBase()->inferReturnType && !ctx->getBase()->returnType->getUnbound())
      if (!wrapExpr(&stmt->expr, ctx->getBase()->returnType.get())) {
        return;
      }

    // Special case: partialize functions if we are returning them
    if (stmt->getExpr()->getType()->getFunc() &&
        !(ctx->getBase()->returnType->getClass() &&
          ctx->getBase()->returnType->is(StdlibTypes::Function))) {
      stmt->expr = transform(
          N<CallExpr>(N<IdExpr>(stmt->getExpr()->getType()->getFunc()->ast->getName()),
                      N<EllipsisExpr>(EllipsisExpr::PARTIAL)));
    }

    if (!ctx->getBase()->returnType->getStaticKind() &&
        stmt->getExpr()->getType()->getStatic())
      stmt->getExpr()->setType(stmt->getExpr()
                                   ->getType()
                                   ->getStatic()
                                   ->getNonStaticType()
                                   ->shared_from_this());

    if (isAsync) {
      unify(ctx->getBase()->returnType.get(),
            instantiateType(getStdLibType(StdlibTypes::Coroutine),
                            {stmt->getExpr()->getType()}));
    } else if (ctx->getBase()->inferReturnType) {
      auto &returns = ctx->getBase()->returnStatements;
      if (std::ranges::none_of(
              returns, [stmt](const auto &entry) { return entry.first == stmt; }))
        returns.emplace_back(stmt, hasEmptyReturn);
    } else {
      unify(ctx->getBase()->returnType.get(), stmt->getExpr()->getType());
    }
    if (!canRealize && stmt->getExpr()->getType()->canRealize())
      ctx->changedNodes++;
  }

  // If we are not within conditional block, ignore later statements in this function.
  // Useful with static if statements.
  if (!ctx->blockLevel)
    ctx->returnEarly = true;

  if (!ctx->getBase()->inferReturnType &&
      (!stmt->getExpr() || stmt->getExpr()->isDone()))
    stmt->setDone();
}

/// Typecheck yield statements. Empty yields assume `NoneType`.
void TypecheckVisitor::visit(YieldStmt *stmt) {
  if (!ctx->inFunction())
    E(Error::FN_OUTSIDE_ERROR, stmt, "yield");
  auto isAsync = ctx->getBase()->func->isAsync();

  stmt->expr =
      transform(stmt->getExpr() ? stmt->getExpr()
                                : N<CallExpr>(N<IdExpr>(StdlibTypes::NoneType)));
  unify(ctx->getBase()->returnType.get(),
        instantiateType(getStdLibType(!isAsync ? StdlibTypes::Generator
                                               : StdlibTypes::AsyncGenerator),
                        {stmt->getExpr()->getType()}));

  if (stmt->getExpr()->isDone())
    stmt->setDone();
}

/// Transform `yield from` statements.
/// @example
///   `yield from a` -> `for var in a: yield var`
void TypecheckVisitor::visit(YieldFromStmt *stmt) {
  auto var = getTemporaryVar("yield");
  resultStmt = transform(
      N<ForStmt>(N<IdExpr>(var), stmt->getExpr(), N<YieldStmt>(N<IdExpr>(var))));
}

/// Process `global` statements. Remove them upon completion.
void TypecheckVisitor::visit(GlobalStmt *stmt) { resultStmt = N<SuiteStmt>(); }

/// Finalize the argument structure after captures, names, and defaults are normalized.
void TypecheckVisitor::prepareCallLayout(FunctionStmt *ast) const {
  seqassertn(!ast->callLayout, "function call layout was already initialized");
  auto layout = std::make_unique<FunctionStmt::CallLayout>();
  layout->positionalLimit = ast->size();
  layout->optional.reserve(ast->size());
  for (int i = 0; i < ast->size(); ++i) {
    const auto &parameter = (*ast)[i];
    if (parameter.kind == Param::KeywordOnly || startswith(parameter.name, "*"))
      layout->positionalLimit = std::min(layout->positionalLimit, i);
    if (startswith(parameter.name, "**")) {
      layout->kwstar = i;
      layout->variadicPenalty -= 2;
    } else if (startswith(parameter.name, "*")) {
      layout->star = i;
      layout->variadicPenalty -= 2;
    }
    bool optional = (parameter.isValue() && parameter.getDefault()) ||
                    startswith(parameter.name, "$");
    layout->optional.push_back(optional);
    if (parameter.isValue() && !optional && !startswith(parameter.name, "*"))
      layout->requiredValues.push_back(i);
    if (parameter.kind != Param::PositionalOnly) {
      auto [stars, name] = parameter.getNameWithStars();
      layout->keywords.emplace_back(getUnmangledName(name), i);
    }
  }
  ast->callLayout = std::move(layout);
}

/// Parse a function stub and create a corresponding generic function type.
/// Also realize built-ins and extern C functions.
void TypecheckVisitor::visit(FunctionStmt *stmt) {
  if (stmt->hasAttribute(Attr::Python)) {
    // Handle Python block
    resultStmt =
        transformPythonDefinition(stmt->getName(), stmt->items, stmt->getReturn(),
                                  stmt->getSuite()->firstInBlock());
    return;
  }
  auto origStmt = clean_clone(stmt);

  // Parse attributes
  std::vector<std::string> attributes;
  bool hasDecorators = false;
  for (auto i = stmt->decorators.size(); i-- > 0;) {
    if (!stmt->decorators[i])
      continue;
    auto [isAttr, attrName, attrRealizedName] = getDecorator(stmt->decorators[i]);
    if (!attrName.empty()) {
      if (attrName == getMangledFunc("std.internal.attributes", "test"))
        stmt->setAttribute(Attr::Test);
      else if (attrName == getMangledFunc("std.internal.attributes", "export"))
        stmt->setAttribute(Attr::Export);
      else if (attrName == getMangledFunc("std.internal.attributes", "inline"))
        stmt->setAttribute(Attr::Inline);
      else if (attrName == getMangledFunc("std.internal.attributes", "no_arg_reorder"))
        stmt->setAttribute(Attr::NoArgReorder);
      else if (attrName == getMangledFunc("", StdlibTypes::Overload))
        stmt->setAttribute(Attr::Overload);

      if (!stmt->hasAttribute(Attr::FunctionAttributes))
        stmt->setAttribute(Attr::FunctionAttributes,
                           std::make_unique<ir::KeyValueAttribute>());

      std::string key = attrRealizedName;
      stmt->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)
          ->attributes[attrName] = key;

      const auto &attrFn = getFunction(attrName);
      if (attrFn && attrFn->ast) {
        if (attrFn->ast->hasAttribute(Attr::Export))
          stmt->setAttribute(Attr::Export);
        if (attrFn->ast->hasAttribute(Attr::Inline))
          stmt->setAttribute(Attr::Inline);
        if (attrFn->ast->hasAttribute(Attr::NoArgReorder))
          stmt->setAttribute(Attr::NoArgReorder);
        if (attrFn->ast->hasAttribute(Attr::ForceRealize))
          stmt->setAttribute(Attr::ForceRealize);
        if (attrFn->ast->hasAttribute(Attr::FunctionAttributes)) {
          for (const auto &[k, v] :
               attrFn->ast
                   ->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)
                   ->attributes)
            stmt->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)
                ->attributes[k] = v;
        }
      }
      if (isAttr)
        stmt->decorators[i] = nullptr; // remove it from further consideration
    }
    if (!isAttr) {
      hasDecorators = true;
    }
  }

  bool isClassMember = ctx->inClass();
  const bool decoratedMethod = isClassMember && hasDecorators;
  Cache::Class *deducedClass = nullptr;
  if (isClassMember && stmt->getName() == "__init__") {
    auto *cls = getClass(ctx->getBase()->name);
    if (cls->ast->hasAttribute(Attr::ClassDeduce)) {
      if (auto *root = in(cls->methods, "__init__");
          root && !getOverloads(*root).empty())
        E(Error::CUSTOM, stmt, "class '{}' with deduced fields must have a single __init__",
          getUnmangledName(ctx->getBase()->name));
      deducedClass = cls;
    }
  }
  auto deducedCaptureType = [&](const std::string &name) -> Type * {
    if (deducedClass && startswith(name, "$"))
      if (auto capture = ctx->find(name.substr(1), getTime()))
        return capture->getType();
    return nullptr;
  };
  if (stmt->hasAttribute(Attr::ForceRealize) && (!ctx->isGlobal() || isClassMember))
    E(Error::EXPECTED_TOPLEVEL, getSrcInfo(), "builtin function");

  // All overloads share the same canonical name except for the number at the
  // end (e.g., `foo.1:0`, `foo.1:1` etc.)
  std::string rootName;
  if (isClassMember) {
    // Case 1: method overload
    if (auto n = in(getClass(ctx->getBase()->name)->methods, stmt->getName()))
      rootName = *n;

    // TODO: handle static inherits and auto-generated cases
    // if (!rootName.empty() && stmt->hasAttribute(Attr::Overload)) {
    //   compilationWarning(
    //       fmt::format("function '{}' should be marked with @overload",
    //       stmt->getName()), getSrcInfo().file, getSrcInfo().line);
    // }
    if (rootName.empty() && stmt->hasAttribute(Attr::Overload)) {
      compilationWarning(fmt::format("function '{}' marked with unnecessary @overload",
                                     stmt->getName()),
                         getSrcInfo().file, getSrcInfo().line);
    }
  } else if (stmt->hasAttribute(Attr::Overload)) {
    // Case 2: function overload
    if (auto c = ctx->find(stmt->getName(), getTime())) {
      if (c->isFunc() && c->getModule() == ctx->getModule() &&
          c->getBaseName() == ctx->getBaseName()) {
        rootName = c->canonicalName;
      }
    }
  }
  if (rootName.empty())
    rootName = ctx->generateCanonicalName(stmt->getName(), true, isClassMember);
  // Append overload number to the name
  auto canonicalName = rootName;
  auto existingOverloads = ctx->cache->overloads.find(rootName);
  canonicalName += fmt::format(":{}", existingOverloads == ctx->cache->overloads.end()
                                          ? 0
                                          : existingOverloads->second.size());
  // Only the wrapper is a public overload. The original
  // gets a private name so the decorator can call it directly.
  if (decoratedMethod)
    canonicalName += ".decorated";
  ctx->cache->reverseIdentifierLookup[canonicalName] = stmt->getName();

  if (isClassMember) {
    // Set the enclosing class name
    stmt->setAttribute(Attr::ParentClass, ctx->getBase()->name);
    // Add the method to the class' method list
    getClass(ctx->getBase()->name)->methods[stmt->getName()] = rootName;
  }

  // Handle captures. Add additional argument to the function for every capture.
  // Make sure to account for **kwargs if present
  if (auto b = stmt->getAttribute<BindingsAttribute>(Attr::Bindings)) {
    // A captured function stays a lexical alias.
    // Forward the hidden arguments its calls will need, including those of any other
    // functions it captures.
    std::vector<std::string> pending;
    for (const auto &[name, _] : sorted_view(b->captures))
      pending.push_back(name);
    while (!pending.empty()) {
      auto name = std::move(pending.back());
      pending.pop_back();
      if (b->captures.at(name) == BindingsAttribute::Global)
        continue;
      auto item = ctx->find(name, getTime());
      auto *fn = item && !item->isGlobal() ? item->getType()->getFunc() : nullptr;
      if (!fn)
        continue;
      auto *bindings = fn->ast->getAttribute<BindingsAttribute>(Attr::Bindings);
      for (const auto &param : *fn->ast) {
        auto capture = getUnmangledName(param.getNameWithStars().second);
        if (!startswith(capture, "$"))
          continue;
        capture.erase(0, 1);
        if (auto *mode = in(b->captures, capture);
            mode && *mode == BindingsAttribute::Global)
          continue;
        if (capture == stmt->getName() && ctx->inFunction() && !hasDecorators &&
            item->getBaseName() == ctx->getBaseName() &&
            std::ranges::none_of(*stmt, [&](const Param &p) {
              return p.getNameWithStars().second == capture;
            })) {
          // The current function can supply its own name to a nested call
          b->localRenames[capture] = rootName;
          continue;
        }
        if (in(b->bindings, capture) && !in(b->captures, capture))
          continue;
        auto *mode = bindings ? in(bindings->captures, capture) : nullptr;
        auto [pos, inserted] =
            b->captures.try_emplace(capture, mode ? *mode : BindingsAttribute::Read);
        if (inserted)
          pending.push_back(capture);
        else if (pos->second == BindingsAttribute::Read && mode &&
                 *mode == BindingsAttribute::Nonlocal)
          pos->second = *mode;
      }
    }
    size_t insertSize = stmt->size();
    if (!stmt->empty() && startswith(stmt->back().name, "**"))
      insertSize--;
    for (const auto &[c, t] : sorted_view(b->captures)) {
      if (in(b->localRenames, c))
        continue;
      std::string cc = "$" + c;
      if (auto v = ctx->find(c, getTime())) {
        if (t != BindingsAttribute::CaptureType::Global && !v->isGlobal()) {
          bool parentClassGeneric =
              ctx->bases.back().isType() && ctx->bases.back().name == v->getBaseName();
          if (v->isGeneric() && parentClassGeneric) {
            stmt->setAttribute(Attr::Method);
          }
          if (!v->isGeneric() || (v->getStaticKind() && !parentClassGeneric)) {
            if (!v->isFunc()) {
              if (v->isType()) {
                stmt->items.insert(stmt->items.begin() + insertSize++,
                                   Param(cc, N<IdExpr>(StdlibTypes::Type)));
              } else if (auto si = v->getStaticKind()) {
                stmt->items.insert(stmt->items.begin() + insertSize++,
                                   Param(cc, N<IdExpr>(Type::stringFromLiteral(si))));
              } else if (t == BindingsAttribute::CaptureType::Nonlocal) {
                stmt->items.insert(stmt->items.begin() + insertSize++,
                                   Param(cc, N<IdExpr>(StdlibTypes::Capsule)));
              } else {
                stmt->items.insert(stmt->items.begin() + insertSize++, Param(cc));
              }
            } else {
              // Local function is captured. Just note its canonical name and add it to
              // the context during realization.
              b->localRenames[c] = v->getName();
            }
          }
          continue;
        }
      }
      if ((c == stmt->getName() && hasDecorators) /* decorated recursive fns */ ||
          in(ctx->globalShadows, c)) {
        // log("-> {} / {}", stmt->getName(), c);
        stmt->items.insert(stmt->items.begin() + insertSize++, Param(cc));
      }
    }
  }

  // The decorated wrapper is a separate function and must resolve its own generics.
  std::vector<Param> origParams;
  Expr *origReturn = nullptr;
  if (decoratedMethod) {
    origParams = clone(stmt->items);
    origReturn = clone(stmt->getReturn());
  }

  bool canReuseNested =
      ctx->inFunction() && !hasDecorators && !stmt->hasAttribute(Attr::Overload) &&
      !stmt->hasAttribute(Attr::LLVM) && !startswith(stmt->getName(), "%_lambda") &&
      stmt->getName().find('.') == std::string::npos &&
      !stmt->getSrcInfo().file.empty();
  std::vector<Param> args;
  Stmt *suite = nullptr;
  Expr *ret = nullptr;
  std::vector<ClassType::Generic> explicits;
  std::shared_ptr<types::ClassType> baseType = nullptr;
  bool isGlobal = ctx->isGlobal();
  {
    // Set up the base
    TypeContext::BaseGuard br(ctx.get(), canonicalName);
    ctx->getBase()->func = stmt;

    // Parse arguments and add them to the context
    for (auto &a : *stmt) {
      auto [stars, varName] = a.getNameWithStars();
      auto name = ctx->generateCanonicalName(varName);

      // Mark as method if the first argument is self
      if (isClassMember && (stmt->hasAttribute(Attr::HasSelf) || deducedClass) &&
          a.getName() == "self")
        stmt->setAttribute(Attr::Method);

      // Handle default values
      auto defaultValue = a.getDefault();
      if (match(defaultValue,
                MOr(M<NoneExpr>(), M<IntExpr>(), M<BoolExpr>(), M<FloatExpr>(),
                    M<IdExpr>(), M<StringExpr>(), M<UnaryExpr>(M_, M<IntExpr>())))) {
        // Special case: all simple types and Nones are handled at call site
        // (as they are not mutable).
        if (match(defaultValue, M<NoneExpr>())) {
          if (match(a.getType(),
                    M<IdExpr>(MOr(StdlibTypes::Type, StdlibTypes::TypeTrait)))) {
            // Special case: `arg: type = None` -> `arg: type = NoneType
            defaultValue = N<IdExpr>(StdlibTypes::NoneType);
          } else {
            ; // Do nothing. NoneExpr will be handled later (we don't want it
              // to be converted to Optional call yet.)
          }
        } else {
          defaultValue = transform(defaultValue);
        }
      } else if (defaultValue) {
        if (!a.isValue()) {
          // Special case: generic defaults are evaluated as-is!
          defaultValue = transform(defaultValue);
        } else {
          canReuseNested = false;
          auto defName = fmt::format(".default.{}.{}", canonicalName, a.getName());
          auto nctx = std::make_shared<TypeContext>(ctx->cache);
          *nctx = *ctx;
          nctx->bases.pop_back();
          if (isClassMember) // class variable; go to the global context!
            nctx->bases.erase(nctx->bases.begin() + 1, nctx->bases.end());
          auto tv = TypecheckVisitor(nctx);
          if (cast<DictExpr>(defaultValue))
            if (auto *annotation = cast<IdExpr>(a.getType()))
              if (auto item = ctx->find(annotation->getValue()))
                if (extractType(item->getType())->is(StdlibTypes::FixedDict))
                  defaultValue->setExpectedType(getStdLibType(StdlibTypes::FixedDict));
          auto as = N<AssignStmt>(N<IdExpr>(defName), defaultValue,
                                  a.isValue() ? nullptr : a.getType());
          if (isClassMember) {
            preamble->addStmt(
                tv.transform(N<AssignStmt>(N<IdExpr>(defName), nullptr, nullptr)));
            registerGlobal(defName);
            as->setUpdate();
          } else if (isGlobal) {
            registerGlobal(defName);
          }
          auto das = tv.transform(as);
          prependStmts->push_back(das);
          // Default unbounds must be allowed to pass through
          // to support cases such as `a = []`
          auto f = ctx->forceFind(defName);
          for (auto &u : f->getType()->getUnbounds(false)) {
            // log("pass-through: {} / {}", stmt->getName(), u->debugString(2));
            u->getUnbound()->passThrough = true;
            stmt->setAttribute(Attr::AllowPassThrough);
          }
          defaultValue = tv.transform(N<IdExpr>(defName));
        }
      }
      args.emplace_back(std::string(stars, '*') + name, a.getType(), defaultValue,
                        a.status, a.kind);

      // Add generics to the context
      if (!a.isValue()) {
        if (auto *promoted = deducedClass ? in(deducedClass->deducedInitGenerics, varName)
                                          : nullptr) {
          auto *generic = extractType(*promoted)->getLink();
          auto val = generic->getStaticKind()
                         ? ctx->addVar(varName, name, generic->shared_from_this())
                         : ctx->addType(varName, name, instantiateTypeVar(generic));
          val->generic = true;
          auto g = generic->generalize(ctx->typecheckLevel);
          explicits.emplace_back(name, g, generic->id, g->getStaticKind());
          continue;
        }
        // Generic and static types
        auto generic = instantiateUnbound();
        auto typId = generic->getLink()->id;
        generic->genericName = varName;
        auto defType = transform(clone(a.getDefault()));
        if (auto st = getStaticGeneric(a.getType())) {
          auto val = ctx->addVar(varName, name, generic);
          val->generic = true;
          generic->staticKind = st;
          if (defType)
            generic->defaultType = extractType(defType)->shared_from_this();
        } else {
          if (match(a.getType(),
                    M<InstantiateExpr>(M<IdExpr>(StdlibTypes::TypeTrait), M_))) {
            // Parse TraitVar
            auto l = extractType(
                transformType(cast<InstantiateExpr>(a.getType())->front(), true));
            if (l->getLink() && l->getLink()->trait)
              generic->getLink()->trait = l->getLink()->trait;
            else
              generic->getLink()->trait =
                  std::make_shared<types::TypeTrait>(l->shared_from_this());
          }
          auto val = ctx->addType(varName, name, instantiateTypeVar(generic.get()));
          val->generic = true;
          if (defType)
            generic->defaultType = extractType(defType)->shared_from_this();
        }
        if (auto *capture = deducedCaptureType(varName))
          unify(generic.get(), extractType(capture));
        auto g = generic->generalize(ctx->typecheckLevel);
        if (startswith(varName, "$"))
          varName = varName.substr(1);
        explicits.emplace_back(name, g, typId, g->getStaticKind());
      }
    }

    // Prepare list of all generic types
    ClassType *parentClass = nullptr;
    if (isClassMember && stmt->hasAttribute(Attr::Method)) {
      // Get class generics (e.g., T for `class Cls[T]: def foo:`)
      auto aa = stmt->getAttribute<ir::StringValueAttribute>(Attr::ParentClass);
      parentClass = extractClassType(aa->value);
    }
    // Add function generics
    std::vector<TypePtr> generics;
    generics.reserve(explicits.size());
    for (const auto &i : explicits)
      generics.emplace_back(extractType(i.name)->shared_from_this());

    // Handle function arguments
    // Base type: `Function[[args,...], ret]`
    baseType = getFuncTypeBase(stmt->size() - explicits.size());
    ctx->typecheckLevel++;

    // Parse arguments to the context. Needs to be done after adding generics
    // to support cases like `foo(a: T, T: type)`
    for (auto &a : args) {
      a.type = transformType(a.getType(), true);
    }

    // Unify base type generics with argument types. Add non-generic arguments to the
    // context. Delayed to prevent cases like `def foo(a, b=a)`
    auto argType = extractClassGeneric(baseType.get())->getClass();
    for (int ai = 0, aj = 0; ai < stmt->size(); ai++) {
      if (!(*stmt)[ai].isValue())
        continue;
      auto [_, name] = (*stmt)[ai].getNameWithStars();
      if (auto *promoted = deducedClass ? in(deducedClass->deducedInitGenerics, name)
                                        : nullptr) {
        unify(extractClassGeneric(argType, aj), extractType(*promoted));
      } else if (auto *capture = deducedCaptureType(name)) {
        unify(extractClassGeneric(argType, aj), getUnderlyingStaticType(capture));
      } else if (!(*stmt)[ai].getType()) {
        generics.push_back(extractClassGeneric(argType, aj)->shared_from_this());
      } else if (startswith((*stmt)[ai].getName(), "*")) {
        // Special case: `*args: type` and `**kwargs: type`. Do not add this type to the
        // signature (as the real type is `Tuple[type, ...]`); it will be used during
        // call typechecking
        generics.push_back(extractClassGeneric(argType, aj)->shared_from_this());
      } else {
        unify(extractClassGeneric(argType, aj),
              extractType(transformType((*stmt)[ai].getType(), true)));
      }
      aj++;
    }

    // Parse the return type
    ret = transformType(stmt->getReturn(), true);
    auto retType = extractClassGeneric(baseType.get(), 1);
    if (ret) {
      // Fix for functions returning Literal types
      if (auto st = getStaticGeneric(ret))
        baseType->generics[1].staticKind = st;
      unify(retType, extractType(ret));
    } else {
      generics.push_back(unify(retType, instantiateUnbound())->shared_from_this());
    }
    ctx->typecheckLevel--;

    // Callable factory constraints can link a method generic to a class generic
    // (defaultdict.__new__). Generalizing the method must not mutate that outer slot.
    std::unordered_set<int> parentGenerics;
    if (parentClass)
      for (auto u : parentClass->getUnbounds(true))
        parentGenerics.insert(u->getLink()->id);
    // Generalize generics and remove them from the context
    for (const auto &g : generics) {
      for (auto &u : g->getUnbounds(false))
        if (u->getUnbound() && !in(parentGenerics, u->getUnbound()->id)) {
          u->getUnbound()->kind = LinkType::Generic;
        }
    }

    // Parse function body
    if (!stmt->hasAttribute(Attr::Internal) && !stmt->hasAttribute(Attr::C)) {
      if (stmt->hasAttribute(Attr::LLVM)) {
        suite = transformLLVMDefinition(stmt->getSuite()->firstInBlock());
      } else if (stmt->hasAttribute(Attr::C)) {
        // Do nothing
      } else if (!canReuseNested) {
        suite = clone(stmt->getSuite());
      }
    }
  }
  stmt->setAttribute(Attr::Module, ctx->getModuleInfo().path);

  std::string nestedReuseKey;
  if (canReuseNested) {
    nestedReuseKey =
        uniqueFunctionSignature(stmt, rootName, args, explicits, baseType.get());
    if ((canReuseNested = !nestedReuseKey.empty())) {
      if (auto existingIt = ctx->cache->nestedFunctions.find(nestedReuseKey);
          existingIt != ctx->cache->nestedFunctions.end()) {
        const auto &existingCanonical = existingIt->second;
        auto &existingFn = ctx->cache->functions.at(existingCanonical);
        ctx->addFunc(stmt->name, existingFn.rootName, existingFn.type);
        ctx->addFunc(existingCanonical, existingCanonical, existingFn.type);
        getClass(VAR_CLASS_TOPLEVEL)->methods[stmt->getName()] = existingFn.rootName;
        resultStmt = existingFn.ast;
        return;
      }
    }
    if (!suite && !stmt->hasAttribute(Attr::Internal) && !stmt->hasAttribute(Attr::C))
      suite = clone(stmt->getSuite());
  }

  // Make function AST and cache it for later realization
  auto f = N<FunctionStmt>(canonicalName, ret, args, suite, std::vector<Expr *>{},
                           stmt->isAsync());
  f->cloneAttributesFrom(stmt);
  prepareCallLayout(f);
  auto &fn = ctx->cache->functions[canonicalName] =
      Cache::Function{ctx->getModulePath(),
                      rootName,
                      f,
                      nullptr,
                      origStmt,
                      ctx->getModule().empty() && ctx->isGlobal()};
  f->setDone();
  auto aa = stmt->getAttribute<ir::StringValueAttribute>(Attr::ParentClass);
  auto parentClass = aa ? extractClassType(aa->value) : nullptr;

  // Construct the type
  auto funcTyp = std::make_shared<types::FuncType>(baseType.get(), fn.ast, explicits);
  funcTyp->setSrcInfo(getSrcInfo());
  if (isClassMember && stmt->hasAttribute(Attr::Method)) {
    funcTyp->funcParent = parentClass->shared_from_this();
  }
  funcTyp = std::static_pointer_cast<types::FuncType>(
      funcTyp->generalize(ctx->typecheckLevel));
  fn.type = funcTyp;

  auto &overloads = ctx->cache->overloads[rootName];
  if (rootName == StdlibTypes::Tuple + ".__new__") {
    overloads.insert(std::ranges::upper_bound(
                         overloads, canonicalName,
                         [&](const auto &a, const auto &b) {
                           return getFunction(a)->getType()->funcGenerics.size() <
                                  getFunction(b)->getType()->funcGenerics.size();
                         }),
                     canonicalName);
  } else if (!decoratedMethod) {
    overloads.push_back(canonicalName);
  }

  if (!decoratedMethod)
    ctx->addFunc(stmt->name, rootName, funcTyp);
  ctx->addFunc(canonicalName, canonicalName, funcTyp);
  if (!decoratedMethod && (stmt->hasAttribute(Attr::Overload) || isClassMember)) {
    ctx->remove(stmt->name); // first overload will handle it!
  }

  if (canReuseNested)
    ctx->cache->nestedFunctions[nestedReuseKey] = canonicalName;

  // Special method handling
  if (isClassMember && !decoratedMethod) {
    auto m = getClassMethod(parentClass, getUnmangledName(canonicalName));
    bool found = false;
    for (auto &i : getOverloads(m))
      if (i == canonicalName) {
        getFunction(i)->type = funcTyp;
        found = true;
        break;
      }
    seqassert(found, "cannot find matching class method for {}", canonicalName);
  } else if (!isClassMember) {
    // Hack so that we can later use same helpers for class overloads
    getClass(VAR_CLASS_TOPLEVEL)->methods[stmt->getName()] = rootName;
  }

  // Ensure that functions with @C, @force_realize, and @export attributes can be
  // realized
  if (stmt->hasAttribute(Attr::ForceRealize) || stmt->hasAttribute(Attr::Export) ||
      (stmt->hasAttribute(Attr::C) && !stmt->hasAttribute(Attr::CVarArg))) {
    if (!funcTyp->canRealize())
      E(Error::FN_REALIZE_BUILTIN, stmt);
  }

  // Expression to be used if function binding is modified by captures or decorators
  Expr *finalExpr = nullptr;
  // Parse remaining decorators
  for (auto i = stmt->decorators.size(); i-- > 0;) {
    if (stmt->decorators[i]) {
      // Replace each decorator with `decorator(finalExpr)` in the reverse order
      if (finalExpr) {
        finalExpr = N<CallExpr>(stmt->decorators[i], finalExpr);
      } else {
        auto id = N<IdExpr>(canonicalName);
        id->setAttribute(Attr::ExprDoNotRealize);
        finalExpr = N<CallExpr>(stmt->decorators[i], id);
      }
    }
  }
  if (finalExpr) {
    auto a = N<AssignStmt>(N<IdExpr>(stmt->getName()), finalExpr);
    if (isClassMember) { // class method decorator
      auto nctx = std::make_shared<TypeContext>(ctx->cache);
      *nctx = *ctx;
      nctx->bases.pop_back();
      nctx->bases.erase(nctx->bases.begin() + 1, nctx->bases.end()); // global context
      auto tv = TypecheckVisitor(nctx);

      auto defName = ctx->generateCanonicalName(stmt->getName());
      preamble->addStmt(
          tv.transform(N<AssignStmt>(N<IdExpr>(defName), nullptr, nullptr)));
      registerGlobal(defName);
      a->setUpdate();

      cast<IdExpr>(a->getLhs())->value = defName;
      const bool hasSelf = !stmt->hasAttribute(Attr::StaticMethod) &&
                           !origParams.empty() &&
                           origParams.front().getName() == "self" &&
                           isId(origParams.front().getType(), "Self");
      std::vector<CallArg> args;
      for (const auto &arg : origParams) {
        auto [stars, name] = arg.getNameWithStars();
        // The decorated method must infer Self
        if (hasSelf && arg.isGeneric() && name == "Self")
          continue;
        auto *value = N<IdExpr>(name);
        if (stars == 2)
          args.push_back(N<KeywordStarExpr>(value));
        else if (stars == 1)
          args.push_back(N<StarExpr>(value));
        else if (arg.kind == Param::KeywordOnly)
          args.emplace_back(name, value);
        else
          args.push_back(value);
      }
      Stmt *newFunc = N<FunctionStmt>(
          stmt->getName(), origReturn, std::move(origParams),
          N<SuiteStmt>(N<ReturnStmt>(N<CallExpr>(N<IdExpr>(defName), args))),
          std::vector<Expr *>{}, stmt->isAsync());
      for (auto attr :
           {Attr::HasSelf, Attr::Method, Attr::StaticMethod, Attr::Property})
        if (stmt->hasAttribute(attr))
          newFunc->setAttribute(attr);
      newFunc = transform(newFunc);
      resultStmt = N<SuiteStmt>(f, N<SuiteStmt>(transform(a), newFunc));
    } else {
      resultStmt = N<SuiteStmt>(f, transform(a));
    }
  } else {
    resultStmt = f;
  }
}

/// Transform Python code blocks.
/// @example
///   ```@python
///      def foo(x: int, y) -> int:
///        [code]
///   ``` -> ```
///      pyobj._exec("def foo(x, y): [code]")
///      from python import __main__.foo(int, _) -> int
///   ```
Stmt *TypecheckVisitor::transformPythonDefinition(const std::string &name,
                                                  const std::vector<Param> &args,
                                                  Expr *ret, Stmt *codeStmt) {
  seqassert(codeStmt && cast<ExprStmt>(codeStmt) &&
                cast<StringExpr>(cast<ExprStmt>(codeStmt)->getExpr()),
            "invalid Python definition");

  auto code = cast<StringExpr>(cast<ExprStmt>(codeStmt)->getExpr())->getValue();
  std::vector<std::string> pyargs;
  pyargs.reserve(args.size());
  for (const auto &a : args)
    pyargs.emplace_back(a.getName());
  code = fmt::format("def {}({}):\n{}\n", name, join(pyargs, ", "), code);
  return transform(N<SuiteStmt>(
      N<ExprStmt>(N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::PyObject), "_exec"),
                              N<StringExpr>(code))),
      N<ImportStmt>(N<IdExpr>("python"), N<DotExpr>(N<IdExpr>("__main__"), name),
                    clone(args), ret ? clone(ret) : N<IdExpr>(StdlibTypes::PyObject))));
}

/// Transform LLVM functions.
/// @example
///   ```@llvm
///      def foo(x: int) -> float:
///        [code]
///   ``` -> ```
///      def foo(x: int) -> float:
///        StringExpr("[code]")
///        SuiteStmt(referenced_types)
///   ```
/// As LLVM code can reference types and static expressions in `{=expr}` blocks,
/// all block expression will be stored in the `referenced_types` suite.
/// "[code]" is transformed accordingly: each `{=expr}` block will
/// be replaced with `{}` so that @c fmt::format can fill the gaps.
/// Note that any brace (`{` or `}`) that is not part of a block is
/// escaped (e.g. `{` -> `{{` and `}` -> `}}`) so that @c fmt::format can process them.
Stmt *TypecheckVisitor::transformLLVMDefinition(Stmt *codeStmt) {
  StringExpr *codeExpr;
  auto m = match(codeStmt, M<ExprStmt>(MVar<StringExpr>(codeExpr)));
  seqassert(m, "invalid LLVM definition");
  auto code = codeExpr->getValue();
  /// Remove docstring (if any)
  size_t start = 0;
  while (start < code.size() && std::isspace(code[start]))
    start++;
  if (startswith(code.substr(start), "\"\"\"")) {
    start += 3;
    bool found = false;
    while (start < code.size() - 2) {
      if (code[start] == '"' && code[start + 1] == '"' && code[start + 2] == '"') {
        found = true;
        start += 3;
        break;
      }
      start++;
    }
    if (found) {
      code = code.substr(start);
    }
  }

  std::vector<Stmt *> items;
  std::string finalCode;
  items.push_back(nullptr);

  // Parse LLVM code and look for expression blocks that start with `{=`
  int braceCount = 0, braceStart = 0;
  for (int i = 0; i < code.size(); i++) {
    if (i < code.size() - 1 && code[i] == '\\' && code[i + 1] == '\n') {
      code[i] = code[i + 1] = ' ';
    }
    if (i < code.size() - 1 && code[i] == '{' && code[i + 1] == '=') {
      if (braceStart <= i)
        finalCode += escapeFStringBraces(code, braceStart, i - braceStart) + '{';
      if (!braceCount) {
        braceStart = i + 2;
        braceCount++;
      } else {
        E(Error::FN_BAD_LLVM, getSrcInfo());
      }
    } else if (braceCount && code[i] == '}') {
      braceCount--;
      std::string exprCode = code.substr(braceStart, i - braceStart);
      auto offset = getSrcInfo();
      offset.col += i;
      auto exprOrErr = parseExpr(ctx->cache, exprCode, offset);
      if (!exprOrErr)
        throw exc::ParserException(exprOrErr.takeError());
      auto expr = exprOrErr->first;
      items.push_back(N<ExprStmt>(expr));
      braceStart = i + 1;
      finalCode += '}';
    }
  }
  if (braceCount)
    E(Error::FN_BAD_LLVM, getSrcInfo());
  if (braceStart != code.size())
    finalCode += escapeFStringBraces(code, braceStart,
                                     static_cast<int>(code.size()) - braceStart);
  items[0] = N<ExprStmt>(N<StringExpr>(finalCode));
  return N<SuiteStmt>(items);
}

/// Fetch a decorator canonical name. The first pair member indicates if a decorator is
/// actually an attribute (a function with `@__attribute__`).
std::tuple<bool, std::string, std::string> TypecheckVisitor::getDecorator(Expr *e) {
  auto dt = transform(clone(e));
  dt = getHeadExpr(dt);
  if (auto id = cast<IdExpr>(cast<CallExpr>(dt) ? cast<CallExpr>(dt)->getExpr() : dt)) {
    auto ci = ctx->find(id->getValue(), getTime());
    if (ci && ci->isFunc()) {
      auto fn = ci->getType()->getFunc()->ast->getName();
      auto f = getFunction(fn);
      if (!f) {
        if (auto o = in(ctx->cache->overloads, fn)) {
          if (o->size() == 1)
            f = getFunction(o->front());
        }
      }
      if (f) {
        // Special case: Id to Call
        if (f->ast->hasAttribute(Attr::Attribute) && cast<IdExpr>(dt))
          dt = transform(N<CallExpr>(dt));
        return {f->ast->hasAttribute(Attr::Attribute), fn,
                dt->isDone() ? id->getValue() : ""};
      }
    }
  }
  return {false, "", ""};
}

/// Generate and return `Function[Tuple[args...], ret]` type
std::shared_ptr<ClassType> TypecheckVisitor::getFuncTypeBase(size_t nargs) {
  auto baseType = instantiateType(getStdLibType(StdlibTypes::Function));
  unify(extractClassGeneric(baseType->getClass()),
        instantiateType(generateTuple(nargs, false)));
  return std::static_pointer_cast<types::ClassType>(baseType);
}

std::string TypecheckVisitor::uniqueFunctionSignature(
    const FunctionStmt *stmt, const std::string &rootName,
    const std::vector<Param> &args,
    const std::vector<types::ClassType::Generic> &explicits,
    types::ClassType *baseType) const {
  // TODO: refactor/rewrite/rethink

  bool valid = true;
  std::unordered_map<int, int> linkIds;
  std::function<void(Type *, std::string &)> normType = [&](Type *t, std::string &out) {
    if (!t) {
      out += "!";
      return;
    }
    t = t->follow();
    if (auto *l = t->getLink()) {
      if (l->kind == LinkType::Unbound) {
        valid = false;
        return;
      }
      auto [it, inserted] = linkIds.emplace(l->id, static_cast<int>(linkIds.size()));
      out += fmt::format("#{},{}", it->second, static_cast<int>(l->staticKind));
      if (l->trait) {
        out += ":";
        normType(l->trait.get(), out);
      }
      if (l->defaultType) {
        out += "=";
        normType(l->defaultType.get(), out);
      }
    } else if (auto *s = t->getStatic()) {
      out += s->realizedName();
    } else if (auto *c = t->getClass()) {
      out += c->name;
      out += "[";
      for (auto &g : c->generics) {
        normType(g.type.get(), out);
        out += ",";
      }
      if (auto *f = c->getFunc()) {
        out += ";";
        if (f->ast)
          out += f->ast->getName();
        out += ";";
        for (auto &g : f->funcGenerics) {
          normType(g.type.get(), out);
          out += ",";
        }
        if (f->funcParent) {
          out += "@";
          normType(f->funcParent.get(), out);
        }
      }
      out += "]";
    }
  };

  const auto &si = stmt->getSrcInfo();
  std::string key = fmt::format("{}|{}|{}:{}:{}:{}", ctx->getModule(),
                                ctx->getBaseName(), si.file, si.line, si.col, si.len);
  if (auto *fa = stmt->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)) {
    key += "|FA:";
    for (const auto &[k, v] : sorted_view(fa->attributes))
      key += fmt::format("{}={};", k, v);
  }
  if (auto *b = stmt->getAttribute<BindingsAttribute>(Attr::Bindings);
      b && !b->localRenames.empty()) {
    key += "|LR:";
    for (const auto &[k, v] : sorted_view(b->localRenames))
      key += fmt::format("{}={};", k, v == rootName ? "<self>" : v);
  }
  key += "|P:";
  for (size_t i = 0; i < args.size(); i++) {
    key +=
        fmt::format("{}:{}:{}:", (*stmt)[i].getName(), static_cast<int>(args[i].status),
                    static_cast<int>(args[i].kind));
    if (auto *dv = args[i].getDefault()) {
      key += dv->toString();
      if (dv->getType()) {
        key += ":";
        normType(dv->getType(), key);
      }
    }
    key += ";";
  }
  key += "|G:";
  for (const auto &g : explicits) {
    key += fmt::format("{}:", static_cast<int>(g.staticKind));
    normType(g.type.get(), key);
    key += ";";
  }
  key += "|T:";
  auto genBase = baseType->generalize(ctx->typecheckLevel);
  normType(genBase.get(), key);
  return valid ? key : "";
}

} // namespace codon::ast

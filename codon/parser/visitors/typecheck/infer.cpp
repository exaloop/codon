// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "codon/cir/attribute.h"
#include "codon/cir/llvm/llvm.h"
#include "codon/cir/type.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/translate/translate.h"
#include "codon/parser/visitors/typecheck/typecheck.h"
#include "codon/util/compile_profile.h"

using namespace codon::error;

constexpr int MAX_TYPECHECK_ITER = 1000;

namespace codon::ast {

using namespace types;

/// Unify types a (passed by reference) and b.
/// Destructive operation as it modifies both a and b. If types cannot be unified, raise
/// an error.
/// @param a Type (by reference)
/// @param b Type
/// @return a
Type *TypecheckVisitor::unify(Type *a, Type *b) const {
  seqassert(a, "lhs is nullptr");
  if (!((*a) << b)) {
    E(Error::TYPE_UNIFY, getSrcInfo(), a->prettyString(), b->prettyString());
    return nullptr;
  }
  return a;
}

/// Select a nullable target without committing unresolved payloads or coercing values.
/// Ordinary wrapping/unification still checks payload compatibility at each use.
TypePtr TypecheckVisitor::joinNullableTypes(Type *left, Type *right) {
  if (left->getStatic())
    left = left->getStatic()->getNonStaticType();
  if (right->getStatic())
    right = right->getStatic()->getNonStaticType();
  if (right->is(StdlibTypes::Optional))
    return right->shared_from_this();
  if (left->is(StdlibTypes::Optional))
    return left->shared_from_this();
  if (!left->is(StdlibTypes::NoneType) && !right->is(StdlibTypes::NoneType))
    return nullptr;
  auto member = left->is(StdlibTypes::NoneType) ? right : left;
  if (member->is(StdlibTypes::NoneType))
    return member->shared_from_this();
  return instantiateType(getStdLibType(StdlibTypes::Optional), {member});
}

/// Infer all types within a Stmt *. Implements the LTS-DI typechecking.
Stmt *TypecheckVisitor::inferTypes(Stmt *result, bool sweepForceRealize) {
  if (!result)
    return nullptr;

  // Ensure that realizations do not interact with outer narrowings
  struct NarrowingStateGuard {
    std::shared_ptr<TypeContext> ctx;
    TypeContext::NarrowingMap savedNarrowings;
    std::unordered_map<const Expr *, TypeContext::ConditionFacts> savedCondFacts;
    std::unordered_map<const Stmt *, TypeContext::StmtNarrowingEffect> savedStmtEffects;
    TypeContext::StmtNarrowingEffect *savedActiveEffect;
    TypeContext::NarrowingMap *savedGuardUndo;

    explicit NarrowingStateGuard(std::shared_ptr<TypeContext> c)
        : ctx(std::move(c)), savedNarrowings(std::move(ctx->state.narrowings)),
          savedCondFacts(std::move(ctx->state.condFacts)),
          savedStmtEffects(std::move(ctx->state.stmtEffects)),
          savedActiveEffect(ctx->state.activeStmtEffect),
          savedGuardUndo(ctx->state.guardUndo) {
      ctx->state.narrowings.clear();
      ctx->state.condFacts.clear();
      ctx->state.stmtEffects.clear();
      ctx->state.activeStmtEffect = nullptr;
      ctx->state.guardUndo = nullptr;
    }
    ~NarrowingStateGuard() {
      ctx->state.narrowings = std::move(savedNarrowings);
      ctx->state.condFacts = std::move(savedCondFacts);
      ctx->state.stmtEffects = std::move(savedStmtEffects);
      ctx->state.activeStmtEffect = savedActiveEffect;
      ctx->state.guardUndo = savedGuardUndo;
    }
  } narrowingGuard(ctx);

  for (ctx->getBase()->iteration = 1;; ctx->getBase()->iteration++) {
    LOG_TYPECHECK("[iter] {} :: {}", ctx->getBase()->name, ctx->getBase()->iteration);
    if (ctx->getBase()->iteration >= MAX_TYPECHECK_ITER) {
      // log("-> {}", result->toString(2));
      ParserErrors errors;
      errors.addError(
          {ErrorMessage{fmt::format("cannot typecheck '{}' in reasonable time",
                                    ctx->getBase()->name.empty()
                                        ? "toplevel"
                                        : getUnmangledName(ctx->getBase()->name)),
                        result->getSrcInfo()}});
      for (auto &error : findTypecheckErrors(result))
        errors.addError(error);
      throw exc::ParserException(errors);
    }

    // Keep iterating until:
    //   (1) success: the statement is marked as done; or
    //   (2) failure: no expression or statements were marked as done during an
    //                iteration (i.e., changedNodes is zero)
    ctx->state.typecheckLevel++;
    auto changedNodes = ctx->state.changedNodes;
    ctx->state.changedNodes = 0;
    auto returnEarly = ctx->state.returnEarly;
    ctx->state.returnEarly = false;
    ctx->state.narrowings.clear();
    ctx->state.activeStmtEffect = nullptr;
    auto tv = TypecheckVisitor(ctx, preamble);
    result = tv.transform(result);
    auto base = ctx->getBase();
    // Join reached returns before wrapping them; early unification with NoneType
    // would prevent later value returns from establishing an optional.
    if (base->inferReturnType && !base->returnStatements.empty()) {
      TypePtr first, inferred;
      bool hasEmptyReturn = false, hasUnknown = false;
      for (const auto &[statement, bare] : base->returnStatements) {
        auto returned = statement->getExpr()->getType();
        hasEmptyReturn |= bare;
        if (returned->getUnbound()) {
          hasUnknown = true;
        } else {
          if (!first)
            first = returned->shared_from_this();
          if (!inferred)
            inferred = returned->shared_from_this();
          else if (auto nullable = joinNullableTypes(inferred.get(), returned))
            inferred = nullable;
        }
      }
      if (inferred && (!inferred->is(StdlibTypes::NoneType) || !hasUnknown)) {
        // Bare returns retain their existing checks (return_none_err_1/2).
        unify(base->returnType.get(), hasEmptyReturn ? first.get() : inferred.get());
        base->inferReturnType = false;
        base->returnStatements.clear();
        ctx->state.changedNodes++;
      }
    }
    std::swap(ctx->state.changedNodes, changedNodes);
    std::swap(ctx->state.returnEarly, returnEarly);
    ctx->state.typecheckLevel--;

    if (sweepForceRealize && ctx->getBase()->iteration == 1) {
      // Realize all @force_realize functions
      // Copy keys to avoid modifications during the iteration (#768)
      auto copied = sorted_view(ctx->cache->functions);
      for (const auto &[fn, _] : copied) {
        auto &f = ctx->cache->functions[fn];
        auto ast = f.ast;
        if (f.type && f.realizations.empty() &&
            (ast->hasAttribute(Attr::ForceRealize) || ast->hasAttribute(Attr::Export) ||
             (ast->hasAttribute(Attr::C) && !ast->hasAttribute(Attr::CVarArg)))) {
          seqassert(f.type->canRealize(), "cannot realize {}", fn);
          LOG_REALIZE("[force_realize] {}", f.getType()->debugString(2));
          realize(instantiateType(f.getType()));
          seqassert(!f.realizations.empty(), "cannot realize {}", fn);
        }
      }
    }

    if (result->isDone()) {
      break;
    } else if (changedNodes) {
      continue;
    } else {
      // Special case: nothing was changed, however there are unbound types that have
      // default values (e.g., generics with default values). Unify those types with
      // their default values and then run another round to see if anything changed.
      bool anotherRound = false;
      // Special case: return type might have default as well
      if (auto t = ctx->getBase()->returnType) {
        ctx->getBase()->pendingDefaults[0].insert(t);
      }
      // First unify "explicit" generics (whose default type is explicit),
      // then "implicit" ones (whose default type is compiler generated,
      // e.g. compiler-generated variable placeholders with default NoneType)
      for (auto &unbounds : ctx->getBase()->pendingDefaults | std::views::values) {
        if (!unbounds.empty()) {
          for (const auto &unbound : unbounds) {
            if (auto u = unbound->getLink()) {
              types::Type::Unification undo;
              if (u->defaultType) {
                if (u->defaultType->getClass()) { // type[...]
                  if (u->unify(extractClassType(u->defaultType.get()), &undo) >= 0) {
                    anotherRound = true;
                  } else {
                    undo.undo();
                  }
                } else { // generic
                  if (u->unify(u->defaultType.get(), &undo) >= 0) {
                    anotherRound = true;
                  } else {
                    undo.undo();
                  }
                }
              }
            }
          }
          unbounds.clear();
          if (anotherRound)
            break;
        }
      }
      if (anotherRound)
        continue;
      // Nothing helps. Return nullptr.
      return nullptr;
    }
  }

  return result;
}

/// Realize the type of an expression, except for class values in type annotations.
types::Type *TypecheckVisitor::realizeExprType(types::Type *type) {
  if (ctx->state.deferTypeRealization && type && type->is(StdlibTypes::Type))
    return nullptr;
  return realize(type);
}

/// Realize a type and create IR type stub. If type is a function type, also realize the
/// underlying function and generate IR function stub.
/// @return realized type or nullptr if the type cannot be realized
types::Type *TypecheckVisitor::realize(types::Type *typ) {
  if (!typ || !typ->canRealize()) {
    return nullptr;
  }

  try {
    if (auto f = typ->getFunc()) {
      // Cache::CTimer t(ctx->cache, f->realizedName());
      if (auto ret = realizeFunc(f)) {
        // Needed for return type unification
        unify(f->getRetType(), extractClassGeneric(ret, 1));
        return ret;
      }
    } else if (auto c = typ->getClass()) {
      auto t = realizeType(c);
      return t;
    }
  } catch (exc::ParserException &exc) {
    seqassert(!exc.getErrors().empty(), "empty error trace");
    auto &bt = exc.getErrors().back();
    if (bt.front().getErrorCode() == Error::MAX_REALIZATION)
      throw;
    if (auto f = typ->getFunc()) {
      if (f->ast->hasAttribute(Attr::HiddenFromUser)) {
        bt.back().setSrcInfo(getSrcInfo());
      } else {
        std::vector<std::string> args;
        for (size_t i = 0, ai = 0, gi = 0; i < f->ast->size(); i++) {
          auto [ns, n] = (*f->ast)[i].getNameWithStars();
          args.push_back(fmt::format(
              "{}{}: {}", std::string(ns, '*'), getUserFacingName(n),
              (*f->ast)[i].isGeneric() ? extractFuncGeneric(f, gi++)->prettyString()
                                       : extractFuncArgType(f, ai++)->prettyString()));
        }
        auto name = f->ast->name;
        std::string name_args;
        if (startswith(name, "%_import_")) {
          for (auto &i : ctx->cache->imports | std::views::values)
            if (getMangledFunc("", i.importVar + "_call", 0, 0, /* noCore */ true) ==
                name) {
              name = i.name;
              break;
            }
          name = fmt::format("<import {}>", name);
        } else {
          name = getUserFacingName(f->ast->getName());
          name_args = fmt::format("({})", join(args, ", "));
        }
        bt.addMessage(fmt::format("during the realization of {}{}", name, name_args),
                      getSrcInfo());
      }
    } else {
      bt.addMessage(fmt::format("during the realization of {}", typ->prettyString()),
                    getSrcInfo());
    }
    throw;
  }
  return nullptr;
}

/// Realize a type and create IR type stub.
/// @return realized type or nullptr if the type cannot be realized
types::Type *TypecheckVisitor::realizeType(types::ClassType *type) {
  if (!type || !type->canRealize())
    return nullptr;
  // Check if the type fields are all initialized
  // (sometimes that's not the case: e.g., `class X: x: List[X]`)

  // generalize generics to ensure that they do not get unified later!
  if (type->is(StdlibTypes::UnrealizedType))
    type->generics[0].type = extractClassGeneric(type)->generalize(0);

  if (type->is(StdlibTypes::NTuple)) {
    auto n = std::max(static_cast<int64_t>(0), getIntLiteral(type));
    auto tt = extractClassGeneric(type, 1)->getClass();
    std::vector<ClassType::Generic> generics;
    auto t = instantiateType(generateTuple(n * tt->generics.size()));
    for (size_t i = 0, j = 0; i < n; i++)
      for (const auto &ttg : tt->generics) {
        unify(t->generics[j].getType(), ttg.getType());
        generics.push_back(t->generics[j]);
        j++;
      }
    type->name = StdlibTypes::Tuple;
    type->generics = generics;
    type->_rn = "";
  }

  // Check if the type was already realized
  auto rn = type->ClassType::realizedName();
  auto cls = getClass(type);
  if (auto r = in(cls->realizations, rn)) {
    return (*r)->type->getClass();
  }

  auto realized = type->getClass();
  auto fields = getClassFields(realized);
  if (!cls->ast)
    return nullptr; // not yet done!
  codon::CompileProfiler::TCTypeScope profileScope(rn, type->name);
  const bool deduce = cls->ast->hasAttribute(Attr::ClassDeduce);
  if (deduce && !cls->ast->isDone())
    return nullptr; // The constructor may call methods declared later in the class.
  auto fTypes = getClassFieldTypes(realized);
  for (auto &field : fTypes) {
    if (!field)
      return nullptr;
  }

  if (auto s = type->getStatic())
    realized =
        s->getNonStaticType()->getClass(); // do not cache static but its root type!

  // Realize generics
  if (!type->is(StdlibTypes::UnrealizedType))
    for (auto &e : realized->generics) {
      if (!realize(e.getType()))
        return nullptr;
      if (e.type->getFunc() && !e.type->getFunc()->getRetType()->canRealize())
        return nullptr;
    }

  // Check base arguments before finishing the realization:
  // a base can still have unresolved generics even when the subclass itself has none.
  std::vector<std::shared_ptr<ClassType>> bases;
  const auto &mros = getClass(realized)->mro;
  for (size_t i = 1; i < mros.size(); i++) {
    // Generics are not yet generalized when parsing methods.
    auto g = mros[i]->generalize(0);
    auto mt = instantiateType(g->getClass(), realized);
    if (!mt->canRealize()) {
      if (mt->hasUnbounds(true))
        E(Error::CUSTOM, getSrcInfo(),
          "cannot resolve generic arguments of base class '{}'",
          getUserFacingName(mt->name));
      return nullptr; // A base argument may refer to a class still being defined.
    }
    bases.push_back(std::move(mt));
  }

  // Realizations should always be visible, so add them to the toplevel
  rn = type->ClassType::realizedName();
  auto rt = std::static_pointer_cast<ClassType>(realized->generalize(0));
  rt->freeze();
  auto val = std::make_shared<TypecheckItem>(rn, "", ctx->getModule(), rt);
  if (!val->type->is(StdlibTypes::Type) || isMetaclassType(val->type.get()))
    val->type = instantiateTypeVar(realized);
  // The zero-argument metaclass must not replace the type[T] compiler template.
  if (!isMetaclassType(type))
    ctx->addAlwaysVisible(val, true);
  auto realization = getClass(realized)->realizations[rn] =
      std::make_shared<Cache::Class::ClassRealization>();
  realization->type = rt;
  realization->id = ++ctx->cache->classRealizationCnt;
  realization->bases = std::move(bases);

  // Create LLVM stub
  auto lt = makeIRType(realized);

  // Publish the per-specialization field slots before typechecking __init__.
  for (size_t i = 0; i < fields.size(); ++i) {
    const auto &field = fields[i];
    if (!field.type && field.baseClass != realized->name)
      for (const auto &base : realization->bases)
        if (field.baseClass == base->name) {
          fTypes[i] = instantiateClassField(field, base.get());
          break;
        }
    realization->fields.emplace_back(field.name, fTypes[i]);
  }
  if (deduce) {
    auto inits = findMethod(realized, "__init__");
    seqassert(!inits.empty(), "missing __init__ for {}", *realized);
    auto init = instantiateType(inits.front(), realized);
    unify(extractFuncArgType(init.get()), realized);
    // Typecheck init (if it was not already) to get fields!
    if (!realize(init.get()))
      E(Error::CUSTOM, getSrcInfo(), "cannot infer fields of '{}' from __init__",
        realized->prettyString());
    for (size_t i = 0; i < fields.size(); ++i)
      if (!fields[i].type && fields[i].baseClass == realized->name &&
          fTypes[i]->getUnbound())
        // Keep the old fallback for unreachable assignments. Initialization is
        // checked separately on all paths where __init__ can return.
        unify(fTypes[i].get(), getStdLibType(StdlibTypes::NoneType));
  }

  // Realize fields
  if (auto *ir = cast<ir::RefType>(lt)) {
    std::vector<ir::Type *> typeArgs;          // needed for IR
    std::vector<std::string> names;            // needed for IR
    std::map<std::string, SrcInfo> memberInfo; // needed for IR
    typeArgs.reserve(fTypes.size());
    names.reserve(fTypes.size());
    for (size_t i = 0; i < fTypes.size(); i++) {
      if (!realize(fTypes[i].get())) {
        // realize(fTypes[i].get());
        E(Error::TYPE_CANNOT_REALIZE_ATTR, getSrcInfo(), fields[i].name,
          realized->prettyString());
      }
      names.emplace_back(fields[i].name);
      typeArgs.emplace_back(makeIRType(fTypes[i]->getClass()));
      memberInfo[fields[i].name] = fTypes[i]->getSrcInfo();
    }
    // Set IR attributes
    if (!names.empty()) {
      ir->getContents()->realize(typeArgs, names);
      ir->setAttribute(std::make_unique<ir::MemberAttribute>(memberInfo));
      ir->getContents()->setAttribute(
          std::make_unique<ir::MemberAttribute>(memberInfo));
    }
  } else if (!realized->isRecord() || realized->is(StdlibTypes::String) ||
             realized->is(StdlibTypes::Bytes)) {
    for (size_t i = 0; i < fTypes.size(); i++) {
      if (!realize(fTypes[i].get())) {
        E(Error::TYPE_CANNOT_REALIZE_ATTR, getSrcInfo(), fields[i].name,
          realized->prettyString());
      }
    }
  }
  for (const auto &field : fields) {
    auto *owner = lt;
    for (auto *base : lt->getRuntimeInfo()->mro) {
      if (base->getAstType()->getClass()->name == field.baseClass) {
        owner = base;
        break;
      }
    }
    lt->getRuntimeInfo()->fieldOwners.push_back(owner);
  }

  return rt.get();
}

types::Type *TypecheckVisitor::realizeFunc(types::FuncType *type, bool force) {
  auto module = type->ast->getAttribute<ir::StringValueAttribute>(Attr::Module)->value;
  auto &realizations = getFunction(type->getFuncName())->realizations;
  auto imp = getImport(module);
  auto realizedKey = type->realizedName();
  if (auto r = in(realizations, realizedKey)) {
    if (!force) {
      if (!(*r)->ast && !(*r)->getType()->getRetType()->canRealize())
        ctx->getBase()->recursiveDependencies.insert((*r)->type);
      return (*r)->getType();
    }
  }

  // We have deferred realization: if this exact realization already failed due to
  // unresolved recursive dependencies at the current progress epoch (i.e. no
  // new types, functions, or return types have resolved since), bail out immediately
  // (don't attempt to do all checking/cloning in vain).
  if (!force) {
    if (auto defIt = ctx->cache->deferredRealizations.find(realizedKey);
        defIt != ctx->cache->deferredRealizations.end()) {
      bool stillBlocked = false;
      for (const auto &dep : defIt->second) {
        if (!dep->getFunc()->getRetType()->canRealize()) {
          // Propagate dependencies
          ctx->getBase()->recursiveDependencies.insert(dep);
          stillBlocked = true;
        }
      }
      if (stillBlocked)
        return nullptr;
      // We are good, remove it and continue
      ctx->cache->deferredRealizations.erase(defIt);
    }
  }

  llvm::TimeTraceScope trace("Codon Realize Function",
                             [&] { return type->getFuncName(); });
  codon::CompileProfiler::TCFuncScope profileScope(realizedKey, type->getFuncName());
  auto oldCtx = this->ctx;
  this->ctx = imp->ctx;

  bool isImport = isImportFn(type->getFuncName());
  auto *bindingsAttr = type->ast->getAttribute<BindingsAttribute>(Attr::Bindings);
  bool hasBindings = bindingsAttr && (!bindingsAttr->captures.empty() ||
                                      !bindingsAttr->localRenames.empty());

  // Trivial no-AST functions (@__internal__ / bodyless @C without special AST
  // generation) skip checkpointing, scope/base-stack setup, clean_clone, generic
  // injection, and early realization registration when arg & return types are ready.
  bool isTrivialNoAst =
      !isImport && !force && !hasBindings &&
      (type->ast->hasAttribute(Attr::Internal) ||
       (!type->ast->getSuite() && type->ast->hasAttribute(Attr::C))) &&
      !type->ast->hasAttribute(Attr::AutoGenerated) && !type->hasUnbounds(false) &&
      type->getRetType()->canRealize();
  // Imports have no function block / frame as they are treated as toplevel code
  bool pushFrame = !isImport && !isTrivialNoAst;

  if (!isTrivialNoAst) {
    ctx->prepareCheckpoint();
    if (ctx->getRealizationDepth() > MAX_REALIZATION_DEPTH) {
      E(Error::MAX_REALIZATION, getSrcInfo(), getUserFacingName(type->getFuncName()));
    }
  }

  if (pushFrame) {
    getLogger().level++;
    ctx->addBlock();
    ctx->state.typecheckLevel++;
    ctx->state.bases.push_back({type->getFuncName(),
                                type->getFunc()->shared_from_this(),
                                type->getRetType()->shared_from_this()});
  }
  auto popFrame = [&]() {
    if (pushFrame) {
      if (ctx->state.bases.back().hasDependents) {
        const auto &depType = ctx->state.bases.back().type;
        std::erase_if(ctx->cache->deferredRealizations, [&](const auto &entry) {
          return entry.second.contains(depType);
        });
      }
      ctx->state.bases.pop_back();
      ctx->popBlock();
      ctx->state.typecheckLevel--;
      getLogger().level--;
    }
  };

  // Types might change after realization, fix it
  for (auto &t : *type)
    realizeType(t.getType()->getClass());

  FunctionStmt *ast = type->ast;
  Stmt *suite = nullptr;
  std::string key = realizedKey;
  std::shared_ptr<Cache::Function::FunctionRealization> r;

  if (!isTrivialNoAst) {
    // Clone the generic AST that is to be realized
    ast = clean_clone(type->ast);
    if (auto s = generateSpecialAst(type))
      ast->suite = s;
    addClassGenerics(type, true);
    ctx->getBase()->func = ast;
    ctx->getBase()->inferReturnType =
        !ast->getReturn() && isUnbound(type->getRetType()) && !ast->isAsync() &&
        !ast->hasAttribute(Attr::IsGenerator);

    // Internal functions have no AST that can be realized
    bool hasAst = ast->getSuite() && !ast->hasAttribute(Attr::Internal);
    // Add function arguments
    if (auto b = ast->getAttribute<BindingsAttribute>(Attr::Bindings)) {
      for (const auto &[c, t] : sorted_view(b->captures)) {
        if (t == BindingsAttribute::CaptureType::Global) {
          auto cp = ctx->find(c);
          if (!cp)
            E(Error::ID_NOT_FOUND, getSrcInfo(), c);
          if (!cp->isGlobal())
            E(Error::FN_GLOBAL_NOT_FOUND, getSrcInfo(), "global", c);
        }
      }
      for (const auto &[name, canonical] : sorted_view(b->localRenames)) {
        auto val = ctx->forceFind(canonical);
        ctx->add(name, val);
      }
    }
    for (size_t i = 0, j = 0, gi = 0; hasAst && i < ast->size(); i++) {
      auto [_, varName] = (*ast)[i].getNameWithStars();
      auto un = getUnmangledName(varName);
      if ((*ast)[i].isValue()) {
        TypePtr at = extractFuncArgType(type, j++)->shared_from_this();
        bool isStatic = ast && getStaticGeneric((*ast)[i].getType());
        if (!isStatic && at && at->getStatic())
          at = at->getStatic()->getNonStaticType()->shared_from_this();

        if (startswith(un, "$"))
          un = un.substr(1);
        if (at->is(StdlibTypes::TypeWrap)) {
          ctx->addType(un, varName, instantiateTypeVar(extractClassGeneric(at.get())));
        } else {
          ctx->addVar(un, varName, std::make_shared<LinkType>(at));
        }
      } else {
        if (startswith(un, "$")) {
          un = un.substr(1);
          auto g = type->funcGenerics[gi];
          auto t = g.type;
          if (!g.staticKind && (!t->is(StdlibTypes::Type) || isMetaclassType(t.get())))
            t = instantiateTypeVar(t.get());
          auto v = ctx->addType(un, varName, t);
          v->generic = true;
        }
        gi++;
      }
    }

    // Populate realization table in advance to support recursive realizations
    key = type->realizedName(); // note: the key might change later
    ir::Func *oldIR = nullptr;  // Get it if it was already made (force mode)
    if (auto i = in(realizations, key))
      oldIR = (*i)->ir;
    r = realizations[key] = std::make_shared<Cache::Function::FunctionRealization>();
    r->type = std::static_pointer_cast<FuncType>(type->shared_from_this());
    r->ir = oldIR;

    // Realizations should always be visible, so add them to the toplevel
    auto val = std::make_shared<TypecheckItem>(key, "", ctx->getModule(),
                                               type->shared_from_this());
    ctx->addAlwaysVisible(val, true);

    ctx->getBase()->suite = ast->getSuite();
    if (hasAst) {
      // Prepare captured parameters once per realization, before inference retries.
      auto bindings = ast->getAttribute<BindingsAttribute>(Attr::Bindings);
      auto declaredAtToplevel =
          ast->getSuite()->getAttribute<BindingsAttribute>(Attr::Bindings);
      std::vector<Stmt *> prepend;
      for (const auto &param : *ast) {
        if (!param.isValue())
          continue;
        auto name = getUnmangledName(param.getNameWithStars().second);
        auto binding = bindings ? in(bindings->bindings, name) : nullptr;
        auto declaration =
            declaredAtToplevel ? in(declaredAtToplevel->bindings, name) : nullptr;
        if (declaration || (binding && binding->isNonlocal)) {
          // Do not overwrite argument with a declaration if
          // argument is captured by some local function.
          prepend.push_back(N<AssignStmt>(N<IdExpr>(name), N<IdExpr>(name)));
          if (declaration) {
            if (declaration->count > 0)
              prepend.push_back(
                  N<AssignStmt>(N<IdExpr>(fmt::format("{}{}", name, VAR_USED_SUFFIX)),
                                N<BoolExpr>(false)));
            // The suite must not introduce another, uninitialized parameter binding.
            declaredAtToplevel->bindings.erase(name);
          }
        }
      }
      // Entry bindings must be visible throughout the body, regardless of call time.
      auto time = ast->getSuite()->getAttribute<ir::IntValueAttribute>(Attr::ExprTime);
      for (auto *stmt : prepend) {
        stmt->setAttribute(Attr::ExprTime, time ? time->value : 0);
        stmt->setSrcInfo(ast->getSuite()->getSrcInfo());
      }
      ast->getSuite()->items.insert(ast->getSuite()->items.begin(), prepend.begin(),
                                    prepend.end());

      auto oldBlockLevel = ctx->state.blockLevel;
      ctx->state.blockLevel = 0;
      auto ret = inferTypes(ctx->getBase()->suite);
      ctx->state.blockLevel = oldBlockLevel;

      if (!ret) {
        realizations.erase(key);
        auto dependencies = std::move(ctx->getBase()->recursiveDependencies);
        auto *failedSuite = ctx->getBase()->suite;
        popFrame();
        bool deferred = false;
        std::set<types::TypePtr> activeDeps;
        for (const auto &dependency : dependencies) {
          if (dependency->getFunc()->getRetType()->canRealize())
            continue;
          for (const auto &[name, imported] : ctx->cache->imports) {
            if (!imported.ctx)
              continue;
            for (auto &base : imported.ctx->state.bases) {
              if (base.type == dependency) {
                oldCtx->getBase()->recursiveDependencies.insert(dependency);
                activeDeps.insert(dependency);
                base.hasDependents = true;
                deferred = true;
              }
            }
          }
        }
        if (!deferred && !startswith(ast->name, "%_lambda")) {
          // This is costly, so only run it if the realization is not deferred
          auto errors = findTypecheckErrors(failedSuite);
          if (!errors.empty()) {
            throw exc::ParserException(errors);
          }
        }
        if (deferred && !force) {
          // If deferred (i.e., recursive cycle, need more data to complete)
          // add it to a cache so that a later _same_ attempt does not have to try from
          // scratch but can just reuse the results
          ctx->cache->deferredRealizations[key] = std::move(activeDeps);
        }
        this->ctx = oldCtx;
        return nullptr; // inference must be delayed
      } else {
        ctx->getBase()->suite = ret;
      }
      // Use NoneType as the return type when the return type is not specified and
      // function has no return statement
      if (!ast->getReturn() && isUnbound(type->getRetType())) {
        auto rt = getStdLibType(StdlibTypes::NoneType)->shared_from_this();
        if (ast->isAsync())
          rt = instantiateType(getStdLibType(StdlibTypes::Coroutine), {rt.get()});
        unify(type->getRetType(), rt.get());
      }
    }
    suite = ctx->getBase()->suite;
  }

  // Realize the return type
  auto ret = realize(type->getRetType());
  if (type->hasUnbounds(/*includeGenerics*/ false)) {
    // log("cannot realize {}; undoing...", type->debugString(2));
    if (!isTrivialNoAst)
      realizations.erase(key);
    popFrame();
    this->ctx = oldCtx;
    return nullptr;
  }
  if (!ret)
    E(Error::CUSTOM, getSrcInfo(), "cannot realize return type '{}'",
      type->getRetType()->prettyString());

  auto newType = std::static_pointer_cast<types::FuncType>(type->generalize(0));
  auto newKey = newType->realizedName();
  if (!r)
    r = std::make_shared<Cache::Function::FunctionRealization>();
  r->type = newType;

  std::vector<Param> args;
  args.reserve(ast->size());
  for (auto &i : *ast) {
    auto [_, varName] = i.getNameWithStars();
    args.emplace_back(varName, nullptr, nullptr, i.status, i.kind);
  }
  r->ast = N<FunctionStmt>(newKey, nullptr, std::move(args), suite,
                           std::vector<Expr *>{}, ast->isAsync());
  r->ast->setSrcInfo(ast->getSrcInfo());
  r->ast->cloneAttributesFrom(ast);

  if (!in(ctx->cache->pendingRealizations, make_pair(newType->getFuncName(), newKey))) {
    realizations[newKey] = r;
    if (isTrivialNoAst && newKey != key)
      realizations[key] = r;
  } else {
    realizations[key] = realizations[newKey];
  }
  if (force)
    realizations[newKey]->ast = r->ast;
  if (!r->ir)
    r->ir = makeIRFunction(r);
  auto val = std::make_shared<TypecheckItem>(newKey, "", ctx->getModule(), r->type);
  ctx->addAlwaysVisible(val, true);
  popFrame();
  this->ctx = oldCtx;
  if (!ctx->cache->deferredRealizations.empty()) {
    ctx->cache->deferredRealizations.erase(key);
    ctx->cache->deferredRealizations.erase(newKey);
  }

  LOG_REALIZE("[func] {}", r->getType()->debugString(2));
  profileScope.markSucceeded();
  return r->getType();
}

/// Make IR node for a realized type.
ir::Type *TypecheckVisitor::makeIRType(types::ClassType *t) {
  // Realize if not, and return cached value if it exists
  auto realizedName = t->ClassType::realizedName();
  auto cls = ctx->cache->getClass(t);
  if (!in(cls->realizations, realizedName)) {
    if (t->getFunc()) {
      auto fnCls = std::make_shared<ClassType>(t->getClass());
      auto *rt = realizeType(fnCls.get());
      seqassert(rt, "cannot realize {}", fnCls->debugString(1));
      t = rt->getClass();
    } else {
      auto *rt = realize(t->getClass());
      seqassert(rt, "cannot realize {}", t->debugString(1));
      t = rt->getClass();
    }
    realizedName = t->ClassType::realizedName();
    cls = ctx->cache->getClass(t);
  }
  auto &realization = cls->realizations[realizedName];
  if (auto l = realization->ir) {
    if (cls->hasRTTI())
      cast<ir::RefType>(l)->setPolymorphic();
    return l;
  }

  auto forceFindIRType = [&](Type *tt) {
    auto ttc = tt->getClass();
    auto rn = ttc->ClassType::realizedName();
    auto ttcls = ctx->cache->getClass(ttc);
    if (!in(ttcls->realizations, rn) && ttc->name == StdlibTypes::Function)
      return makeIRType(ttc);
    seqassert(ttc && in(ttcls->realizations, rn), "{} not realized", *tt);
    auto l = ttcls->realizations[rn]->ir;
    seqassert(l, "no LLVM type for {}", *tt);
    return l;
  };

  // Prepare generics and statics
  std::vector<ir::Type *> types;
  std::vector<types::StaticType *> statics;
  if (t->is(StdlibTypes::UnrealizedType))
    types.push_back(nullptr);
  else
    for (auto &m : t->generics) {
      if (auto s = m.type->getStatic())
        statics.push_back(s);
      else
        types.push_back(forceFindIRType(m.getType()));
    }

  // Get the IR type
  auto *module = ctx->cache->module;
  ir::Type *handle = nullptr;

  if (t->name == StdlibTypes::Bool) {
    handle = module->getBoolType();
  } else if (t->name == StdlibTypes::Float) {
    handle = module->getFloatType();
  } else if (t->name == StdlibTypes::Float32) {
    handle = module->getFloat32Type();
  } else if (t->name == StdlibTypes::Float16) {
    handle = module->getFloat16Type();
  } else if (t->name == StdlibTypes::BFloat16) {
    handle = module->getBFloat16Type();
  } else if (t->name == StdlibTypes::Float128) {
    handle = module->getFloat128Type();
  } else if (t->name == StdlibTypes::String) {
    handle = module->getStringType();
  } else if (t->name == StdlibTypes::Bytes) {
    handle = module->getBytesType();
  } else if (t->name == StdlibTypes::Int || t->name == StdlibTypes::UInt) {
    handle = module->unsafeGetIntType(getIntLiteral(statics[0]),
                                      t->name == StdlibTypes::Int);
  } else if (t->name == StdlibTypes::Ptr) {
    seqassert(types.size() == 1, "bad generics/statics");
    handle = module->unsafeGetPointerType(types[0]);
  } else if (t->name == StdlibTypes::Generator ||
             t->name == StdlibTypes::AsyncGenerator) {
    seqassert(types.size() == 1, "bad generics/statics");
    handle = module->unsafeGetGeneratorType(types[0]);
  } else if (t->name == StdlibTypes::Coroutine) {
    seqassert(types.size() == 1, "bad generics/statics");
    handle = module->unsafeGetGeneratorType(types[0]);
  } else if (t->name == StdlibTypes::Optional) {
    seqassert(types.size() == 1, "bad generics/statics");
    handle = module->unsafeGetOptionalType(types[0]);
  } else if (t->name == StdlibTypes::NoneType) {
    seqassert(types.empty() && statics.empty(), "bad generics/statics");
    auto record = cast<ir::RecordType>(module->unsafeGetMemberedType(realizedName));
    record->realize({}, {});
    handle = record;
  } else if (t->name == StdlibTypes::Union) {
    seqassert(!types.empty(), "bad union");
    auto unionTypes = t->getUnion()->getRealizationTypes();
    std::vector<ir::Type *> unionVec;
    unionVec.reserve(unionTypes.size());
    for (auto &u : unionTypes)
      unionVec.emplace_back(forceFindIRType(u));
    handle = module->unsafeGetUnionType(unionVec);
  } else if (t->name == StdlibTypes::Function) {
    types.clear();
    for (auto &m : extractClassGeneric(t)->getClass()->generics)
      types.push_back(forceFindIRType(m.getType()));
    auto ret = forceFindIRType(extractClassGeneric(t, 1));
    handle = module->unsafeGetFuncType(realizedName, ret, types);
  } else if (t->name == StdlibTypes::Vec) {
    seqassert(types.size() == 1 && !statics.empty(), "bad generics/statics");
    const auto count = getIntLiteral(statics[0]);
    constexpr auto MAX_SIMD_LANES = std::numeric_limits<unsigned int>::max();
    if (count <= 0 || count > MAX_SIMD_LANES)
      E(Error::CUSTOM, getSrcInfo(),
        "SIMD vector width must be positive and fit in 32 bits");
    auto *element = types[0];
    if (!cast<ir::IntType>(element) && !cast<ir::FloatType>(element) &&
        !cast<ir::Float32Type>(element) && !cast<ir::Float16Type>(element) &&
        !cast<ir::BFloat16Type>(element) && !cast<ir::Float128Type>(element))
      E(Error::CUSTOM, getSrcInfo(),
        "SIMD element type must be an integer or floating-point type");
    handle = module->unsafeGetVectorType(static_cast<unsigned int>(count), element);
  } else {
    // Type arguments will be populated afterwards to avoid infinite loop with recursive
    // reference types (e.g., `class X: x: Optional[X]`)
    if (t->isRecord()) {
      std::vector<ir::Type *> typeArgs;          // needed for IR
      std::vector<std::string> names;            // needed for IR
      std::map<std::string, SrcInfo> memberInfo; // needed for IR

      seqassert(!t->is(StdlibTypes::NTuple), "ntuple not inlined");
      auto ft = getClassFieldTypes(t->getClass());
      const auto &fields = cls->fields;
      for (size_t i = 0; i < ft.size(); i++) {
        auto *field = realize(ft[i].get());
        if (!field) {
          E(Error::TYPE_CANNOT_REALIZE_ATTR, getSrcInfo(), fields[i].name,
            t->prettyString());
        }
        if (auto *record = field->getClass(); record->isRecord()) {
          const auto &realizations = getClass(record)->realizations;
          auto entry = in(realizations, record->ClassType::realizedName());
          if (entry && !(*entry)->ir)
            E(Error::CUSTOM, getSrcInfo(), "recursive value type '{}'",
              record->prettyString());
        }
        names.emplace_back(fields[i].name);
        typeArgs.emplace_back(makeIRType(ft[i]->getClass()));
        memberInfo[fields[i].name] = ft[i]->getSrcInfo();
      }
      auto record = cast<ir::RecordType>(module->unsafeGetMemberedType(realizedName));
      record->realize(typeArgs, names);
      handle = record;
      handle->setAttribute(
          std::make_unique<ir::MemberAttribute>(std::move(memberInfo)));
    } else {
      handle = module->unsafeGetMemberedType(realizedName, !t->isRecord());
      if (cls->hasRTTI())
        cast<ir::RefType>(handle)->setPolymorphic();
    }
  }
  handle->setSrcInfo(t->getSrcInfo());
  handle->setAstType(
      std::const_pointer_cast<codon::ast::types::Type>(t->shared_from_this()));

  ir::Type::RuntimeInfo runtimeInfo;
  runtimeInfo.id = realization->id;
  runtimeInfo.rawName = t->realizedName();
  runtimeInfo.niceName = t->prettyString();
  runtimeInfo.baseName = t->name;
  runtimeInfo.mro.push_back(handle);

  auto *info = &runtimeInfo;
  if (cast<ir::RefType>(handle)) {
    // A base class can reference this type through its fields
    // Create stubs before realizing bases
    handle->setRuntimeInfo(std::move(runtimeInfo));
    info = handle->getRuntimeInfo();
    realization->ir = handle;
  }
  for (const auto &base : realization->bases) {
    auto *rb = realize(base.get());
    seqassert(rb, "cannot realize base {}", base->debugString(1));
    auto baseType = rb->getClass();
    info->mro.push_back(makeIRType(baseType));
  }
  for (auto *base : info->mro) {
    auto baseName = base->getAstType()->getClass()->name;
    if (baseName == StdlibTypes::BaseException)
      info->exceptionBase = base;
    if (baseName == getMangledClass("std.internal.types.error", "SystemExit"))
      info->systemExitBase = base;
  }
  if (!t->is(StdlibTypes::UnrealizedType)) {
    if (t->is(StdlibTypes::Int)) { // special case for Int[N] to avoid recursion
      info->parameters.push_back(handle);
    } else {
      for (const auto &generic : t->generics) {
        auto *parameter = generic.getType();
        if (auto *literal = parameter->getStatic())
          parameter = literal->getNonStaticType();
        info->parameters.push_back(makeIRType(parameter->getClass()));
      }
    }
  }
  if (info == &runtimeInfo)
    handle->setRuntimeInfo(std::move(runtimeInfo));

  return realization->ir = handle;
}

/// Make IR node for a realized function.
ir::Func *TypecheckVisitor::makeIRFunction(
    const std::shared_ptr<Cache::Function::FunctionRealization> &r) {
  ir::Func *fn = nullptr;
  auto irm = ctx->cache->module;

  std::string unmangledName = ctx->cache->reverseIdentifierLookup[r->type->ast->name];
  // Create and store a function IR node and a realized AST for IR passes
  if (r->ast->hasAttribute(Attr::Internal)) {
    // e.g., __new__, Ptr.__new__, etc.
    fn = irm->Nr<ir::InternalFunc>(r->type->realizedName());
  } else if (r->ast->hasAttribute(Attr::LLVM)) {
    fn = irm->Nr<ir::LLVMFunc>(r->type->realizedName());
  } else if (r->ast->hasAttribute(Attr::C)) {
    std::string name = r->type->realizedName();
    if (auto f =
            r->ast->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)) {
      if (auto i =
              in(f->attributes, getMangledFunc("std.internal.c_stubs", "linkname"))) {
        auto fp = ctx->cache->findFunction(*i);
        auto str = extractFuncGeneric(fp)->getStrStatic();
        unmangledName = str->value;
      }
    }
    fn = irm->Nr<ir::ExternalFunc>(name);
  } else {
    fn = irm->Nr<ir::BodiedFunc>(r->type->realizedName());
  }
  fn->setUnmangledName(unmangledName);
  auto parent = r->type->funcParent;
  if (auto aa = r->ast->getAttribute<ir::StringValueAttribute>(Attr::ParentClass)) {
    if (!aa->value.empty() && !r->ast->hasAttribute(Attr::Method)) {
      // Hack for non-generic methods
      parent = ctx->find(aa->value)->type;
    }
  }
  if (parent && parent->isInstantiated() && parent->canRealize()) {
    parent = extractClassType(parent.get())->shared_from_this();
    realize(parent.get());
    fn->setParentType(makeIRType(parent->getClass()));
  }
  fn->setGlobal();
  // Mark this realization as pending (i.e., realized but not translated)
  ctx->cache->pendingRealizations.insert({r->type->ast->name, r->type->realizedName()});

  seqassert(!r->type ||
                r->ast->size() == r->type->size() + r->type->funcGenerics.size(),
            "type/AST argument mismatch");

  // Populate the IR node
  std::vector<std::string> names;
  std::vector<codon::ir::Type *> types;
  for (size_t i = 0, j = 0; i < r->ast->size(); i++) {
    if ((*r->ast)[i].isValue()) {
      if (!extractFuncArgType(r->getType(), j)->getFunc()) {
        types.push_back(makeIRType(extractFuncArgType(r->getType(), j)->getClass()));
        names.push_back(ctx->cache->reverseIdentifierLookup[(*r->ast)[i].getName()]);
      }
      j++;
    }
  }
  if (r->ast->hasAttribute(Attr::CVarArg)) {
    types.pop_back();
    names.pop_back();
  }
  auto irType = irm->unsafeGetFuncType(r->type->realizedName(),
                                       makeIRType(r->type->getRetType()->getClass()),
                                       types, r->ast->hasAttribute(Attr::CVarArg));
  irType->setAstType(r->type->shared_from_this());
  fn->realize(irType, names);
  // Identify builtins at the frontend boundary; CIR consumers use intrinsic IDs.
  if (auto *internal = ir::cast<ir::InternalFunc>(fn)) {
    if (r->type->getFuncName() ==
        getMangledMethod("", StdlibTypes::Type, "_ref_alloc")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::ALLOCATE,
                             ir::cast<ir::FuncType>(irType)->getReturnType());
    } else if (r->type->getFuncName() ==
                   getMangledMethod("", StdlibTypes::Type, "_force_cast") ||
               r->type->getFuncName() ==
                   getMangledMethod("", StdlibTypes::Type, "_ref_raw") ||
               r->type->getFuncName() ==
                   getMangledMethod("", StdlibTypes::Type, "_force_value_cast")) {
      auto *target = ir::cast<ir::FuncType>(irType)->getReturnType();
      if (r->type->getFuncName() !=
          getMangledMethod("", StdlibTypes::Type, "_force_value_cast")) {
        auto pointerLike = [](ir::Type *type) {
          if (auto *optional = ir::cast<ir::OptionalType>(type))
            return ir::isA<ir::RefType>(optional->getBase());
          return ir::isA<ir::RefType>(type) || ir::isA<ir::PointerType>(type) ||
                 ir::isA<ir::FuncType>(type) || ir::isA<ir::GeneratorType>(type);
        };
        if (types.size() != 1 || !pointerLike(types.front()) || !pointerLike(target))
          E(Error::CUSTOM, r->ast->getSrcInfo(),
            "pointer cast requires pointer-like source and destination types");
      }
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::REPRESENTATION_CAST, target);
    } else if (r->type->getFuncName() ==
               getMangledMethod("", StdlibTypes::Type, "_ref_size")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::ALLOCATION_SIZE,
                             makeIRType(extractFuncGeneric(r->getType())->getClass()));
    } else if (r->type->getFuncName() ==
               getMangledMethod("", StdlibTypes::TypeInfo, "_get")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::TYPEINFO,
                             makeIRType(extractFuncGeneric(r->getType())->getClass()));
    } else if (r->type->getFuncName() ==
               getMangledMethod("", StdlibTypes::TypeInfo, "_lookup")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::TYPEINFO_LOOKUP);
    } else if (r->type->getFuncName() ==
               getMangledMethod("", StdlibTypes::TypeInfo, "_lookup_method")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::TYPEINFO_METHOD_LOOKUP);
    } else if ((unmangledName == "__new__" &&
                ir::isA<ir::RecordType>(internal->getParentType())) ||
               r->type->getFuncName() ==
                   getMangledMethod("", StdlibTypes::Partial, "__new__")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::RECORD_NEW,
                             ir::cast<ir::FuncType>(irType)->getReturnType());
    } else if (r->type->getFuncName() ==
               getMangledMethod("", StdlibTypes::Generator, "__promise__")) {
      internal->setIntrinsic(ir::InternalFunc::Intrinsic::GENERATOR_PROMISE,
                             internal->getParentType());
    }
  }
  return fn;
}

ir::Func *TypecheckVisitor::realizeIRFunc(types::FuncType *fn,
                                          const std::vector<types::TypePtr> &generics) {
  // TODO: used by cytonization. Probably needs refactoring.
  auto fnType = instantiateType(fn);
  types::Type::Unification u;
  for (size_t i = 0; i < generics.size(); i++) {
    if (fnType->getFunc()->funcGenerics[i].type->unify(generics[i].get(), &u) < 0) {
      u.undo();
      return nullptr;
    }
  }
  if (!realize(fnType.get()))
    return nullptr;

  return getFunction(fn->ast->getName())->realizations[fnType->realizedName()]->ir;
}

} // namespace codon::ast

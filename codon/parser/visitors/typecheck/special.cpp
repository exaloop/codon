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

size_t TypecheckVisitor::registerVirtualCall(const std::shared_ptr<FuncType> &method,
                                             ClassType *receiver) {
  if (!receiver->canRealize() || receiver->isRecord() || !method->size() ||
      !method->ast || !method->ast->hasAttribute(Attr::ParentClass) ||
      method->ast->hasAttribute(Attr::StaticMethod) || isDispatch(method.get()))
    return 0;
  auto *self = extractFuncArgType(method.get())->getClass();
  if (!self || self->isRecord())
    return 0;
  auto member = getUnmangledName(method->getFuncName());
  if (member == "__init__" || member == "__new__" || member == "__raw__" ||
      member == "__tuplesize__" || member == "__repr_default__")
    return 0;
  // A later class definition can give the receiver RTTI. Check the actual
  // hierarchy when building tables rather than while resolving this call.
  auto key =
      fmt::format("$virtual.{}:{}", receiver->realizedName(), method->realizedName());
  auto id = ctx->cache->thunkIds.try_emplace(key, ctx->cache->thunkIds.size() + 1)
                .first->second;
  ctx->cache->virtualCalls.try_emplace(
      id, Cache::VirtualCall{method, std::static_pointer_cast<ClassType>(
                                         receiver->shared_from_this())});
  return id;
}

size_t TypecheckVisitor::getVirtualCallId(const CallExpr *expr) const {
  auto *attr = expr->getAttribute<ir::IntValueAttribute>(Attr::ExprVirtual);
  if (!attr || attr->value <= 0)
    return 0;
  auto id = static_cast<size_t>(attr->value);
  if (auto *call = in(ctx->cache->virtualCalls, id); call && !call->active)
    return 0;
  return id;
}

size_t TypecheckVisitor::valueMethodId(const std::string &method) {
  auto [entry, inserted] =
      ctx->cache->thunkIds.emplace("$any." + method, ctx->cache->thunkIds.size() + 1);
  return entry->second;
}

void TypecheckVisitor::prepareVTables() {
  auto typed_argument = [&](TypePtr type) -> Expr * {
    auto *value = N<NoneExpr>();
    value->setType(std::move(type));
    value->setDone();
    return value;
  };
  // virtual results are covariant;
  // arguments flow in the opposite direction, from caller to implementation.
  auto is_subtype = [&](Type *source, Type *destination) {
    if (source->unify(destination, nullptr) >= 0)
      return true;
    auto *cls = source->getClass();
    auto *base = destination->getClass();
    if (!cls || !base || cls->isRecord() || base->isRecord())
      return false;
    for (const auto &parent : getMRO(cls))
      if (parent->unify(base, nullptr) >= 0)
        return true;
    return false;
  };
  auto adapt_target = [&](FuncType *signature, ClassType *receiver,
                          FuncType *target) -> std::shared_ptr<FuncType> {
    // The thunk passes the original object, not a box or another conversion.
    auto *self = extractFuncArgType(target);
    if (!is_subtype(receiver, self))
      E(Error::CUSTOM, target->ast, "function {}.{} cannot receive {} as {}",
        getUnmangledName(receiver->name), getUnmangledName(target->getFuncName()),
        receiver->prettyString(), self->prettyString());
    // return types are covariant (derived class can return an extended/derived type)
    if (!is_subtype(target->getRetType(), signature->getRetType()))
      E(Error::CUSTOM, signature->ast, "function {}.{} returns {}, expected {}",
        getUnmangledName(receiver->name), getUnmangledName(target->getFuncName()),
        target->getRetType()->prettyString(), signature->getRetType()->prettyString());

    // dispatch_variance: a covariant result also needs a wrapper so the CIR call
    // retains its declared return type; the wrapper performs the result upcast.
    bool compatible =
        signature->size() == target->size() &&
        signature->getRetType()->realizedName() == target->getRetType()->realizedName();
    for (size_t index = 1; compatible && index < signature->size(); ++index)
      compatible = extractFuncArgType(signature, index)->realizedName() ==
                   extractFuncArgType(target, index)->realizedName();
    if (compatible)
      return std::static_pointer_cast<FuncType>(target->shared_from_this());

    std::vector<Param> parameters;
    std::vector<CallArg> arguments;
    std::vector<Expr *> placeholders;
    size_t index = 0, generic = 0;
    for (const auto &parameter : *signature->ast) {
      auto [stars, name] = parameter.getNameWithStars();
      auto sourceName = getUnmangledName(name);
      auto argName = parameter.kind == Param::KeywordOnly ? sourceName : "";
      bool captured = startswith(sourceName, "$");
      if (!parameter.isValue()) {
        auto *literal = extractFuncGeneric(signature, generic++)->getStatic();
        if (literal && !captured)
          arguments.emplace_back(argName, literal->getStaticExpr());
        continue;
      }
      if (captured)
        continue;
      auto *argumentType = extractFuncArgType(signature, index);
      if (auto *literal = argumentType->getStatic())
        argumentType = literal->getNonStaticType();
      auto runtimeName = fmt::format("argument{}", index);
      parameters.emplace_back(runtimeName, N<IdExpr>(argumentType->realizedName()));
      Expr *argument = N<IdExpr>(runtimeName);
      if (!index)
        argument = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_force_cast")), argument,
            N<IdExpr>(extractFuncArgType(target)->realizedName()));
      else if (stars == 1)
        argument = N<StarExpr>(argument);
      else if (stars == 2)
        argument = N<KeywordStarExpr>(argument);
      arguments.emplace_back(argName, argument);
      placeholders.push_back(typed_argument(argumentType->shared_from_this()));
      ++index;
    }
    seqassertn(index == signature->size(), "dispatch signature argument count mismatch");
    auto name = getTemporaryVar("dispatch.adapter");
    Stmt *adapter = N<FunctionStmt>(
        name, N<IdExpr>(signature->getRetType()->realizedName()), parameters,
        N<SuiteStmt>(
            N<ReturnStmt>(N<CallExpr>(N<IdExpr>(target->getFuncName()), arguments))));
    if (auto error = ScopingVisitor::apply(ctx->cache, N<SuiteStmt>(adapter)))
      throw exc::ParserException(std::move(error));
    adapter->setAttribute(Attr::ExprTime, getTime());
    transform(adapter);
    auto *call = cast<CallExpr>(transform(N<CallExpr>(N<IdExpr>(name), placeholders)));
    return std::static_pointer_cast<FuncType>(
        call->getExpr()->getType()->shared_from_this());
  };
  auto virtual_arguments = [&](FuncType *signature, ClassType *receiver) {
    std::vector<CallArg> arguments;
    size_t index = 0, generic = 0;
    for (const auto &parameter : *signature->ast) {
      auto [stars, name] = parameter.getNameWithStars();
      auto sourceName = getUnmangledName(name);
      auto argName = parameter.kind == Param::KeywordOnly ? sourceName : "";
      bool captured = startswith(sourceName, "$");
      if (!parameter.isValue()) {
        // Literal parameters are stored as function generics, not ABI arguments.
        auto *type = extractFuncGeneric(signature, generic++);
        if (type->getStatic() && !captured)
          arguments.emplace_back(argName, typed_argument(type->shared_from_this()));
        continue;
      }
      if (captured)
        continue;
      auto *type = index ? extractFuncArgType(signature, index) : receiver;
      ++index;
      if (auto *literal = type->getStatic())
        type = literal->getNonStaticType();
      // The signature stores variadic arguments in their packed runtime form.
      // Reconstruct the source call for overload resolution: passing a pack as
      // one argument would repack it on every virtual-realization iteration.
      // Keep the signature itself packed for dispatch and adapter generation.
      if (stars == 1) {
        for (const auto &generic : type->getClass()->generics)
          arguments.emplace_back("", typed_argument(generic.type));
      } else if (stars == 2) {
        const auto &names = ctx->cache->generatedTupleNames[getIntLiteral(type)];
        auto *values = extractClassGeneric(type, 1)->getClass();
        for (size_t keyword = 0; keyword < names.size(); ++keyword)
          arguments.emplace_back(names[keyword],
                                 typed_argument(values->generics[keyword].type));
      } else {
        arguments.emplace_back(argName, typed_argument(type->shared_from_this()));
      }
    }
    return arguments;
  };
  auto super_arguments = [&](FuncType *signature, ClassType *receiver) {
    std::vector<CallArg> arguments;
    arguments.emplace_back("", typed_argument(receiver->shared_from_this()));
    for (const auto &generic : extractFuncArgType(signature, 1)->getClass()->generics)
      arguments.emplace_back("", typed_argument(generic.type));
    auto *keywordType = extractFuncArgType(signature, 2);
    const auto &names = ctx->cache->generatedTupleNames[getIntLiteral(keywordType)];
    auto *values = extractClassGeneric(keywordType, 1)->getClass();
    for (size_t index = 0; index < names.size(); ++index)
      arguments.emplace_back(names[index],
                             typed_argument(values->generics[index].type));
    return arguments;
  };
  auto find_target = [&](ClassType *receiver, const std::string &member,
                         const std::vector<CallArg> &arguments) -> FuncType * {
    auto methods =
        findMatchingMethods(receiver, findMethod(receiver, member), arguments);
    for (auto *method : methods) {
      auto *owner =
          method->ast->getAttribute<ir::StringValueAttribute>(Attr::ParentClass);
      if (owner && owner->value == receiver->name)
        return method;
    }
    return nullptr;
  };
  auto realize_target = [&](FuncType *target, const std::vector<CallArg> &arguments,
                            TypePtr bound = nullptr) {
    auto *callee = N<IdExpr>(target->getFuncName());
    if (bound)
      callee->setType(std::move(bound));
    auto *request = N<CallExpr>(callee, arguments);
    request->setAttribute(Attr::Internal);
    auto *call = cast<CallExpr>(transform(request));
    auto *returnType = realize(call->getType());
    seqassert(returnType, "cannot realize dispatch return type");
    auto *resolved = call->getExpr()->getType()->getFunc();
    seqassert(resolved && resolved->canRealize(), "bad dispatch realization");
    return resolved;
  };
  auto install_target = [&](Cache::Class::ClassRealization *realization, size_t id,
                            FuncType *signature, ClassType *receiver,
                            FuncType *target) {
    auto adapted = adapt_target(signature, receiver, target);
    realization->vtable[id] = adapted;
    realization->ir->getRuntimeInfo()->methods[id] =
        getFunction(adapted.get())->realizations.at(adapted->realizedName())->ir;
    return adapted;
  };
  auto for_each_descendant = [&](ClassType *base, size_t id, const auto &prepare) {
    bool added = false;
    for (const auto &descendant : sorted_view(getClass(base)->descendants))
      for (const auto &[_, realization] :
           sorted_view(getClass(descendant)->realizations))
        if (!in(realization->vtable, id))
          added |= prepare(realization.get());
    return added;
  };
  auto realize_descendant_virtuals = [&](size_t id, Cache::VirtualCall &call) {
    auto *base = call.receiver.get();
    auto *cls = getClass(base);
    if (!cls->hasRTTI())
      return false;
    auto *method = call.signature.get();
    auto member = getUnmangledName(method->getFuncName());
    auto self = extractFuncArgType(method)->realizedName();
    if (self != base->realizedName()) {
      // Only an upcast preserves the object whose RTTI the call must look up.
      auto *realization = in(cls->realizations, base->realizedName());
      if (!realization ||
          std::ranges::none_of((*realization)->bases, [&](const auto &p) {
            return p->realizedName() == self;
          }))
        return false;
    }
    auto compatible = [&](Cache::Class::ClassRealization *realization) {
      return std::ranges::any_of(realization->bases, [&](const auto &parent) {
        return parent->realizedName() == base->realizedName();
      });
    };
    // AOT calls with only one possible receiver can stay direct. In JIT mode a
    // later cell can introduce a new receiver for an already compiled call.
    if (!call.active && !ctx->cache->compiler->getOptions()->jit) {
      for (const auto &descendant : cls->descendants)
        for (const auto &[_, realization] : getClass(descendant)->realizations)
          if (realization->getType()->realizedName() != base->realizedName() &&
              compatible(realization.get()))
            call.active = true;
      if (!call.active)
        return false;
    }
    call.active = true;
    return for_each_descendant(
        base, id, [&](Cache::Class::ClassRealization *realization) {
          auto *receiver = realization->getType();
          bool exact = receiver->realizedName() == base->realizedName();
          if (!exact && !compatible(realization))
            return false;
          auto *resolved = method;
          if (!exact) {
            auto arguments = virtual_arguments(method, receiver);
            resolved = nullptr;
            for (auto *target : findMethod(receiver, member)) {
              if (!acceptsCallShape(target, arguments))
                continue;
              auto bound = instantiateType(target, receiver);
              const bool inherited = target->getFuncName() == method->getFuncName();
              bool hasSelf = false;
              for (size_t i = 0; i < bound->funcGenerics.size(); ++i) {
                if (getUnmangledName(bound->funcGenerics[i].name) == "Self")
                  hasSelf = true;
                else if (inherited)
                  unify(bound->funcGenerics[i].getType(),
                        method->funcGenerics[i].getType());
              }
              if (matchCallableImpl(bound.get(), arguments, nullptr, nullptr, nullptr,
                                    nullptr, true) < 0)
                continue;
              // Keep the lexical owner and already-bound generics, but specialize
              // Self for the runtime receiver even for the same inherited body.
              resolved = inherited && !hasSelf
                             ? method
                             : realize_target(target, arguments, bound);
              break;
            }
            if (!resolved)
              E(Error::CUSTOM, method->ast,
                "no compatible virtual implementation of {}.{} for {}",
                base->prettyString(), member, receiver->prettyString());
          }
          auto adapted = install_target(realization, id, method, receiver, resolved);
          LOG_REALIZE("[dispatch] {} (desc={}, id={}) = {}", method->realizedName(),
                      receiver->debugString(2), id, adapted->debugString(2));
          return true;
        });
  };
  auto realize_descendant_supers = [&](size_t id, FuncType *signature) {
    auto *lexical = extractClassGeneric(extractFuncArgType(signature))->getClass();
    auto member = getStrLiteral(extractFuncGeneric(signature));
    return for_each_descendant(
        lexical, id, [&](Cache::Class::ClassRealization *realization) {
          auto mro = getMRO(realization->getType());
          auto anchor = std::find_if(mro.begin(), mro.end(), [&](const auto &base) {
            return base->realizedName() == lexical->realizedName();
          });
          if (anchor == mro.end())
            return false;
          // super continues after the lexical class in the runtime receiver's MRO.
          for (auto candidate = std::next(anchor); candidate != mro.end();
               ++candidate) {
            auto *receiver = candidate->get()->getClass();
            auto arguments = super_arguments(signature, receiver);
            auto *target = find_target(receiver, member, arguments);
            if (!target)
              continue;
            auto *resolved = realize_target(target, arguments);
            install_target(realization, id,
                           ctx->cache->superCallSignatures.at(id).get(), receiver,
                           resolved);
            return true;
          }
          return false;
        });
  };

  auto realize_value_methods = [&]() {
    auto *hashFunction =
        getFunction(getMangledMethod("", StdlibTypes::Any, "__hash__"));
    auto *equalFunction = getFunction(getMangledMethod("", StdlibTypes::Any, "__eq__"));
    auto *dictFunction =
        getFunction(getMangledMethod("", StdlibTypes::TypeInfo, "value_dict"));
    bool needHash = hashFunction && !hashFunction->realizations.empty();
    bool needEqual = equalFunction && !equalFunction->realizations.empty();
    bool needDict = dictFunction && !dictFunction->realizations.empty();
    if (!needHash && !needEqual && !needDict)
      return false;
    auto *dictType = needDict ? getStdLibType(StdlibTypes::Dict)->getClass() : nullptr;
    std::vector<ir::Type *> pending;
    auto *getInfo = getFunction(getMangledMethod("", StdlibTypes::TypeInfo, "_get"));
    for (const auto &[name, realization] : sorted_view(getInfo->realizations))
      pending.push_back(
          makeIRType(extractFuncGeneric(realization->getType())->getClass()));
    auto *getDynamicInfo =
        getFunction(getMangledFunc("std.internal.types.rtti", "get_typeinfo"));
    for (const auto &[name, realization] : sorted_view(getDynamicInfo->realizations))
      pending.push_back(
          makeIRType(extractFuncArgType(realization->getType())->getClass()));
    for (auto iterator = ctx->cache->module->types_begin();
         iterator != ctx->cache->module->types_end(); ++iterator) {
      auto *type = *iterator;
      if (auto *info = type->getRuntimeInfo(); info && info->valueAccessed)
        pending.push_back(type);
    }
    std::set<ir::Type *> seen;
    bool added = false;
    while (!pending.empty()) {
      auto *type = pending.back();
      pending.pop_back();
      if (!type || !seen.insert(type).second)
        continue;
      if (type->getAstType() && type->getAstType()->is(StdlibTypes::Any))
        continue;
      for (auto *used : type->getUsedTypes())
        pending.push_back(used);
      auto *info = type->getRuntimeInfo();
      if (!info)
        continue;
      auto *receiver = type->getAstType()->getClass();
      for (const auto &descendant : sorted_view(getClass(receiver)->descendants)) {
        for (const auto &[name, realization] :
             sorted_view(getClass(descendant)->realizations)) {
          for (const auto &base : realization->bases) {
            if (base->realizedName() == receiver->realizedName()) {
              pending.push_back(realization->ir);
              break;
            }
          }
        }
      }
      auto install = [&](const std::string &member, size_t count,
                         const std::string &fallback) {
        auto id = valueMethodId(member);
        if (info->methods.count(id))
          return;
        auto pointer =
            getClassFieldTypes(getStdLibType(StdlibTypes::Any)->getClass()).front();
        std::vector<CallArg> arguments;
        for (size_t index = 0; index < count; ++index)
          arguments.emplace_back("", typed_argument(pointer));
        arguments.emplace_back("", N<IdExpr>(receiver->realizedName()));
        auto oldContext = ctx;
        auto oldLevel = getLogger().level;
        auto oldErrors = ctx->cache->errors;
        // TODO: generalize this to be able to typecheck any fn/code blocks with error
        // recovery
        struct SavedContext {
          std::shared_ptr<TypeContext> active;
          std::unique_ptr<TypeContext> state;
          std::unique_ptr<TypeContext::BindingCheckpoint> bindings;
        };
        std::vector<SavedContext> contexts;
        contexts.reserve(ctx->cache->imports.size());
        std::unordered_set<TypeContext *> savedContexts;
        for (const auto &[name, imported] : ctx->cache->imports)
          if (imported.ctx && savedContexts.insert(imported.ctx.get()).second) {
            contexts.push_back({imported.ctx, nullptr, nullptr});
            auto *saved = &contexts.back();
            saved->bindings = std::make_unique<TypeContext::BindingCheckpoint>(
                imported.ctx.get(), [saved]() {
                  saved->state = std::make_unique<TypeContext>(
                      saved->active->saveInferenceState());
                });
          }
        ctx->prepareCheckpoint();
        std::set<std::pair<std::string, std::string>> incomplete;
        for (const auto &[name, function] : ctx->cache->functions)
          for (const auto &[key, realization] : function.realizations)
            if (!realization->ir)
              incomplete.emplace(name, key);
        CallExpr *call = nullptr;
        try {
          call = cast<CallExpr>(transform(N<CallExpr>(
              N<IdExpr>(getMangledMethod("", "TypeInfo", member)), arguments)));
        } catch (const exc::ParserException &) {
          ctx = oldContext;
          getLogger().level = oldLevel;
          ctx->cache->errors = std::move(oldErrors);
          for (auto &[active, saved, bindings] : contexts) {
            if (saved) {
              bindings->rollback([](const auto &item) { return item->isGlobal(); });
              active->restoreInferenceState(std::move(*saved));
            }
            bindings.reset();
          }
          for (auto &[name, function] : ctx->cache->functions) {
            for (auto iterator = function.realizations.begin();
                 iterator != function.realizations.end();) {
              if (!iterator->second->ir && !incomplete.count({name, iterator->first}))
                iterator = function.realizations.erase(iterator);
              else
                ++iterator;
            }
          }
          if (fallback.empty())
            throw;
          call = cast<CallExpr>(transform(N<CallExpr>(
              N<IdExpr>(getMangledMethod("", "TypeInfo", fallback)), arguments)));
        }
        auto *resolved = call->getExpr()->getType()->getFunc();
        info->methods[id] =
            getFunction(resolved)->realizations.at(resolved->realizedName())->ir;
        added = true;
      };
      if (needHash)
        install("_hash_value", 1, "_unsupported_hash");
      if (needEqual)
        install("_equal_values", 2, "_unsupported_equal");
      if (needDict &&
          std::any_of(info->mro.begin(), info->mro.end(), [&](ir::Type *base) {
            return base->getAstType()->getClass()->name == dictType->name;
          }))
        install("_dict_value", 1, "");
    }
    return added;
  };

  for (bool added = true; added;) {
    added = false;
    for (auto &[id, call] : ctx->cache->virtualCalls)
      added |= realize_descendant_virtuals(id, call);
    // Realizing a target can register more super calls; process a snapshot.
    auto superCalls = ctx->cache->superCalls;
    for (const auto &[id, signature] : superCalls)
      added |= realize_descendant_supers(id, signature.get());
    added |= realize_value_methods();
  }

  for (const auto &[name, function] : sorted_view(ctx->cache->functions))
    for (const auto &[key, realization] : sorted_view(function.realizations))
      if (realization->checkInitialization && realization->ast && realization->ir)
        checkFieldInitialization(realization->getType(), realization->ast);
}

SuiteStmt *TypecheckVisitor::generateFunctionCallInternalAST(FuncType *type) {
  // Special case: Function.__call_internal__
  /// TODO: move to IR one day
  std::vector<Stmt *> items;
  items.push_back(nullptr);
  std::vector<std::string> ll;
  std::vector<std::string> lla;
  seqassert(extractFuncArgType(type, 1)->is(StdlibTypes::Tuple),
            "bad function base: {}", extractFuncArgType(type, 1)->debugString(2));
  auto as = extractFuncArgType(type, 1)->getClass()->generics.size();
  auto [_, ag] = (*type->ast)[1].getNameWithStars();
  for (int i = 0; i < as; i++) {
    ll.push_back(fmt::format("%{} = extractvalue {{}} %args, {}", i, i));
    items.push_back(N<ExprStmt>(N<IdExpr>(ag)));
  }
  items.push_back(N<ExprStmt>(N<IdExpr>("TR")));
  for (int i = 0; i < as; i++) {
    items.push_back(N<ExprStmt>(N<IndexExpr>(N<IdExpr>(ag), N<IntExpr>(i))));
    lla.push_back(fmt::format("{{}} %{}", i));
  }
  items.push_back(N<ExprStmt>(N<IdExpr>("TR")));
  ll.push_back(fmt::format("%{} = call {{}} %self({})", as, combine2(lla)));
  ll.push_back(fmt::format("ret {{}} %{}", as));
  items[0] = N<ExprStmt>(N<StringExpr>(combine2(ll, "\n")));
  return N<SuiteStmt>(items);
}

SuiteStmt *TypecheckVisitor::generateUnionNewAST(const FuncType *type) {
  auto unionType = type->funcParent->getUnion();
  seqassert(unionType, "expected union, got {}", *(type->funcParent));

  Stmt *suite = N<ReturnStmt>(N<CallExpr>(
      N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_new"),
      N<IdExpr>(type->ast->begin()->name), N<IdExpr>(unionType->realizedName())));
  return SuiteStmt::wrap(suite);
}

SuiteStmt *TypecheckVisitor::generateUnionTagAST(FuncType *type) {
  //   return Union._get_data(union, T0)
  auto tag = getIntLiteral(extractFuncGeneric(type));
  auto unionType = extractFuncArgType(type)->getUnion();
  auto unionTypes = unionType->getRealizationTypes();
  if (tag < 0 || tag >= unionTypes.size())
    E(Error::CUSTOM, getSrcInfo(), "bad union tag");
  auto selfVar = type->ast->begin()->name;
  auto suite = N<SuiteStmt>(N<ReturnStmt>(
      N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                  N<IdExpr>(selfVar), N<IdExpr>(unionTypes[tag]->realizedName()))));
  return suite;
}

/// Generate eager iterator acquisition for the active union alternative.
/// Join yielded element types rather than returning a union of generator objects,
/// so ordinary loops can consume heterogeneous iterable alternatives.
/// This dispatcher must not itself yield: iter(value) must run the active __iter__
/// immediately, including its side effects and exceptions, rather than at next().
SuiteStmt *TypecheckVisitor::generateUnionIteratorAST(FuncType *type) {
  auto alternatives = extractFuncArgType(type)->getUnion()->getRealizationTypes();
  std::map<std::string, Type *> elements;
  std::vector<bool> iterableAlternatives(alternatives.size());
  for (size_t tag = 0; tag < alternatives.size(); ++tag) {
    auto alternative = alternatives[tag];
    ctx->addBlock();
    auto name = getTemporaryVar("iterable");
    ctx->addVar(name, name, alternative->shared_from_this());
    auto value = N<IdExpr>(name);
    value->setType(alternative->shared_from_this());
    // Union[list[int], int] remains iterable when its list alternative is active.
    // A missing method leaves this tag to the runtime TypeError fallback below.
    if (!getAttr(value, "__iter__").second) {
      ctx->popBlock();
      continue;
    }
    auto iterator = transform(N<CallExpr>(N<DotExpr>(N<IdExpr>(name), "__iter__")));
    auto iteratorType = iterator->getType();
    if (!iteratorType->is(StdlibTypes::Generator))
      E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
    auto element = extractClassGeneric(iteratorType);
    elements[element->realizedName()] = element;
    iterableAlternatives[tag] = true;
    ctx->popBlock();
  }
  Expr *elementType = nullptr;
  // Distinct containers with the same element type need no per-element union box.
  if (elements.size() > 1) {
    std::vector<Expr *> members;
    for (const auto &name : elements | std::views::keys)
      members.push_back(N<IdExpr>(name));
    elementType = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), members);
  }
  auto suite = N<SuiteStmt>();
  for (size_t tag = 0; tag < alternatives.size(); ++tag) {
    if (!iterableAlternatives[tag])
      continue;
    auto iterable =
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                    N<IdExpr>("union"), N<IdExpr>(alternatives[tag]->realizedName()));
    Expr *iterator = N<CallExpr>(N<DotExpr>(iterable, "__iter__"));
    if (elementType)
      iterator = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_iter_union")), iterator,
          clone(elementType));
    suite->addStmt(N<IfStmt>(
        N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("union")),
            "==", N<IntExpr>(tag)),
        N<ReturnStmt>(iterator)));
  }
  suite->addStmt(clone(type->ast->getSuite()));
  return suite;
}

/// Generate binary operator dispatch for the active pair of operand types.
/// Either operand may be concrete or a union; retain native results such as boolean
/// ndarrays, joining result types only when supported pairs return different types.
SuiteStmt *TypecheckVisitor::generateUnionBinaryAST(FuncType *type) {
  auto operation = extractFuncGeneric(type)->getStrStatic();
  if (!operation)
    return nullptr;
  auto left = extractFuncArgType(type, 0);
  auto right = extractFuncArgType(type, 1);
  auto leftTypes = left->getUnion() ? left->getUnion()->getRealizationTypes()
                                    : std::vector<Type *>{left};
  auto rightTypes = right->getUnion() ? right->getUnion()->getRealizationTypes()
                                      : std::vector<Type *>{right};
  std::vector<std::pair<Expr *, Expr *>> candidates;
  std::map<std::string, Type *> results;
  for (size_t leftTag = 0; leftTag < leftTypes.size(); ++leftTag) {
    for (size_t rightTag = 0; rightTag < rightTypes.size(); ++rightTag) {
      ctx->addBlock();
      auto leftName = getTemporaryVar("left");
      auto rightName = getTemporaryVar("right");
      ctx->addVar(leftName, leftName, leftTypes[leftTag]->shared_from_this());
      ctx->addVar(rightName, rightName, rightTypes[rightTag]->shared_from_this());
      // Probe magic-method availability without rejecting the whole union when a
      // pair is unsupported. Such pairs use the runtime TypeError fallback below.
      // Ordinary operator resolution also preserves reflected methods such as __rsub__.
      auto compared = transformBinaryMagic(
          N<BinaryExpr>(transform(N<IdExpr>(leftName)), operation->value,
                        transform(N<IdExpr>(rightName))));
      if (!compared) {
        ctx->popBlock();
        continue;
      }
      auto result = compared->getType();
      seqassert(result->canRealize(), "cannot realize {}", result->debugString(2));
      results[result->realizedName()] = result;
      ctx->popBlock();

      Expr *leftValue = N<IdExpr>("left");
      Expr *rightValue = N<IdExpr>("right");
      Expr *condition = nullptr;
      if (left->getUnion()) {
        leftValue = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")), leftValue,
            N<IdExpr>(leftTypes[leftTag]->realizedName()));
        condition = N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("left")),
            "==", N<IntExpr>(leftTag));
      }
      if (right->getUnion()) {
        rightValue = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
            rightValue, N<IdExpr>(rightTypes[rightTag]->realizedName()));
        Expr *selected = N<BinaryExpr>(
            N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                        N<IdExpr>("right")),
            "==", N<IntExpr>(rightTag));
        condition = condition ? N<BinaryExpr>(condition, "&&", selected) : selected;
      }
      candidates.emplace_back(condition,
                              N<BinaryExpr>(leftValue, operation->value, rightValue));
    }
  }
  // Keep a shared native result type, such as ndarray[bool] for array comparisons.
  // Arithmetic can return different dtypes across branches, requiring a result union.
  Expr *resultType = nullptr;
  if (results.size() > 1) {
    std::vector<Expr *> members;
    for (const auto &name : results | std::views::keys)
      members.push_back(N<IdExpr>(name));
    resultType = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), members);
  }
  auto suite = N<SuiteStmt>();
  for (auto &[condition, value] : candidates) {
    if (resultType)
      value = N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_new")),
                          value, clone(resultType));
    suite->addStmt(N<IfStmt>(condition, N<ReturnStmt>(value)));
  }
  // The original generated-method stub reports unsupported active operand pairs.
  suite->addStmt(clone(type->ast->getSuite()));
  return suite;
}

/// Generate attribute access or calls for a union receiver/callable.
/// Method lookup can return a union of bound callables. Selecting that callable alone
/// is insufficient for generic methods: their bodies also need the active types of
/// union-valued positional and keyword arguments, rather than the unions themselves.
SuiteStmt *TypecheckVisitor::generateUnionDispatchAST(FuncType *type) {
  auto attr = extractFuncGeneric(type)->getStrStatic();
  if (!attr)
    return nullptr;

  auto unionTyp = extractFuncArgType(type)->getUnion();
  seqassert(unionTyp, "not an union: {}", extractFuncArgType(type)->debugString(2));
  auto suite = clone(getFunction(type->getFuncName())->ast->getSuite());

  bool isCall = extractFuncArgType(type, 1)->is(StdlibTypes::Tuple) &&
                extractFuncArgType(type, 2)->is(StdlibTypes::FixedDict);
  std::vector<std::pair<std::string, Type *>> arguments;
  if (isCall) {
    for (auto &generic : extractFuncArgType(type, 1)->getClass()->generics)
      arguments.emplace_back("", generic.getType());
    auto id = getIntLiteral(extractFuncArgType(type, 2));
    const auto &names = ctx->cache->generatedTupleNames[id];
    auto keywords = extractClassGeneric(extractFuncArgType(type, 2), 1)->getClass();
    for (size_t index = 0; index < keywords->generics.size(); ++index)
      arguments.emplace_back(names[index], keywords->generics[index].getType());
  }
  // Read saved argument packs so dispatch never repeats source argument effects.
  // Null keeps the union intact for tag tests; the original type keeps it intact
  // for union-typed parameters. Only a concrete member denotes a payload extraction.
  auto argumentValue = [&](size_t index, Type *selected, const std::string &args,
                           const std::string &kwargs) -> Expr * {
    const auto &[name, original] = arguments[index];
    Expr *value = name.empty() ? N<IndexExpr>(N<IdExpr>(args), N<IntExpr>(index))
                               : N<IndexExpr>(N<IdExpr>(kwargs), N<StringExpr>(name));
    if (selected && selected != original && original->getUnion())
      value =
          N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                      value, N<IdExpr>(selected->realizedName()));
    return value;
  };
  std::vector<std::pair<Expr *, Expr *>> candidates;
  std::map<std::string, Type *> unionTypes;
  size_t tag = 0;
  for (auto &t : unionTyp->getRealizationTypes()) {
    Expr *condition = N<BinaryExpr>(
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                    N<IdExpr>("union")),
        "==", N<IntExpr>(tag++));
    Expr *receiver =
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_data")),
                    N<IdExpr>("union"), N<IdExpr>(t->realizedName()));
    Type *typ = nullptr;
    if (isCall) {
      // Splitting N int|str arguments creates 2^N branches even if their declared
      // parameters already accept int|str. Probe the original argument types first
      // and preserve a union only when every viable signature accepts it intact;
      // otherwise its active member can affect overload selection or specialization.
      std::vector<CallArg> signatureArgs;
      for (const auto &[name, argument] : arguments) {
        auto value = N<NoneExpr>();
        value->setType(argument->shared_from_this());
        signatureArgs.emplace_back(name, value);
      }
      std::vector<bool> preserveUnions(arguments.size(), true);
      bool matched = false;
      auto inspectSignature = [&](FuncType *function, ClassType *partial) {
        std::vector<bool> accepted;
        if (canCall(function, signatureArgs, partial, &accepted) < 0)
          return;
        matched = true;
        for (size_t index = 0; index < accepted.size(); ++index)
          preserveUnions[index] = preserveUnions[index] && accepted[index];
      };
      if (auto partial = t->getPartial()) {
        auto generic = partial->getPartialFunc()->generalize(0);
        auto function = instantiateType(generic.get());
        inspectSignature(function->getFunc(), partial);
      } else {
        for (auto method : findMethod(t->getClass(), "__call__"))
          if (method)
            inspectSignature(instantiateType(method, t->getClass())->getFunc(),
                             nullptr);
      }
      if (!matched)
        std::fill(preserveUnions.begin(), preserveUnions.end(), false);
      std::vector<Type *> selected(arguments.size());
      // Expand only arguments that need concrete dispatch. Explicitly accepted union
      // parameters stay intact; generic and member-specific signatures still select
      // a concrete call through runtime tag checks.
      auto dispatch = [&](auto &&self, size_t index, Expr *selectedCondition) -> void {
        if (index < arguments.size()) {
          auto original = arguments[index].second;
          if (auto alternatives = original->getUnion();
              alternatives && !preserveUnions[index]) {
            size_t argumentTag = 0;
            for (auto member : alternatives->getRealizationTypes()) {
              selected[index] = member;
              auto matches = N<BinaryExpr>(
                  N<CallExpr>(
                      N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_get_tag")),
                      argumentValue(index, nullptr, "args", "kwargs")),
                  "==", N<IntExpr>(argumentTag++));
              self(self, index + 1,
                   N<BinaryExpr>(clone(selectedCondition), "&&", matches));
            }
          } else {
            selected[index] = original;
            self(self, index + 1, selectedCondition);
          }
          return;
        }
        // Preserve keyword names and omit unsupplied arguments so ordinary call
        // matching still handles overloads, defaults and bound receiver arguments.
        std::vector<CallArg> callArgs;
        for (size_t argument = 0; argument < arguments.size(); ++argument) {
          auto value = N<NoneExpr>();
          value->setType(selected[argument]->shared_from_this());
          callArgs.emplace_back(arguments[argument].first, value);
        }
        // Skip incompatible signatures before realizing their bodies. An unsupported
        // active combination reaches the original runtime TypeError fallback instead.
        if (auto partial = t->getPartial()) {
          auto generic = partial->getPartialFunc()->generalize(0);
          auto function = instantiateType(generic.get());
          if (canCall(function->getFunc(), callArgs, partial) < 0)
            return;
        } else {
          auto methods = findMethod(t->getClass(), "__call__");
          if (findMatchingMethods(t->getClass(), methods, callArgs).empty())
            return;
        }
        ctx->addBlock();
        auto var = getTemporaryVar("union");
        ctx->addVar(var, var, t->shared_from_this());
        auto varA = getTemporaryVar("args");
        ctx->addVar(varA, varA, extractFuncArgType(type, 1)->shared_from_this());
        auto varK = getTemporaryVar("kwargs");
        ctx->addVar(varK, varK, extractFuncArgType(type, 2)->shared_from_this());
        callArgs.clear();
        for (size_t argument = 0; argument < arguments.size(); ++argument)
          callArgs.emplace_back(
              arguments[argument].first,
              argumentValue(argument, selected[argument], varA, varK));
        // Realize each viable call before joining branch results: the same generic
        // method may return int for one argument tag and str for another.
        auto result = transform(N<CallExpr>(N<IdExpr>(var), callArgs))->getType();
        seqassert(result->canRealize(), "cannot realize {}", result->debugString(2));
        unionTypes[result->realizedName()] = result;
        ctx->popBlock();
        callArgs.clear();
        for (size_t argument = 0; argument < arguments.size(); ++argument)
          callArgs.emplace_back(
              arguments[argument].first,
              argumentValue(argument, selected[argument], "args", "kwargs"));
        candidates.emplace_back(selectedCondition,
                                N<CallExpr>(clone(receiver), callArgs));
      };
      dispatch(dispatch, 0, condition);
      continue;
    }
    // Do full expression typechecking.
    ctx->addBlock();
    auto var = getTemporaryVar("union");
    ctx->addVar(var, var, t->shared_from_this());
    auto ei = N<IdExpr>(var);
    ei->setType(t->shared_from_this());
    auto [expr, found] = getAttr(ei, attr->value);
    if (found) {
      expr = transform(N<DotExpr>(ei, attr->value));
      typ = expr->getType();
    }
    ctx->popBlock();
    if (typ) {
      seqassert(typ->canRealize(), "cannot realize {}", typ->debugString(2));
      unionTypes[typ->realizedName()] = typ;
      candidates.emplace_back(condition, N<DotExpr>(receiver, attr->value));
    }
  }
  if (unionTypes.size() > 1) {
    std::vector<Expr *> args;
    for (auto &i : unionTypes | std::views::keys)
      args.push_back(N<IdExpr>(i));
    auto w = N<InstantiateExpr>(N<IdExpr>(StdlibTypes::Union), args);
    for (auto &[_, e] : candidates)
      e = N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Union, "_new")),
                      std::vector<Expr *>{e, clone(w)});
  }
  for (auto &[condition, expr] : candidates)
    suite->addStmt(N<IfStmt>(condition, N<ReturnStmt>(expr)));
  // Move the final check to the end
  suite->addStmt(suite->front());
  (*suite)[0] = nullptr;
  return suite;
}

SuiteStmt *TypecheckVisitor::generateNamedKeysAST(FuncType *type) {
  auto n = getIntLiteral(extractFuncGeneric(type));
  if (n < 0 || n >= ctx->cache->generatedTupleNames.size())
    E(Error::CUSTOM, getSrcInfo(), "bad namedkeys index");
  std::vector<Expr *> s;
  for (auto &k : ctx->cache->generatedTupleNames[n])
    s.push_back(N<StringExpr>(k));
  auto suite = N<SuiteStmt>(N<ReturnStmt>(N<TupleExpr>(s)));
  return suite;
}

SuiteStmt *TypecheckVisitor::generateTupleMulAST(FuncType *type) {
  auto n = std::max(static_cast<int64_t>(0), getIntLiteral(extractFuncGeneric(type)));
  auto t = extractFuncArgType(type)->getClass();
  if (!t || !t->is(StdlibTypes::Tuple))
    return nullptr;
  std::vector<Expr *> exprs;
  for (size_t i = 0; i < n; i++)
    for (size_t j = 0; j < t->generics.size(); j++)
      exprs.push_back(
          N<IndexExpr>(N<IdExpr>(type->ast->front().getName()), N<IntExpr>(j)));
  auto suite = N<SuiteStmt>(N<ReturnStmt>(N<TupleExpr>(exprs)));
  return suite;
}

/// Generate ASTs for dynamically generated functions.
SuiteStmt *TypecheckVisitor::generateSpecialAst(types::FuncType *type) {
  // Clone the generic AST that is to be realized
  auto ast = type->ast;
  if (ast->hasAttribute(Attr::AutoGenerated) && endswith(ast->name, ".__iter__:0") &&
      isHeterogenous(extractFuncArgType(type, 0))) {
    // Special case: do not realize auto-generated heterogenous __iter__
    E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
  } else if (ast->hasAttribute(Attr::AutoGenerated) &&
             endswith(ast->name, ".__getitem__:0") &&
             isHeterogenous(extractFuncArgType(type, 0))) {
    // Special case: do not realize auto-generated heterogenous __getitem__
    E(Error::EXPECTED_TYPE, getSrcInfo(), "iterable");
  } else if (startswith(ast->name, StdlibTypes::Function + ".__call_internal__") ||
             startswith(ast->name, getMangledFunc("std.internal.dlopen", "_call_c"))) {
    return generateFunctionCallInternalAST(type);
  } else if (startswith(ast->name, StdlibTypes::Union + ".__new__")) {
    return generateUnionNewAST(type);
  } else if (startswith(ast->name, getMangledMethod("", StdlibTypes::Union, "_tag"))) {
    return generateUnionTagAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "_dispatch"))) {
    return generateUnionDispatchAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "__iter__"))) {
    return generateUnionIteratorAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::Union, "_binary"))) {
    return generateUnionBinaryAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::FixedDict, "_keys"))) {
    return generateNamedKeysAST(type);
  } else if (startswith(ast->name, getMangledMethod("", StdlibTypes::Magic, "mul"))) {
    return generateTupleMulAST(type);
  } else if (startswith(ast->name, getMangledMethod("", "TypeInfo", "_init_params"))) {
    return generateTypeInfoInitAST(type);
  } else if (startswith(ast->name,
                        getMangledMethod("", "TypeInfo", "_value_method_id"))) {
    return N<SuiteStmt>(N<ReturnStmt>(
        N<IntExpr>(valueMethodId(getStrLiteral(extractFuncGeneric(type))))));
  } else if (startswith(ast->name,
                        getMangledMethod("", StdlibTypes::SuperType, "_dispatch"))) {
    return generateSuperDispatchAST(type);
  }
  return nullptr;
}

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
    SetInScope suppress(&ctx->suppressNarrowing, true);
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
        ctx->condFacts[transformed] = std::move(cf);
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
          ctx->condFacts[transformed] = std::move(cf);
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
          ctx->condFacts[transformed] = std::move(cf);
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
          ctx->condFacts[transformed] = std::move(cf);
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
        ctx->condFacts[transformed] = std::move(cf);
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
            ctx->condFacts[transformed] = std::move(cf);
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

SuiteStmt *TypecheckVisitor::generateTypeInfoInitAST(FuncType *type) {
  auto t = extractFuncGeneric(type)->getClass();
  if (!t || !t->canRealize())
    return nullptr;

  auto suite = N<SuiteStmt>();
  // Add extra initialization here!
  suite->addStmt(N<AssignStmt>(N<DotExpr>(N<IdExpr>("self"), "_base_name"),
                               N<StringExpr>(t->name)));
  if (!t->is(StdlibTypes::UnrealizedType)) {
    for (auto &g : t->generics) {
      auto tp = g.getType()->shared_from_this();
      if (tp->getStatic())
        tp = tp->getStatic()->getNonStaticType()->shared_from_this();
      if (tp->getFunc()) {
        tp = std::make_shared<ClassType>(realize(tp.get())->getClass());
      }
      suite->addStmt(N<ExprStmt>(N<CallExpr>(
          N<IdExpr>(getMangledMethod("", "TypeInfo", "cache")),
          std::vector<CallArg>{CallArg{"vtable", N<IdExpr>("vt")},
                               CallArg{"T", N<IdExpr>(tp->realizedName())}})));
      suite->addStmt(N<ExprStmt>(
          N<CallExpr>(N<DotExpr>(N<DotExpr>(N<IdExpr>("self"), "_params"), "append"),
                      N<IntExpr>(getClassRealization(tp.get())->id))));
    }
  }
  size_t fi = 0;
  for (auto &[fn, ft] : getClassRealization(t)->fields) {
    auto tp = ft.get();
    auto stat = tp->getStatic();
    if (stat)
      tp = stat->getNonStaticType();
    suite->addStmt(N<ExprStmt>(N<CallExpr>(
        N<IdExpr>(getMangledMethod("", "TypeInfo", "cache")),
        std::vector<CallArg>{CallArg{"vtable", N<IdExpr>("vt")},
                             CallArg{"T", N<IdExpr>(tp->realizedName())}})));
    suite->addStmt(N<ExprStmt>(N<CallExpr>(
        N<DotExpr>(N<DotExpr>(N<IdExpr>("self"), "_fields"), "append"),
        N<TupleExpr>(std::vector<Expr *>{
            N<StringExpr>(fn), N<IntExpr>(getClassRealization(tp)->id),
            N<CallExpr>(
                N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_get_class_offset")),
                N<IdExpr>(t->realizedName()), N<IntExpr>(fi++))}))));
  }
  return suite;
}

SuiteStmt *TypecheckVisitor::generateSuperDispatchAST(FuncType *type) {
  auto attr = extractFuncGeneric(type)->getStrStatic();
  if (!attr)
    return nullptr;

  auto superTyp = extractFuncArgType(type)->getClass();
  auto typ = extractClassGeneric(superTyp)->getClass();
  auto suite = clone(getFunction(type->getFuncName())->ast->getSuite());

  seqassert(extractFuncArgType(type, 1)->is(StdlibTypes::Tuple) &&
                extractFuncArgType(type, 2)->is(StdlibTypes::FixedDict),
            "invalid arguments");
  std::vector<CallArg> callArgs;
  callArgs.emplace_back("", N<NoneExpr>());
  for (auto &g : extractFuncArgType(type, 1)->getClass()->generics) {
    callArgs.emplace_back("", N<NoneExpr>());
    callArgs.back().getExpr()->setType(g.getType()->shared_from_this());
  }
  auto id = getIntLiteral(extractFuncArgType(type, 2));
  const auto &names = ctx->cache->generatedTupleNames[id];
  auto kwt = extractClassGeneric(extractFuncArgType(type, 2), 1)->getClass();
  for (size_t gi = 0; gi < kwt->generics.size(); gi++) {
    callArgs.emplace_back(names[gi], N<NoneExpr>());
    callArgs.back().getExpr()->setType(kwt->generics[gi].getType()->shared_from_this());
  }

  auto key = fmt::format("super.{}.{}({},{})", typ->realizedName(), attr->value,
                         extractFuncArgType(type, 1)->realizedName(),
                         extractFuncArgType(type, 2)->realizedName());
  auto [entry, inserted] =
      ctx->cache->thunkIds.emplace(key, ctx->cache->thunkIds.size() + 1);
  auto thunkId = entry->second;
  ctx->cache->superCalls[thunkId] =
      std::static_pointer_cast<FuncType>(type->shared_from_this());
  auto mro = getMRO(typ);
  for (auto base = std::next(mro.begin()); base != mro.end(); ++base) {
    realize(base->get());
    callArgs[0].getExpr()->setType(*base);
    auto methods =
        findMatchingMethods(base->get()->getClass(),
                            findMethod(base->get()->getClass(), attr->value), callArgs);
    if (methods.empty())
      continue;
    auto *call = N<CallExpr>(
        N<DotExpr>(N<IdExpr>((*base)->realizedName()), attr->value),
        N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Type, "_force_cast")),
                    N<DotExpr>(N<IdExpr>("self"), "_obj"),
                    N<IdExpr>((*base)->realizedName())),
        N<StarExpr>(N<IdExpr>("args")), N<KeywordStarExpr>(N<IdExpr>("kwargs")));
    call->setAttribute(Attr::ExprVirtual, static_cast<int64_t>(thunkId));
    return N<SuiteStmt>(N<ReturnStmt>(call));
  }
  E(Error::CUSTOM, getSrcInfo(), "super has no matching method '{}'", attr->value);
  return nullptr;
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

/// Transform static.contains method for literal strings.
Expr *TypecheckVisitor::transformStaticContains(CallExpr *expr) {
  if (auto u = expr->getType()->getUnbound())
    u->staticKind = LiteralKind::Bool;
  auto funcTyp = expr->getExpr()->getType()->getFunc();
  auto t = getStrLiteral(extractFuncGeneric(funcTyp, 0));
  auto p = getStrLiteral(extractFuncGeneric(funcTyp, 1));
  return transform(N<BoolExpr>(in(t, p)));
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

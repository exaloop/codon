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
    seqassertn(index == signature->size(),
               "dispatch signature argument count mismatch");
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
  auto find_target = [&](ClassType *ownerClass, ClassType *receiver,
                         const std::string &member,
                         const std::vector<CallArg> &arguments) -> FuncType * {
    auto methods =
        findMatchingMethods(receiver, findMethod(ownerClass, member), arguments);
    for (auto *method : methods) {
      auto *owner =
          method->ast->getAttribute<ir::StringValueAttribute>(Attr::ParentClass);
      if (owner && owner->value == ownerClass->name)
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
          auto *runtimeReceiver = realization->getType();
          for (auto candidate = std::next(anchor); candidate != mro.end();
               ++candidate) {
            auto *ownerClass = candidate->get()->getClass();
            auto arguments = super_arguments(signature, runtimeReceiver);
            auto *target = find_target(ownerClass, runtimeReceiver, member, arguments);
            if (!target)
              continue;
            auto *resolved = realize_target(target, arguments,
                                            instantiateType(target, runtimeReceiver));
            install_target(realization, id,
                           ctx->cache->superCallSignatures.at(id).get(),
                           runtimeReceiver, resolved);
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
    auto *deepcopyFunction =
        getFunction(getMangledMethod("", StdlibTypes::Any, "__deepcopy__"));
    bool needHash = hashFunction && !hashFunction->realizations.empty();
    bool needEqual = equalFunction && !equalFunction->realizations.empty();
    bool needDict = dictFunction && !dictFunction->realizations.empty();
    bool needDeepcopy = deepcopyFunction && !deepcopyFunction->realizations.empty();
    if (!needHash && !needEqual && !needDict && !needDeepcopy)
      return false;
    auto *dictType = needDict ? getStdLibType(StdlibTypes::Dict)->getClass() : nullptr;
    auto pointer =
        getClassFieldTypes(getStdLibType(StdlibTypes::Any)->getClass()).front();
    TypePtr memoType =
        needDeepcopy ? extractFuncArgType(
                           deepcopyFunction->realizations.begin()->second->getType(), 1)
                           ->shared_from_this()
                     : nullptr;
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
      if (type->getAstType() && (type->getAstType()->is(StdlibTypes::Any) ||
                                 type->getAstType()->is(StdlibTypes::UnrealizedType)))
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
      auto install = [&](const std::string &member,
                         const std::vector<TypePtr> &argTypes,
                         const std::string &fallback) {
        auto id = valueMethodId(member);
        if (info->methods.count(id))
          return;
        auto makeArgs = [&]() {
          std::vector<CallArg> arguments;
          for (const auto &argType : argTypes)
            arguments.emplace_back("", typed_argument(argType));
          arguments.emplace_back("", N<IdExpr>(receiver->realizedName()));
          return arguments;
        };
        auto oldContext = ctx;
        auto oldLevel = getLogger().level;
        auto oldErrors = ctx->cache->errors;
        // TODO: generalize this to be able to typecheck any fn/code blocks with error
        // recovery
        std::vector<std::unique_ptr<TypeContext::BindingCheckpoint>> checkpoints;
        checkpoints.reserve(ctx->cache->imports.size());
        std::unordered_set<TypeContext *> savedContexts;
        for (const auto &[name, imported] : ctx->cache->imports)
          if (imported.ctx && savedContexts.insert(imported.ctx.get()).second)
            checkpoints.push_back(
                std::make_unique<TypeContext::BindingCheckpoint>(imported.ctx.get()));
        ctx->prepareCheckpoint();
        std::set<std::pair<std::string, std::string>> incomplete;
        for (const auto &[name, function] : ctx->cache->functions)
          for (const auto &[key, realization] : function.realizations)
            if (!realization->ir)
              incomplete.emplace(name, key);
        CallExpr *call = nullptr;
        try {
          call = cast<CallExpr>(transform(N<CallExpr>(
              N<IdExpr>(getMangledMethod("", "TypeInfo", member)), makeArgs())));
          auto *resolved = call ? call->getExpr()->getType()->getFunc() : nullptr;
          if (!resolved || !realize(resolved) ||
              !in(getFunction(resolved)->realizations, resolved->realizedName()))
            E(Error::CUSTOM, getSrcInfo(), "cannot realize value method '{}'", member);
        } catch (const exc::ParserException &) {
          ctx = oldContext;
          getLogger().level = oldLevel;
          ctx->cache->errors = std::move(oldErrors);
          for (auto &checkpoint : checkpoints)
            checkpoint->rollback([](const auto &item) { return item->isGlobal(); });
          checkpoints.clear();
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
              N<IdExpr>(getMangledMethod("", "TypeInfo", fallback)), makeArgs())));
          if (auto *fb = call ? call->getExpr()->getType()->getFunc() : nullptr)
            realize(fb);
        }
        auto *resolved = call->getExpr()->getType()->getFunc();
        info->methods[id] =
            getFunction(resolved)->realizations.at(resolved->realizedName())->ir;
        added = true;
      };
      if (needHash)
        install("_hash_value", {pointer}, "_unsupported_hash");
      if (needEqual)
        install("_equal_values", {pointer, pointer}, "_unsupported_equal");
      if (needDict &&
          std::any_of(info->mro.begin(), info->mro.end(), [&](ir::Type *base) {
            return base->getAstType()->getClass()->name == dictType->name;
          }))
        install("_dict_value", {pointer}, "");
      if (needDeepcopy)
        install("_deepcopy_value", {pointer, memoType}, "_unsupported_deepcopy");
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

} // namespace codon::ast

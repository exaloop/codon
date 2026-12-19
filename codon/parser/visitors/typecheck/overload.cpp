// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "typecheck.h"

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <utility>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/ctx.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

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

} // namespace codon::ast

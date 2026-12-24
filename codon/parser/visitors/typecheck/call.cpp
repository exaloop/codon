// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <string>
#include <tuple>

#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;
namespace codon::ast {

using namespace types;
using namespace matcher;

/// Transform print statement.
/// @example
///   `print a, b` -> `print(a, b)`
///   `print a, b,` -> `print(a, b, end=' ')`
void TypecheckVisitor::visit(PrintStmt *stmt) {
  std::vector<CallArg> args;
  args.reserve(stmt->size());
  for (auto &i : *stmt)
    args.emplace_back(i);
  if (!stmt->hasNewline())
    args.emplace_back("end", N<StringExpr>(" "));
  resultStmt = transform(N<ExprStmt>(N<CallExpr>(N<IdExpr>("print"), args)));
}

/// Just ensure that this expression is not independent of CallExpr where it is handled.
void TypecheckVisitor::visit(StarExpr *expr) {
  E(Error::UNEXPECTED_TYPE, expr, "star");
}

/// Just ensure that this expression is not independent of CallExpr where it is handled.
void TypecheckVisitor::visit(KeywordStarExpr *expr) {
  E(Error::UNEXPECTED_TYPE, expr, "kwstar");
}

/// Typechecks an ellipsis. Ellipses are typically replaced during the typechecking; the
/// only remaining ellipses are those that belong to PipeExprs.
void TypecheckVisitor::visit(EllipsisExpr *expr) {
  if (expr->isPipe() && realize(expr->getType())) {
    expr->setDone();
  } else if (expr->isStandalone()) {
    resultExpr = transform(N<CallExpr>(N<IdExpr>(StdlibTypes::Ellipsis)));
    unify(expr->getType(), resultExpr->getType());
  }
}

/// Typecheck a call expression. This is the most complex expression to typecheck.
/// @example
///   `fn(1, 2, x=3, y=4)` -> `func(a=1, x=3, args=(2,), kwargs={'y': 4}, T=int)`
///   `fn(arg1, ...)`      -> `(_v = Partial.N10(arg1); _v)`
/// See @c transformCallArgs , @c getCalleeFn , @c callReorderArguments ,
///     @c typecheckCallArgs , @c transformSpecialCall and @c wrapExpr for more details.
void TypecheckVisitor::visit(CallExpr *expr) {
  if (ctx->state.simpleTypes)
    E(Error::CALL_NO_TYPE, expr);
  if (match(expr->getExpr(), M<IdExpr>("tuple")) && expr->size() == 1) {
    expr->setAttribute(Attr::TupleCall);
  }

  validateCall(expr);

  // Later statements can finish in this inference pass even if this call
  // cannot. Never let them commit an unchecked read past a deferred call.
  auto deferred = llvm::make_scope_exit([&] {
    if (!expr->isDone() && (!resultExpr || !resultExpr->isDone()) &&
        !ctx->state.narrowings.empty())
      downgradeNarrowingsOnCall();
  });

  // Check if this call is partial call
  PartialCallData part;
  if (!expr->empty()) {
    if (auto el = cast<EllipsisExpr>(expr->back().getExpr()); el && el->isPartial()) {
      part.isPartial = true;
    }
  }

  // Do not allow realization here (function will be realized later);
  // used to prevent early realization of compile_error
  expr->setAttribute(Attr::ParentCallExpr);
  expr->getExpr()->setAttribute(Attr::ExprDoNotRealize);
  getHeadExpr(expr->getExpr())->setAttribute(Attr::ExprDoNotRealize);
  expr->expr = transform(expr->getExpr());
  expr->eraseAttribute(Attr::ParentCallExpr);
  if (isUnbound(expr->getExpr()))
    return; // delay

  auto [calleeFn, newExpr] = getCalleeFn(expr, part);
  // Transform `tuple(i for i in tup)` into a GeneratorExpr
  // that will be handled during the type checking.
  if (!calleeFn && expr->hasAttribute(Attr::TupleCall)) {
    if (cast<GeneratorExpr>(expr->begin()->getExpr())) {
      auto g = cast<GeneratorExpr>(expr->begin()->getExpr());
      if (!g || g->kind != GeneratorExpr::Generator || g->loopCount() != 1)
        E(Error::CALL_TUPLE_COMPREHENSION, expr->begin()->getExpr());
      g->kind = GeneratorExpr::TupleGenerator;
      resultExpr = transform(g);
      return;
    } else {
      resultExpr = transformTupleFn(expr);
      return;
    }
  } else if ((resultExpr = newExpr)) {
    return;
  } else if (!calleeFn) {
    return;
  }

  // Handle before going through the arguments to handle literals/fixed dicts
  if (!part.isPartial && !expr->hasAttribute(Attr::ExprNoSpecial) &&
      isId(expr->getExpr(), getMangledFunc("std.functools", "partial"))) {
    resultExpr = transformFunctoolsPartial(expr);
    return;
  }

  if (!part.isPartial && !expr->empty() && expr->begin()->getExpr()) {
    // Don't narrow stuff for fns that do narrowing
    const auto &fnName = calleeFn->getFuncName();
    auto *ei = cast<IdExpr>(getHeadExpr(expr->getExpr()));
    const bool isNoNarrowTarget =
        (ei && (ei->getValue() == getMangledFunc("", StdlibTypes::IsInstance) ||
                ei->getValue() == getMangledFunc("", StdlibTypes::PtrOf))) ||
        isNarrowingExtractor(fnName, /*includeRTTI=*/false) ||
        isNarrowingCheck(fnName, /*includeRTTI=*/false);
    if (isNoNarrowTarget) {
      expr->begin()->getExpr()->setAttribute(Attr::ExprNoNarrow);
    }
  }

  if (!withClassGenerics(
          calleeFn.get(), [&]() { return transformCallArgs(expr, part); }, true, true))
    return;
  // Calls emitted directly by operator lowering have not bound Self yet.
  // Like method lookup, bind the built-in Tuple methods to the runtime tuple.
  if (!expr->empty() && startswith(calleeFn->getFuncName(), StdlibTypes::Tuple + ".") &&
      !calleeFn->ast->empty() &&
      getUnmangledName(calleeFn->ast->front().getName()) == "self") {
    auto &receiver = expr->front().value;
    if (auto *tuple = receiver->getClassType(); tuple && tuple->literalTuple)
      receiver = transform(
          castTupleRepresentation(receiver, getTupleStorageType(tuple).get()));
  }
  // Early dispatch modifier
  if (isDispatch(calleeFn.get())) {
    if (startswith(calleeFn->getFuncName(), StdlibTypes::Tuple + ".__new__")) {
      generateTuple(expr->size());
    }
    std::unique_ptr<std::vector<FuncType *>> m = nullptr;
    auto id = cast<IdExpr>(getHeadExpr(expr->getExpr()));
    if (id && part.var.empty()) {
      // Case: function overloads (IdExpr)
      // Make sure to ignore partial constructs (they are also StmtExpr(IdExpr, ...))
      std::vector<types::FuncType *> methods;
      auto key = id->getValue();
      if (isDispatch(key))
        key = key.substr(0, key.size() - std::string(FN_DISPATCH_SUFFIX).size());
      for (auto &ovs : getOverloads(key)) {
        if (!isDispatch(ovs))
          methods.push_back(getFunction(ovs)->getType());
      }
      std::ranges::reverse(methods);
      m = std::make_unique<std::vector<FuncType *>>(findMatchingMethods(
          calleeFn->funcParent ? calleeFn->funcParent->getClass() : nullptr, methods,
          expr->items, expr->getExpr()->getType()->getPartial()));
    }
    // partials have dangling ellipsis that messes up with the unbound check below
    const bool pendingDicts =
        std::ranges::any_of(expr->items, [](const auto &argument) {
          return cast<DictExpr>(argument.getExpr()) != nullptr;
        });
    bool doDispatch =
        !m || m->empty() || (part.isPartial && (m->size() != 1 || !pendingDicts));
    if (!doDispatch && m && m->size() > 1) {
      for (auto &a : *expr) {
        if (!cast<DictExpr>(a.getExpr()) && isUnbound(a.getExpr()))
          return; // typecheck this later once we know the argument
      }
    }
    if (!doDispatch) {
      calleeFn = instantiateType(m->front(), calleeFn->funcParent
                                                 ? calleeFn->funcParent->getClass()
                                                 : nullptr);
      if (!pendingDicts) {
        auto e = N<IdExpr>(calleeFn->getFuncName());
        e->setType(calleeFn);
        if (cast<IdExpr>(expr->getExpr())) {
          expr->expr = e;
        } else if (cast<StmtExpr>(expr->getExpr())) {
          // Side effect...
          for (auto *se = cast<StmtExpr>(expr->getExpr());;) {
            if (auto ne = cast<StmtExpr>(se->getExpr())) {
              se = ne;
            } else {
              se->expr = e;
              break;
            }
          }
        } else {
          expr->expr = N<StmtExpr>(N<ExprStmt>(expr->getExpr()), e);
        }
        expr->getExpr()->setType(calleeFn);
      }
    } else if (m && m->empty()) {
      std::vector<std::string> a;
      for (auto &t : *expr)
        a.emplace_back(fmt::format("{}", t.getExpr()->getType()->getStatic()
                                             ? t.getExpr()
                                                   ->getType()
                                                   ->getStatic()
                                                   ->getNonStaticType()
                                                   ->prettyString()
                                             : t.getExpr()->getType()->prettyString()));
      auto argsNice = fmt::format("({})", join(a, ", "));
      auto name = getUnmangledName(calleeFn->getFuncName());
      if (auto a =
              calleeFn->ast->getAttribute<ir::StringValueAttribute>(Attr::ParentClass))
        name = fmt::format("{}.{}", getUserFacingName(a->value), name);
      E(Error::FN_NO_ATTR_ARGS, expr, name, argsNice);
    }
  }

  // Handle named and default arguments
  if ((resultExpr = callReorderArguments(calleeFn.get(), expr, part)))
    return;

  // Handle special calls
  if (!part.isPartial) {
    auto [isSpecial, specialExpr] = transformSpecialCall(expr);
    if (isSpecial) {
      resultExpr = specialExpr;
      return;
    }
  }

  // Keep the call site's self before argument coercion to an explicit self type
  auto *dispatch = expr->getAttribute<ir::IntValueAttribute>(Attr::ExprVirtual);
  ClassType *selfTyp = nullptr;
  if (dispatch && dispatch->value == -1 && !expr->empty())
    selfTyp = getUnderlyingStaticType(expr->front().getExpr()->getType())->getClass();
  // Typecheck arguments with the function signature
  bool done = typecheckCallArgs(calleeFn.get(), expr->items, part);
  if (!part.isPartial && calleeFn->canRealize()) {
    // Clean up DoNotRealize
    Expr *head = expr->expr;
    for (;;) {
      head->eraseAttribute(Attr::ExprDoNotRealize);
      head->setType(calleeFn);
      if (auto *suite = cast<StmtExpr>(head))
        head = suite->getExpr();
      else
        break;
    }
    // Fix original fn (without replacements) with the updated one!
    if (auto *id = cast<IdExpr>(head))
      if (auto *realized = realize(calleeFn.get())) {
        id->value = realized->realizedName();
        id->setDone();
      }
    expr->expr = transform(expr->expr);
  }
  done &= expr->expr->isDone();

  // Emit the final call
  if (part.isPartial) {
    // Case: partial call. `calleeFn(args...)` -> `Partial(args..., fn, mask)`
    std::vector<Expr *> newArgs;
    for (auto &r : *expr)
      if (!cast<EllipsisExpr>(r.getExpr())) {
        newArgs.push_back(r.getExpr());
        newArgs.back()->setAttribute(Attr::ExprSequenceItem);
      }
    newArgs.push_back(part.args);
    auto mask = expr->hasAttribute(Attr::ExprVirtual) ? "v" + part.known : part.known;
    auto partialCall = generatePartialCall(mask, calleeFn->getFunc(),
                                           N<TupleExpr>(newArgs), part.kwArgs);
    std::string var = getTemporaryVar("part");
    Expr *call = nullptr;
    if (!part.var.empty()) {
      // Callee is already a partial call
      auto stmts = cast<StmtExpr>(expr->expr)->items;
      stmts.push_back(N<AssignStmt>(N<IdExpr>(var), partialCall));
      call = N<StmtExpr>(stmts, N<IdExpr>(var));
    } else {
      // New partial call: `(part = Partial(stored_args...); part)`
      call = N<StmtExpr>(N<AssignStmt>(N<IdExpr>(var), partialCall), N<IdExpr>(var));
    }
    call->setAttribute(Attr::ExprPartial);
    resultExpr = transform(call);
  } else {
    // Case: normal function call
    unify(expr->getType(), calleeFn->getRetType());
    if (!ctx->state.narrowings.empty() && !isPureNarrowingCall(calleeFn.get())) {
      downgradeNarrowingsOnCall();
    }
    if (done) {
      if (dispatch && dispatch->value != -1) {
        ctx->cache->superCallSignatures[dispatch->value] = calleeFn;
      } else if (!expr->hasAttribute(Attr::Internal) &&
                 getUnmangledName(calleeFn->getFuncName()) == "__init__") {
        if (auto realization =
                in(getFunction(calleeFn.get())->realizations, calleeFn->realizedName()))
          (*realization)->checkInitialization = true;
      }
      if (selfTyp && calleeFn->canRealize())
        if (auto id = registerVirtualCall(calleeFn, selfTyp))
          expr->setAttribute(Attr::ExprVirtual, static_cast<int64_t>(id));
      expr->setDone();
    }
  }
}

void TypecheckVisitor::validateCall(CallExpr *expr) {
  if (expr->hasAttribute(Attr::Validated))
    return;
  bool namesStarted = false, foundEllipsis = false;
  for (auto &a : *expr) {
    if (a.name.empty() && namesStarted &&
        !(cast<KeywordStarExpr>(a.value) || cast<EllipsisExpr>(a.value)))
      E(Error::CALL_NAME_ORDER, a.value);
    if (!a.name.empty() && (cast<StarExpr>(a.value) || cast<KeywordStarExpr>(a.value)))
      E(Error::CALL_NAME_STAR, a.value);
    if (cast<EllipsisExpr>(a.value) && foundEllipsis)
      E(Error::CALL_ELLIPSIS, a.value);
    foundEllipsis |= static_cast<bool>(cast<EllipsisExpr>(a.value));
    namesStarted |= !a.name.empty();
  }
  expr->setAttribute(Attr::Validated);
}

/// Transform call arguments. Expand *args and **kwargs to the list of @c CallArg
/// objects.
/// @return false if expansion could not be completed; true otherwise
bool TypecheckVisitor::transformCallArgs(CallExpr *expr, PartialCallData &part) {
  auto &emptyExpansions = part.emptyExpansions;
  for (auto ai = 0; ai < expr->size();) {
    if (auto star = cast<StarExpr>((*expr)[ai].getExpr())) {
      // Case: *args expansion
      star->expr = extractCallArg(star->getExpr());
      auto typ = star->getExpr()->getClassType();
      while (typ && typ->is(StdlibTypes::Optional)) {
        star->expr =
            transform(N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), star->getExpr()));
        typ = star->getExpr()->getClassType();
      }
      if (!typ) // Process later
        return false;
      bool fixed = typ->is(StdlibTypes::FixedDict);
      if (fixed) {
        star->expr = transform(N<CallExpr>(N<DotExpr>(star->getExpr(), "keys")));
        typ = star->getExpr()->getClassType();
        if (!typ)
          return false;
      }
      if (!typ->isRecord())
        E(Error::CALL_BAD_UNPACK, (*expr)[ai], typ->prettyString());
      auto fields = getClassFields(typ);
      Expr *head = star->getExpr(), *lead = nullptr;
      if (hasSideEffect(head)) {
        // Keep the evaluation even if there are no runtime fields to read.
        if (fields.empty() ||
            (typ->literalTuple && std::ranges::all_of(typ->generics, [](const auto &g) {
               return g.getType()->getStatic();
             }))) {
          emptyExpansions.emplace_back(ai, head);
        } else {
          auto var = getTemporaryVar("star");
          lead = N<AssignExpr>(N<IdExpr>(var), head);
          head = N<IdExpr>(var);
        }
      }
      for (size_t i = 0; i < fields.size(); i++, ai++) {
        auto *literal = typ->literalTuple ? (*typ)[i]->getStatic() : nullptr;
        auto *value = literal ? literal->getStaticExpr()
                              : N<DotExpr>(clone(lead ? lead : head), fields[i].name);
        if (!literal)
          lead = nullptr;
        expr->items.insert(expr->items.begin() + ai, CallArg{"", transform(value)});
      }
      expr->items.erase(expr->items.begin() + ai);
    } else if (const auto kwstar = cast<KeywordStarExpr>((*expr)[ai].getExpr())) {
      // Case: **kwargs expansion
      kwstar->expr = extractCallArg(kwstar->getExpr());
      auto typ = kwstar->getExpr()->getClassType();
      while (typ && typ->is(StdlibTypes::Optional)) {
        kwstar->expr =
            transform(N<CallExpr>(N<IdExpr>(FN_OPTIONAL_UNWRAP), kwstar->getExpr()));
        typ = kwstar->getExpr()->getClassType();
      }
      if (!typ)
        return false;
      Expr *head = kwstar->getExpr(), *lead = nullptr;
      if (hasSideEffect(head)) {
        auto var = getTemporaryVar("star");
        lead = N<AssignExpr>(N<IdExpr>(var), head);
        head = N<IdExpr>(var);
      }
      bool fixed = typ->is(StdlibTypes::FixedDict);
      if (typ->isRecord()) {
        const auto fields = getRecordFields(typ);
        if (fields.empty() && lead)
          emptyExpansions.emplace_back(ai, kwstar->getExpr());
        for (const auto &field : fields) {
          if (fixed && field.name.empty())
            E(Error::CUSTOM, kwstar,
              "empty fixed dictionary keys cannot be expanded as keyword arguments");
          expr->items.insert(
              expr->items.begin() + ai,
              CallArg{field.name,
                      transform(getRecordField(clone(lead ? lead : head), field))});
          lead = nullptr;
          ++ai;
        }
        expr->items.erase(expr->items.begin() + ai);
      } else {
        E(Error::CALL_BAD_KWUNPACK, (*expr)[ai], typ->prettyString());
      }
    } else {
      // Case: normal argument (no expansion)
      if (auto *literal = cast<DictExpr>((*expr)[ai].getExpr())) {
        // Defer nested literals
        prepareDictLiteral(literal);
      } else {
        (*expr)[ai].value = extractCallArg((*expr)[ai].getExpr());
      }
      ai++;
    }
  }

  // Check if some argument names are reused after the expansion
  std::set<std::string> seen;
  for (auto &a : *expr)
    if (!a.name.empty()) {
      if (in(seen, a.name))
        E(Error::CALL_REPEATED_NAME, a, a.name);
      seen.insert(a.name);
    }

  return true;
}

/// Save an argument and preserve static annotations.
Expr *TypecheckVisitor::extractCallArg(Expr *expr) {
  std::string name;
  if (auto *capture = expr->getAttribute<ir::StringValueAttribute>(Attr::ExprCapture)) {
    name = capture->value;
    expr->eraseAttribute(Attr::ExprCapture);
  }
  expr = transform(expr);
  if (name.empty())
    return expr;
  return transform(
      N<StmtExpr>(N<AssignStmt>(N<IdExpr>(name), expr, getParamType(expr->getType())),
                  N<IdExpr>(name)));
}

/// Normalize Optional construction without introducing redundant value layers.
/// Empty constructors must keep their arguments for deferred inference
/// (optional_canonicalization); other calls use ordinary constructor matching.
Expr *TypecheckVisitor::transformOptionalCall(CallExpr *expr, ClassType *type) {
  if (expr->empty()) {
    auto value = N<NoneExpr>();
    value->setType(type->shared_from_this());
    return transform(value);
  }
  if (expr->size() != 1 ||
      (!expr->begin()->name.empty() && expr->begin()->name != "what"))
    return nullptr;

  auto &argument = expr->begin()->value;
  argument = transform(argument);
  auto argumentType = argument->getType();
  if (argumentType->is(StdlibTypes::Optional) &&
      type->unify(argumentType, nullptr) >= 0)
    return argument;
  if (!argumentType->is(StdlibTypes::NoneType))
    return nullptr;
  if (extractClassGeneric(type)->getUnbound())
    return argument;
  auto member = N<IdExpr>("T");
  member->setType(instantiateTypeVar(extractClassGeneric(type)));
  member->setDone();
  return transform(
      N<CallExpr>(N<DotExpr>(expr->getExpr(), "_from_none"), argument, member));
}

/// Extract the @c FuncType that represents the function to be called by the callee.
/// Also handle special callees: constructors and partial functions.
/// @return a pair with the callee's @c FuncType and the replacement expression
///         (when needed; otherwise nullptr).
std::pair<std::shared_ptr<FuncType>, Expr *>
TypecheckVisitor::getCalleeFn(CallExpr *expr, PartialCallData &part) {
  auto callee = expr->getExpr()->getClassType();
  if (!callee) {
    // Case: unknown callee, wait until it becomes known
    return {nullptr, nullptr};
  }

  if (expr->hasAttribute(Attr::TupleCall) &&
      (extractType(expr->getExpr())->is(StdlibTypes::Tuple) ||
       (callee->getFunc() &&
        startswith(callee->getFunc()->ast->name, "std.internal.static.tuple."))))
    return {nullptr, nullptr};

  if (isTypeExpr(expr->getExpr())) {
    auto typ = expr->getExpr()->getClassType();
    if (!isId(expr->getExpr(), StdlibTypes::Type))
      typ = extractClassGeneric(typ)->getClass();
    if (!typ)
      return {nullptr, nullptr};
    if (typ->is(StdlibTypes::Optional))
      if (auto value = transformOptionalCall(expr, typ))
        return {nullptr, value};
    if (typ->is(getMangledClass("std.internal.types.error", "OSError"))) {
      auto factory = transform(
          N<CallExpr>(N<DotExpr>(expr->getExpr(), "_construct"), expr->items));
      return {nullptr, factory};
    }
    if (typ->isRecord()) {
      if (expr->hasAttribute(Attr::TupleCall)) {
        expr->eraseAttribute(Attr::TupleCall);
      }
      // Case: tuple constructor. Transform to: `T.__new__(args)`
      auto e =
          transform(N<CallExpr>(N<DotExpr>(expr->getExpr(), "__new__"), expr->items));
      return {nullptr, e};
    }

    // Reference classes with a custom __new__ receive constructor arguments.
    // enum_test / class_custom_new: cache arguments so __new__ and __init__
    // see the same values without evaluating side effects twice.
    auto allocators = findMethod(typ, "__new__");
    // match_optional_nodes: internal reference types such as Any implement
    // their own zero-argument allocator and retain that calling convention.
    bool customNew = !getClass(typ)->ast->hasAttribute(Attr::Internal) &&
                     !allocators.empty() &&
                     !allocators.front()->ast->hasAttribute(Attr::AutoGenerated);
    std::vector<Stmt *> stmts;
    auto args = expr->items;
    auto initArgs = args;
    if (customNew)
      for (size_t i = 0; i < args.size(); ++i) {
        // So custom __new__ must get all the same arguments as __init__.
        // We must save them to temp vars to reuse their values
        auto name = getTemporaryVar("ctor_arg");
        auto *star = cast<StarExpr>(args[i].getExpr());
        auto *kwstar = cast<KeywordStarExpr>(args[i].getExpr());
        auto *value = star     ? star->getExpr()
                      : kwstar ? kwstar->getExpr()
                               : args[i].getExpr();
        // Mark it as a capture so not to forget Literal/FixedDict ann
        value->setAttribute(Attr::ExprCapture, name);
        auto *saved = N<IdExpr>(name);
        initArgs[i].value = star     ? static_cast<Expr *>(N<StarExpr>(saved))
                            : kwstar ? static_cast<Expr *>(N<KeywordStarExpr>(saved))
                                     : saved;
      }

    // The generated allocator still takes no arguments; __init__ receives them.
    Expr *var = N<IdExpr>(getTemporaryVar("ctr"));
    stmts.push_back(N<AssignStmt>(
        clone(var), N<CallExpr>(N<DotExpr>(expr->getExpr(), "__new__"),
                                customNew ? args : std::vector<CallArg>{})));
    auto initializers = findMethod(typ, "__init__");
    // Check if object.__init__ (which is a stub) is being used (no default __init__).
    bool ignoreInit = customNew && initializers.empty();
    if (!ignoreInit) {
      auto init =
          N<ExprStmt>(N<CallExpr>(N<DotExpr>(clone(var), "__init__"), initArgs));
      // class_custom_new: a factory may return another type, in which case its
      // result must not be initialized as T.
      stmts.push_back(customNew ? static_cast<Stmt *>(N<IfStmt>(
                                      N<CallExpr>(N<IdExpr>(StdlibTypes::IsInstance),
                                                  clone(var), clone(expr->getExpr())),
                                      init))
                                : init);
    }
    return {nullptr, transform(N<StmtExpr>(stmts, clone(var)))};
  }

  if (auto partType = callee->getPartial()) {
    auto mask = partType->getPartialMask();
    if (partType->isPartialVirtual())
      expr->setAttribute(Attr::ExprVirtual, -1);
    auto genFn = partType->getPartialFunc()->generalize(0);
    auto calleeFn =
        std::static_pointer_cast<types::FuncType>(instantiateType(genFn.get()));
    if (!partType->isPartialEmpty() || std::ranges::any_of(mask, [](char c) {
          return c != ClassType::PartialFlag::Missing;
        })) {
      // Case: calling partial object `p`. Transform roughly to
      // `part = callee; partial_fn(*part.args, args...)`
      Expr *var = N<IdExpr>(part.var = getTemporaryVar("partcall"));
      auto id = N<IdExpr>(calleeFn->getFuncName());
      id->setType(calleeFn);
      id->setAttribute(Attr::ExprDoNotRealize);
      auto *callee = N<StmtExpr>(N<AssignStmt>(clone(var), expr->getExpr()), id);
      callee->setAttribute(Attr::ExprDoNotRealize);
      expr->expr = transform(callee);
      part.known = mask;
    } else {
      auto *id = N<IdExpr>(calleeFn->getFuncName());
      id->setAttribute(Attr::ExprDoNotRealize);
      Expr *callee = id;
      if (hasSideEffect(expr->getExpr())) {
        // In case this partial is returned from a fn that might have side effects
        callee = N<StmtExpr>(N<ExprStmt>(expr->getExpr()), id);
        callee->setAttribute(Attr::ExprDoNotRealize);
      }
      expr->expr = transform(callee);
    }
    seqassert(expr->getExpr()->getType()->getFunc(), "not a function: {}",
              *(expr->getExpr()->getType()));
    unify(expr->getExpr()->getType(), calleeFn);

    // Bind captured values using the same AST/value index mapping as call probes.
    auto captured = getPartialArgTypes(calleeFn.get(), partType);
    for (size_t si = 0, vi = 0; si < mask.size(); ++si)
      if ((*calleeFn->ast)[si].isValue()) {
        if (mask[si] == ClassType::PartialFlag::Included)
          unify(extractFuncArgType(calleeFn.get(), vi), captured[si]);
        ++vi;
      }
    return {calleeFn, nullptr};
  } else if (!callee->getFunc()) {
    // Case: callee is not a function. Try __call__ method instead
    return {nullptr, transform(N<CallExpr>(N<DotExpr>(expr->getExpr(), "__call__"),
                                           expr->items))};
  } else {
    return {std::static_pointer_cast<types::FuncType>(
                callee->getFunc()->shared_from_this()),
            nullptr};
  }
}

/// Reorder the call arguments to match the signature order. Ensure that every @c
/// CallArg has a set name. Form *args/**kwargs tuples if needed, and use partial
/// and default values where needed.
/// @example
///   `foo(1, 2, baz=3, baf=4)` -> `foo(a=1, baz=2, args=(3, ), kwargs={'baf': 4})`
Expr *TypecheckVisitor::callReorderArguments(FuncType *calleeFn, CallExpr *expr,
                                             PartialCallData &part) {
  const bool pendingDicts = std::ranges::any_of(expr->items, [](const auto &argument) {
    return cast<DictExpr>(argument.getExpr()) != nullptr;
  });
  bool expandedDicts = false;
  auto expandDict = [&](CallArg &argument) {
    if (auto *literal = cast<DictExpr>(argument.getExpr())) {
      argument.value = extractCallArg(literal);
      expandedDicts = true;
    }
  };
  const bool retryDispatch =
      isDispatch(expr->getExpr()->getType()) && !isDispatch(calleeFn);

  bool inOrder = true;
  std::vector<std::pair<size_t, Expr **>> ordered;

  std::vector<CallArg> args;    // stores ordered and processed arguments
  std::vector<Expr *> typeArgs; // stores type and static arguments (e.g., `T: type`)
  int64_t starIdx = -1;         // for *args
  bool literalTuple = false;
  std::vector<Expr *> starArgs;
  int64_t kwStarIdx = -1; // for **kwargs
  std::vector<std::string> kwStarNames;
  std::vector<Expr *> kwStarArgs;
  auto newMask = std::string(calleeFn->ast->size(), ClassType::PartialFlag::Included);

  // Extract pi-th partial argument from a partial object
  auto getPartialArg = [&](size_t pi) {
    auto id = transform(N<DotExpr>(N<IdExpr>(part.var), "args"));
    // Manually call @c transformStaticTupleIndex to avoid spurious InstantiateExpr
    auto ex = transformStaticTupleIndex(id->getClassType(), id, N<IntExpr>(pi));
    seqassert(ex.first && ex.second, "partial indexing failed: {}", *(id->getType()));
    return ex.second;
  };

  auto addReordered = [&](size_t i) -> bool {
    Expr **e = &((*expr)[i].value);
    if (hasSideEffect(*e)) {
      if (!ordered.empty() && i < ordered.back().first)
        inOrder = false;
      ordered.emplace_back(i, e);
      return true;
    }
    return false;
  };

  // Handle reordered arguments (see @c reorderNamedArgs for details)
  bool partial = false;
  auto reorderFn = [&](int starArgIndex, int kwstarArgIndex, const CallArgSlots &slots,
                       bool _partial) {
    partial = _partial;
    return withClassGenerics(
        calleeFn,
        [&]() {
          if (pendingDicts) {
            for (size_t si = 0, vi = 0; si < slots.size(); ++si) {
              const auto &parameter = (*calleeFn->ast)[si];
              if (parameter.isGeneric())
                continue;
              auto *expected = extractFuncArgType(calleeFn, vi++);
              if ((si == starArgIndex || si == kwstarArgIndex) && parameter.getType())
                expected = extractType(transform(clone(parameter.getType())));
              for (auto index : slots[si])
                if (auto *literal = cast<DictExpr>((*expr)[index].getExpr());
                    literal && !literal->getExpectedType())
                  literal->setExpectedType(expected);
            }
            for (auto &argument : *expr)
              expandDict(argument);
          }
          if (retryDispatch && expandedDicts)
            return 0;
          for (size_t si = 0, pi = 0, gi = 0; si < slots.size(); si++) {
            // Get the argument name to be used later
            auto [_, rn] = (*calleeFn->ast)[si].getNameWithStars();
            auto realName = getUnmangledName(rn);

            if ((*calleeFn->ast)[si].isGeneric()) {
              // Case: generic arguments. Populate typeArgs
              if (startswith(realName, "$")) {
                if (slots[si].empty()) {
                  if (!part.known.empty() &&
                      part.known[si] == ClassType::PartialFlag::Included) {
                    auto t = N<IdExpr>(realName);
                    t->setType(
                        calleeFn->funcGenerics[gi].getType()->shared_from_this());
                    typeArgs.emplace_back(t);
                  } else {
                    typeArgs.emplace_back(transform(N<IdExpr>(realName.substr(1))));
                  }
                } else {
                  typeArgs.emplace_back((*expr)[slots[si][0]].getExpr());
                  if (addReordered(slots[si][0]))
                    inOrder = false; // type arguments always need preprocessing
                }
                newMask[si] = ClassType::PartialFlag::Included;
              } else if (slots[si].empty()) {
                typeArgs.push_back(nullptr);
                newMask[si] = ClassType::PartialFlag::Missing;
              } else {
                typeArgs.push_back((*expr)[slots[si][0]].getExpr());
                newMask[si] = ClassType::PartialFlag::Included;
                if (addReordered(slots[si][0]))
                  inOrder = false; // type arguments always need preprocessing
              }
              gi++;
            } else if (si == starArgIndex &&
                       !(slots[si].size() == 1 &&
                         (*expr)[slots[si][0]].getExpr()->hasAttribute(
                             Attr::ExprStarArgument))) {
              // Case: *args. Build the tuple that holds them all
              literalTuple = isLiteralTupleParam((*calleeFn->ast)[si]);
              if (!part.known.empty()) {
                starArgs.push_back(N<StarExpr>(getPartialArg(-1)));
              }
              for (auto &e : slots[si]) {
                starArgs.push_back((*expr)[e].getExpr());
                addReordered(e);
              }
              starIdx = static_cast<int>(args.size());
              args.emplace_back(realName, nullptr);
              if (partial)
                newMask[si] = ClassType::PartialFlag::Missing;
            } else if (si == kwstarArgIndex &&
                       !(slots[si].size() == 1 &&
                         (*expr)[slots[si][0]].getExpr()->hasAttribute(
                             Attr::ExprKwStarArgument))) {
              // Case: **kwargs. Build the named tuple that holds them all
              std::unordered_map<std::string, int> newKeywords;
              for (auto argument : slots[si])
                newKeywords[(*expr)[argument].getName()] = argument;
              if (!part.known.empty()) {
                auto captured = transform(N<DotExpr>(N<IdExpr>(part.var), "kwargs"));
                for (auto &[name, value] : extractRecord(captured)) {
                  kwStarNames.emplace_back(name);
                  auto replacement = newKeywords.find(name);
                  if (replacement != newKeywords.end()) {
                    kwStarArgs.emplace_back((*expr)[replacement->second].getExpr());
                    addReordered(replacement->second);
                    newKeywords.erase(replacement);
                  } else {
                    kwStarArgs.emplace_back(transform(value));
                  }
                }
              }
              for (auto argument : slots[si]) {
                if (!in(newKeywords, (*expr)[argument].getName()))
                  continue;
                kwStarNames.emplace_back((*expr)[argument].getName());
                kwStarArgs.emplace_back((*expr)[argument].getExpr());
                addReordered(argument);
              }

              kwStarIdx = static_cast<int>(args.size());
              args.emplace_back(realName, nullptr);
              if (partial)
                newMask[si] = ClassType::PartialFlag::Missing;
            } else if (slots[si].empty()) {
              // Case: no arguments provided.
              if (!part.known.empty() &&
                  part.known[si] == ClassType::PartialFlag::Included) {
                // Case 1: Argument captured by partial
                args.emplace_back(realName, getPartialArg(pi));
                pi++;
              } else if (startswith(realName, "$")) {
                // Case 3: Local name capture
                bool added = false;
                if (partial) {
                  if (auto val = ctx->find(realName.substr(1))) {
                    if (val->isFunc() && val->getType()->getFunc()->ast->getName() ==
                                             calleeFn->ast->getName()) {
                      // Special case: fn(fn=fn)
                      // Delay this one.
                      args.emplace_back(
                          realName, transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL)));
                      newMask[si] = ClassType::PartialFlag::Missing;
                      added = true;
                    }
                  }
                }
                if (!added)
                  args.emplace_back(realName, transform(N<IdExpr>(realName.substr(1))));
              } else if ((*calleeFn->ast)[si].getDefault()) {
                // Case 4: Default is present
                if (auto ai = cast<IdExpr>((*calleeFn->ast)[si].getDefault())) {
                  // Non-values (Ids / .default names)
                  auto slot = ctx->find(ai->getValue());
                  // Compiler-owned module slots keep definition-time values
                  // without storing another copy.
                  // Local/method defaults and user globals still need capturing.
                  bool globalDefault = slot && slot->isGlobal() &&
                                       startswith(ai->getValue(), ".default.") &&
                                       !calleeFn->ast->hasAttribute(Attr::ParentClass);
                  if (partial)
                    newMask[si] = ClassType::PartialFlag::Default;
                  if (!part.known.empty() &&
                      part.known[si] == ClassType::PartialFlag::Default) {
                    // Case 4a/1: Default already captured by partial.
                    args.emplace_back(realName, getPartialArg(pi));
                    pi++;
                  } else if (partial && globalDefault) {
                    args.emplace_back(
                        realName, transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL)));
                    newMask[si] = ClassType::PartialFlag::Missing;
                  } else {
                    auto e = transform(N<IdExpr>(ai->getValue()));
                    seqassert(e->getType()->getLink(), "not a link type");
                    args.emplace_back(realName, e);
                  }
                } else if (!partial) {
                  // Case 4b: Values / non-Id defaults (None, etc.)
                  args.emplace_back(realName, getCallDefault((*calleeFn->ast)[si]));
                } else {
                  args.emplace_back(realName,
                                    transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL)));
                  newMask[si] = ClassType::PartialFlag::Missing;
                }
              } else if (partial) {
                // Case 5: This is partial call. Just add ... for missing arguments
                args.emplace_back(realName,
                                  transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL)));
                newMask[si] = ClassType::PartialFlag::Missing;
              } else {
                seqassert(expr, "cannot happen");
              }
            } else {
              // Case: argument provided
              seqassert(slots[si].size() == 1, "call transformation failed");

              args.emplace_back(realName, (*expr)[slots[si][0]].getExpr());
              addReordered(slots[si][0]);
            }
          }
          return 0;
        },
        true);
  };

  // Reorder arguments if needed
  part.args = part.kwArgs = nullptr; // Stores partial *args/**kwargs expression
  if (expr->hasAttribute(Attr::ExprOrderedCall)) {
    args = expr->items;
  } else {
    reorderNamedArgs(
        calleeFn, expr->items, reorderFn,
        [&](error::Error e, const SrcInfo &o, const std::string &errorMsg) {
          E(Error::CUSTOM, o, errorMsg.c_str());
          return -1;
        },
        part.known);
  }

  if (!part.emptyExpansions.empty())
    return emitEmptyExpansionPreamble(expr, part);
  if (retryDispatch && expandedDicts) {
    if (std::ranges::any_of(expr->items, [](const auto &argument) {
          return cast<DictExpr>(argument.getExpr()) != nullptr;
        }))
      return expr; // still need inference.
    return transform(expr);
  }

  // Do reordering
  if (!inOrder) {
    std::vector<Stmt *> prepends;
    std::ranges::sort(ordered,
                      [](const auto &a, const auto &b) { return a.first < b.first; });
    for (auto &eptr : ordered | std::views::values) {
      auto name = getTemporaryVar("call");
      auto front = transform(
          N<AssignStmt>(N<IdExpr>(name), *eptr, getParamType((*eptr)->getType())));
      auto swap = transform(N<IdExpr>(name));
      *eptr = swap;
      prepends.emplace_back(front);
    }
    // getCalleeFn has already replaced the partial with its underlying function.
    // Restore the saved partial args and run its setup before new arguments,
    // without retaining the trailing, potentially unresolved function expression from
    // the StmtExpr.
    if (!part.var.empty()) {
      const auto &calleeStmts = cast<StmtExpr>(expr->expr)->items;
      prepends.insert(prepends.begin(), calleeStmts.begin(), calleeStmts.end());
      expr->expr = N<IdExpr>(part.var);
    }
    return transform(N<StmtExpr>(prepends, expr));
  }

  // Handle *args
  if (starIdx != -1) {
    Expr *se = packStarArguments(starArgs, literalTuple);
    if (!se)
      return expr;
    if (partial) {
      part.args = se;
      args[starIdx].value = transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL));
    } else {
      args[starIdx].value = se;
    }
  }

  // Handle **kwargs
  if (kwStarIdx != -1) {
    auto kwid = generateKwId(kwStarNames);
    auto kwe = transform(N<CallExpr>(N<IdExpr>(StdlibTypes::FixedDict),
                                     N<TupleExpr>(kwStarArgs), N<IntExpr>(kwid)));
    kwe->setAttribute(Attr::ExprKwStarArgument);
    if (partial) {
      part.kwArgs = kwe;
      args[kwStarIdx] = transform(N<EllipsisExpr>(EllipsisExpr::PARTIAL));
    } else {
      args[kwStarIdx] = kwe;
    }
  }

  // Populate partial data
  if (part.args != nullptr)
    part.args->setAttribute(Attr::ExprSequenceItem);
  if (part.kwArgs != nullptr)
    part.kwArgs->setAttribute(Attr::ExprSequenceItem);
  if (part.isPartial) {
    expr->items.pop_back();
    if (!part.args)
      part.args = transform(N<TupleExpr>()); // use ()
    if (!part.kwArgs)
      part.kwArgs = transform(N<CallExpr>(N<IdExpr>(StdlibTypes::FixedDict)));
  }

  // Unify function type generics with the provided generics
  seqassert((expr->hasAttribute(Attr::ExprOrderedCall) && typeArgs.empty()) ||
                (!expr->hasAttribute(Attr::ExprOrderedCall) &&
                 typeArgs.size() == calleeFn->funcGenerics.size()),
            "bad vector sizes");
  if (!expr->hasAttribute(Attr::ExprOrderedCall))
    unifyCallGenerics(calleeFn, typeArgs, partial);

  expr->items = args;
  expr->setAttribute(Attr::ExprOrderedCall);
  part.known = newMask;
  return nullptr;
}

Expr *TypecheckVisitor::emitEmptyExpansionPreamble(CallExpr *expr,
                                                   const PartialCallData &part) {
  auto call = clone(expr);
  std::vector<Stmt *> statements;
  while (auto suite = cast<StmtExpr>(call->getExpr())) {
    statements.insert(statements.end(), suite->items.begin(), suite->items.end());
    call->expr = suite->getExpr();
  }
  // Preserve the saved partial's captures when retrying argument expansion.
  if (!part.var.empty())
    call->expr = N<IdExpr>(part.var);
  if (hasSideEffect(call->getExpr())) {
    auto temporary = getTemporaryVar("fixed.callee");
    statements.push_back(N<AssignStmt>(N<IdExpr>(temporary), call->getExpr()));
    call->expr = N<IdExpr>(temporary);
  }
  int previous = 0;
  for (const auto &[position, value] : part.emptyExpansions) {
    for (; previous < position; ++previous) {
      auto temporary = getTemporaryVar("fixed.argument");
      auto *argument = (*call)[previous].getExpr();
      // Preserve Literal annotations
      statements.push_back(N<AssignStmt>(N<IdExpr>(temporary), argument,
                                         getParamType(argument->getType())));
      (*call)[previous].value = N<IdExpr>(temporary);
    }
    statements.push_back(N<ExprStmt>(value));
  }
  return transform(N<StmtExpr>(statements, call));
}

Expr *TypecheckVisitor::packStarArguments(const std::vector<Expr *> &starArgs,
                                          bool literalTuple) {
  Expr *se;
  if (literalTuple) {
    // Expand any saved partial pack before an ordinary tuple constructor erases
    // the static types. The saved pack is always the first input.
    PartialCallData expansion;
    auto *packed = N<CallExpr>(N<IdExpr>(StdlibTypes::Tuple), starArgs);
    if (!transformCallArgs(packed, expansion))
      return nullptr;
    std::vector<Expr *> values;
    std::vector<Type *> types;
    std::vector<TypePtr> originalTypes;
    for (const auto &argument : *packed) {
      auto *value = argument.getExpr();
      auto *type = value->getType();
      if (!type || (type->getStaticKind() && !type->getStatic()))
        return nullptr;
      values.push_back(value);
      types.push_back(type);
      originalTypes.push_back(type->shared_from_this());
    }
    auto *tuple = transform(N<TupleExpr>(values));
    if (!tuple->getClassType())
      return nullptr;
    auto packType = makeLiteralTupleType(types, tuple->getClassType());
    se = castTupleRepresentation(tuple, packType.get());
    if (!expansion.emptyExpansions.empty()) {
      std::vector<Stmt *> preamble;
      for (auto &[_, value] : expansion.emptyExpansions)
        preamble.push_back(N<ExprStmt>(value));
      se = N<StmtExpr>(preamble, se);
    }
    se = transform(se);
    se->setAttribute(Attr::ExprStarArgument);
  } else {
    se = N<TupleExpr>(starArgs);
    se->setAttribute(Attr::ExprStarArgument);
    se = transform(se);
  }
  return se;
}

void TypecheckVisitor::unifyCallGenerics(FuncType *calleeFn,
                                         const std::vector<Expr *> &typeArgs,
                                         bool partial) {
  if (calleeFn->funcGenerics.empty())
    return;
  const auto &niGenerics = calleeFn->ast->getNonInferrableGenerics();
  for (size_t si = 0; si < calleeFn->funcGenerics.size(); si++) {
    const auto &gen = calleeFn->funcGenerics[si];
    if (typeArgs[si]) {
      auto typ = extractType(typeArgs[si]);
      if (gen.staticKind && !typ->getStaticKind()) {
        E(Error::EXPECTED_STATIC, typeArgs[si]);
      }
      unify(typ, gen.getType());
    } else {
      if (isUnbound(gen.getType()) && !partial && in(niGenerics, gen.name)) {
        E(Error::CUSTOM, getSrcInfo(), "generic '{}' not provided",
          getUnmangledName(gen.name));
      }
    }
  }
}

/// Unify the call arguments' types with the function declaration signatures.
/// Also apply argument transformations to ensure the type compatibility and handle
/// default generics.
/// @example
///   `foo(1, 2)` -> `foo(1, Optional(2), T=int)`
bool TypecheckVisitor::typecheckCallArgs(FuncType *calleeFn, std::vector<CallArg> &args,
                                         const PartialCallData &partial) {
  bool wrappingDone = true;          // tracks whether all arguments are wrapped
  std::vector<TypePtr> replacements; // list of replacement arguments

  // Unify Self with the argument so that generics (e.g. N in Int[N].__lshift__)
  // propagate
  auto *parent = calleeFn->funcParent ? calleeFn->funcParent->getClass() : nullptr;
  if (parent && !parent->canRealize() && !args.empty() && !calleeFn->ast->empty() &&
      !calleeFn->ast->hasAttribute(Attr::StaticMethod) &&
      getUnmangledName(calleeFn->ast->front().getName()) == "self") {
    if (auto *receiver =
            getUnderlyingStaticType(args.front().value->getType())->getClass())
      for (const auto &base : getClass(receiver)->mro)
        if (base->name == parent->name) {
          unify(parent, instantiateType(base.get(), receiver));
          break;
        }
  }

  withClassGenerics(
      calleeFn,
      [&]() {
        for (size_t i = 0, si = 0; i < calleeFn->ast->size(); i++) {
          if ((*calleeFn->ast)[i].isGeneric())
            continue;

          if (startswith((*calleeFn->ast)[i].getName(), "*") &&
              (*calleeFn->ast)[i].getType()) {
            // Special case: `*args: type` and `**kwargs: type`
            // Ignore for LiteralTuple
            if (auto callExpr = cast<CallExpr>(args[si].getExpr());
                callExpr && !isLiteralTupleParam((*calleeFn->ast)[i])) {
              auto typ = extractType(transform(clone((*calleeFn->ast)[i].getType())));
              if (startswith((*calleeFn->ast)[i].getName(), "**"))
                callExpr = cast<CallExpr>(callExpr->front().getExpr());
              for (auto &ca : *callExpr) {
                if (wrapExpr(&ca.value, typ, calleeFn)) {
                  unify(ca.getExpr()->getType(), typ);
                } else {
                  wrappingDone = false;
                }
              }
              auto name = callExpr->getClassType()->name;
              auto tup = transform(N<CallExpr>(N<IdExpr>(name), callExpr->items));
              if (startswith((*calleeFn->ast)[i].getName(), "**")) {
                args[si].value = transform(N<CallExpr>(
                    N<IdExpr>(getMangledMethod("", StdlibTypes::FixedDict, "__new__")),
                    tup,
                    N<IntExpr>(extractClassGeneric(args[si].getExpr()->getType())
                                   ->getIntStatic()
                                   ->value)));
              } else {
                args[si].value = tup;
              }
            }
            if (auto *parent = calleeFn->getParentType();
                parent && getUnmangledName(calleeFn->getFuncName()) == "__init__" &&
                in(getClass(parent)->deducedInitGenerics,
                   getUnmangledName((*calleeFn->ast)[i].getNameWithStars().second))) {
              // Fix deduced class generic for *args
              unify(extractFuncArgType(calleeFn, si), args[si].getExpr()->getType());
            }
            replacements.push_back(args[si].getExpr()->getType()->shared_from_this());
            // else this is empty and is a partial call; leave it for later
          } else if (partial.isPartial && !partial.known.empty() &&
                     partial.known[i] == ClassType::PartialFlag::Default) {
            // Defaults should not be unified (yet)!
            replacements.push_back(
                extractFuncArgType(calleeFn, si)->shared_from_this());
          } else {
            auto *original = extractFuncArgType(calleeFn, si);
            auto *expected =
                getCallArgType(calleeFn, i, si,
                               getUnderlyingStaticType(args[si].getExpr()->getType()));
            if (expected != original && !calleeFn->ast->getReturn() &&
                calleeFn->getRetType()->canRealize())
              calleeFn->generics[1].type = instantiateType(
                  getFunction(calleeFn->getFuncName())->getType()->getRetType());
            if (wrapExpr(&args[si].value, expected, calleeFn)) {
              unify(args[si].getExpr()->getType(), expected);
            } else {
              wrappingDone = false;
            }
            replacements.push_back(
                (!expected->getClass() ? args[si].getExpr()->getType() : expected)
                    ->shared_from_this());
          }
          si++;
        }
        return true;
      },
      true);

  // Realize arguments
  bool done = true;
  for (auto &a : args) {
    if (a.getExpr()->getType()->is(StdlibTypes::Optional)) {
      auto *payload = extractClassGeneric(a.getExpr()->getType());
      if (payload->getUnbound()) {
        auto pending = payload->shared_from_this();
        ctx->getBase()
            ->pendingDefaults[TypeContext::Base::NONE_ARGUMENT_DEFAULT_PRIORITY]
            .insert(pending);
        ctx->getBase()->pendingDefaults[0].erase(pending);
      }
    }
    // Previous unifications can qualify existing identifiers.
    // Transform again to get the full identifier
    if (realize(a.getExpr()->getType()))
      a.value = transform(a.getExpr());
    done &= a.getExpr()->isDone();
  }

  // Handle default generics
  if (!partial.isPartial)
    for (size_t i = 0, j = 0; wrappingDone && i < calleeFn->ast->size(); i++)
      if ((*calleeFn->ast)[i].isGeneric()) {
        if ((*calleeFn->ast)[i].getDefault() &&
            isUnbound(extractFuncGeneric(calleeFn, j))) {
          auto def = extractType(withClassGenerics(
              calleeFn,
              [&]() {
                return transform(clean_clone((*calleeFn->ast)[i].getDefault()));
              },
              true));
          unify(extractFuncGeneric(calleeFn, j), def);
        }
        j++;
      }

  calleeFn->replaceArgTypes(replacements);

  return done && wrappingDone;
}

/// Transform and typecheck the following special call expressions:
///   `superf(fn)`
///   `super()`
///   `__ptr__(var)`
///   `__array__[int](sz)`
///   `isinstance(obj, type)`
///   `static.len(tup)`
///   `hasattr(obj, "attr")`
///   `getattr(obj, "attr")`
///   `type(obj)`
///   `compile_err("msg")`
/// See below for more details.
std::pair<bool, Expr *> TypecheckVisitor::transformSpecialCall(CallExpr *expr) {
  if (expr->hasAttribute(Attr::ExprNoSpecial))
    return {false, nullptr};

  auto ei = cast<IdExpr>(expr->getExpr());
  if (!ei)
    return {false, nullptr};

  static const auto kSuper = getMangledFunc("", StdlibTypes::Super);
  static const auto kStaticPrint = getMangledFunc("std.internal.static", "print");
  if (ei->getValue() == kSuper)
    return expr->empty() ? std::pair<bool, Expr *>{true, transformSuper()}
                         : std::pair<bool, Expr *>{false, nullptr};
  if (ei->getValue() == kStaticPrint)
    return {false, transformStaticPrintFn(expr)};

  using Handler = Expr *(*)(TypecheckVisitor *, CallExpr *);
  static const std::unordered_map<std::string, Handler> dispatch = {
      {getMangledFunc("", StdlibTypes::SuperF),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformSuperF(e);
       }},
      {getMangledMethod("", StdlibTypes::FixedDict, "_index"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         auto *function = cast<IdExpr>(e->getExpr())->getType()->getFunc();
         auto *shape = tv->extractFuncGeneric(function, 0);
         auto *key = tv->extractFuncGeneric(function, 1);
         if (!shape->canRealize() || !key->canRealize())
           return nullptr;
         const auto &names =
             tv->ctx->cache->generatedTupleNames.at(tv->getIntLiteral(shape));
         auto name = tv->getStrLiteral(key);
         auto position = std::find(names.begin(), names.end(), name);
         auto index =
             position == names.end() ? -1 : std::distance(names.begin(), position);
         return tv->transform(tv->N<IntExpr>(index));
       }},
      {getMangledFunc("", StdlibTypes::PtrOf),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * { return tv->transformPtr(e); }},
      {getMangledMethod("", StdlibTypes::InternalArray, "__new__"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformArray(e);
       }},
      {getMangledFunc("", StdlibTypes::IsInstance),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformIsInstance(e, true);
       }},
      {getMangledFunc("std.internal.static", "isinstance"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformIsInstance(e, false);
       }},
      {getMangledFunc("", StdlibTypes::IsSubclass),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformIsSubclass(e);
       }},
      {getMangledFunc("std.internal.static", "len"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticLen(e);
       }},
      {getMangledFunc("", StdlibTypes::HasAttr),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformHasAttr(e);
       }},
      {getMangledFunc("", StdlibTypes::HasAttrDynamic),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformHasAttr(e, true);
       }},
      {getMangledFunc("", StdlibTypes::GetAttr),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformGetAttr(e);
       }},
      {getMangledFunc("", StdlibTypes::SetAttr),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformSetAttr(e);
       }},
      {getMangledMethod("", StdlibTypes::Type, "__new__"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformTypeFn(e);
       }},
      {getMangledFunc("", StdlibTypes::CompileError),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformCompileError(e);
       }},
      {getMangledFunc("std.collections", "namedtuple"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformNamedTuple(e);
       }},
      {getMangledFunc("std.internal.static", "has_rtti"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformHasRttiFn(e);
       }},
      {getMangledMethod("std.internal.static", "function", "realized"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformRealizedFn(e);
       }},
      {getMangledMethod("std.internal.static", "function", "can_call"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnCanCall(e);
       }},
      {getMangledMethod("std.internal.static", "function", "has_type"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnArgHasType(e);
       }},
      {getMangledMethod("std.internal.static", "function", "get_type"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnArgGetType(e);
       }},
      {getMangledMethod("std.internal.static", "function", "args"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnArgs(e);
       }},
      {getMangledMethod("std.internal.static", "function", "arg_kind"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnArgKind(e);
       }},
      {getMangledMethod("std.internal.static", "function", "has_default"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnHasDefault(e);
       }},
      {getMangledMethod("std.internal.static", "function", "get_default"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnGetDefault(e);
       }},
      {getMangledMethod("std.internal.static", "function", "wrap_args"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFnWrapCallArgs(e);
       }},
      {getMangledFunc("std.internal.static", "vars"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticVars(e);
       }},
      {getMangledFunc("std.internal.static", "children"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticChildren(e);
       }},
      {getMangledFunc("std.internal.static", "tuple_type"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticTupleType(e);
       }},
      {getMangledFunc("std.internal.static", "format"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticFormat(e);
       }},
      {getMangledFunc("std.internal.static", "int_to_string"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticIntToStr(e);
       }},
      {getMangledFunc("std.internal.static", "platform"),
       [](TypecheckVisitor *tv, CallExpr *e) -> Expr * {
         return tv->transformStaticPlatform(e);
       }},
  };
  if (auto *handler = in(dispatch, ei->getValue()))
    return {true, (*handler)(this, expr)};
  return {false, nullptr};
}

/// Get the list that describes the inheritance hierarchy of a given type.
/// The first type in the list is the most recently inherited type.
std::vector<TypePtr> TypecheckVisitor::getMRO(ClassType *cls) {
  std::vector<TypePtr> result;
  if (!cls)
    return result;

  auto c = getClass(cls);
  const auto &mro = c->mro;
  for (const auto &umt : c->mro) {
    auto mt = instantiateType(umt.get(), cls);
    realize(mt.get()); // ensure that parent types are realized
    result.push_back(mt);
  }
  return result;
}

bool TypecheckVisitor::isSubtypeMRO(ClassType *sub, Type *base) {
  if (!sub || !base)
    return false;
  auto *c = getClass(sub);
  if (!c)
    return false;
  for (const auto &umt : c->mro) {
    auto mt = instantiateType(umt.get(), sub);
    if (canUnify(mt.get(), base))
      return true;
  }
  return false;
}

bool TypecheckVisitor::canUnify(Type *a, Type *b) {
  // Not same as a->unify(b, nullptr)
  // Example: Pair[int, str]->unify(Pair[?T1, ?T1]) is OK since it does not propagate!
  // but canUnify() is not OK
  // TODO: get rid of unify(self, nullptr)?
  if (!a || !b)
    return false;
  Type::Unification us;
  int s = a->unify(b, &us);
  us.undo();
  return s >= 0;
}

std::optional<bool> TypecheckVisitor::evalStaticTrue(Type *t) {
  if (!t || !t->getStaticKind() || !t->canRealize())
    return std::nullopt;
  if (auto *as = t->getStrStatic())
    return !as->value.empty();
  if (auto *ai = t->getIntStatic())
    return ai->value != 0;
  if (auto *ab = t->getBoolStatic())
    return ab->value;
  return std::nullopt;
}

/// Return a partial type call `Partial(args, kwargs, fn, mask)` for a given function
/// and a mask.
/// @param mask a 0-1 vector whose size matches the number of function arguments.
///             1 indicates that the argument has been provided and is cached within
///             the partial object.
Expr *TypecheckVisitor::generatePartialCall(const std::string &mask,
                                            types::FuncType *fn, Expr *args,
                                            Expr *kwargs) {
  if (!args)
    args = N<TupleExpr>(std::vector<Expr *>{N<TupleExpr>()});
  if (!kwargs)
    kwargs = N<CallExpr>(N<IdExpr>(StdlibTypes::FixedDict));

  auto efn = N<IdExpr>(fn->getFuncName());
  efn->setType(instantiateType(getStdLibType(StdlibTypes::UnrealizedType),
                               std::vector<types::Type *>{fn->getFunc()}));
  efn->setDone();
  Expr *call = N<CallExpr>(
      N<IdExpr>(StdlibTypes::Partial),
      std::vector<CallArg>{CallArg{"args", args}, CallArg{"kwargs", kwargs},
                           CallArg{"M", N<StringExpr>(mask)}, CallArg{"F", efn}});
  return call;
}

} // namespace codon::ast

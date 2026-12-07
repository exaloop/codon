// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

/// Transform tuples.
/// @example
///   `(a1, ..., aN)` -> `Tuple.__new__(a1, ..., aN)`
void TypecheckVisitor::visit(TupleExpr *expr) {
  resultExpr = transform(
      N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Tuple), "__new__"), expr->items));
}

/// Transform a list `[a1, ..., aN]` to the corresponding statement expression.
/// See @c transformComprehension
void TypecheckVisitor::visit(ListExpr *expr) {
  expr->setType(instantiateUnbound());
  if ((resultExpr = transformComprehension(StdlibTypes::List, "_append", expr->items,
                                           expr->getExpectedType()))) {
    resultExpr->setAttribute(Attr::ExprList);
  }
}

/// Transform a set `{a1, ..., aN}` to the corresponding statement expression.
/// See @c transformComprehension
void TypecheckVisitor::visit(SetExpr *expr) {
  expr->setType(instantiateUnbound());
  if ((resultExpr = transformComprehension(StdlibTypes::Set, "add", expr->items,
                                           expr->getExpectedType()))) {
    resultExpr->setAttribute(Attr::ExprSet);
  }
}

/// Transform a dictionary `{k1: v1, ..., kN: vN}` to a corresponding statement
/// expression. See @c transformComprehension
void TypecheckVisitor::visit(DictExpr *expr) {
  expr->setType(instantiateUnbound());
  if (auto *expected = expr->getExpectedType();
      expected && expected->is(getMangledClass("", "FixedDict"))) {
    prepareDictLiteral(expr, true);
    resultExpr = transformFixedDict(expr->items);
    return;
  }
  if ((resultExpr = transformComprehension(StdlibTypes::Dict, "__setitem__",
                                           expr->items, expr->getExpectedType()))) {
    resultExpr->setAttribute(Attr::ExprDict);
  }
}

/// Preserve literal containers until their dictionary context is known. Visit
/// other expressions now for source-order bindings (fixed_dict_nested_call_context).
Expr *TypecheckVisitor::prepareDictLiteral(Expr *expr, bool fixed) {
  Items<Expr *> *items = nullptr;
  if (auto *dict = cast<DictExpr>(expr)) {
    items = dict;
    if (fixed)
      dict->setExpectedType(getStdLibType(StdlibTypes::FixedDict));
  } else if (auto *tuple = cast<TupleExpr>(expr)) {
    items = tuple;
  } else if (auto *list = cast<ListExpr>(expr)) {
    items = list;
  } else if (auto *set = cast<SetExpr>(expr)) {
    items = set;
  } else if (auto *star = cast<StarExpr>(expr)) {
    star->expr = prepareDictLiteral(star->getExpr(), fixed);
    return star;
  } else if (auto *star = cast<KeywordStarExpr>(expr)) {
    star->expr = prepareDictLiteral(star->getExpr(), fixed);
    return star;
  }
  if (!items)
    return transform(expr);
  for (auto &item : *items)
    item = prepareDictLiteral(item, fixed);
  expr->setType(instantiateUnbound());
  return expr;
}

Expr *TypecheckVisitor::transformFixedDict(const std::vector<Expr *> &items) {
  std::vector<std::string> names;
  std::vector<Expr *> values;
  std::vector<Stmt *> statements;
  std::unordered_map<std::string, size_t> positions;
  auto append = [&](const std::string &name, Expr *value) {
    auto [position, inserted] = positions.emplace(name, names.size());
    if (inserted) {
      names.push_back(name);
      values.push_back(nullptr);
    }
    values[position->second] = value;
  };
  for (auto *item : items) {
    if (auto *spread = cast<KeywordStarExpr>(item)) {
      auto *value = transform(clone(spread->getExpr()));
      auto *type = value->getClassType();
      if (!type)
        return nullptr;
      if (!type->is(getMangledClass("", "FixedDict")))
        E(Error::CUSTOM, spread,
          "fixed dictionary literals can only expand fixed dictionaries");
      auto *shape = extractClassGeneric(type, 0);
      if (!shape->canRealize())
        return nullptr;
      const auto fields = getRecordFields(type);
      auto temporary = getTemporaryVar("fixed.spread");
      statements.push_back(N<AssignStmt>(N<IdExpr>(temporary), value));
      for (const auto &field : fields)
        append(field.name, getRecordField(N<IdExpr>(temporary), field));
      continue;
    }
    auto *pair = cast<TupleExpr>(item);
    if (!pair)
      pair = cast<TupleExpr>(item->getOrigExpr());
    if (!pair || pair->items.size() != 2)
      E(Error::CUSTOM, item, "fixed dictionary literals require string-keyed entries");
    auto *key = transform(clone(pair->items[0]));
    if (!key->getType())
      return nullptr;
    auto *literal = cast<StringExpr>(key);
    auto *constant = key->getType()->getStrStatic();
    if ((!literal || !literal->isSimple()) && !constant)
      E(Error::CUSTOM, key, "fixed dictionary keys must be compile-time strings");
    auto name = constant ? constant->value : literal->getValue();
    auto temporary = getTemporaryVar("fixed.entry");
    statements.push_back(N<AssignStmt>(N<IdExpr>(temporary), clone(item)));
    append(name, N<IndexExpr>(N<IdExpr>(temporary), N<IntExpr>(1)));
  }
  return transform(N<StmtExpr>(
      statements, N<CallExpr>(N<IdExpr>(getMangledClass("", "FixedDict")),
                              N<TupleExpr>(values), N<IntExpr>(generateKwId(names)))));
}

/// Fill a fresh list by index; only publish its length after the last write.
Expr *TypecheckVisitor::transformSizedListComprehension(GeneratorExpr *expr,
                                                        Expr *iter) {
  auto *loop = cast<ForStmt>(expr->getFinalSuite());
  auto *t = iter->getClassType();
  auto *source = N<IdExpr>(getTemporaryVar("source"));
  auto *size = N<IdExpr>(getTemporaryVar("size"));
  auto *index = N<IdExpr>(getTemporaryVar("index"));
  auto *result = N<IdExpr>(getTemporaryVar("gen"));
  auto *block = N<SuiteStmt>(
      N<AssignStmt>(clone(source), iter),
      N<AssignStmt>(clone(size), N<CallExpr>(N<DotExpr>(clone(source), "__len__"))));

  expr->setFinalExpr(N<CallExpr>(N<DotExpr>(clone(result), "_set"), clone(index),
                                 expr->getFinalExpr()));
  auto *body = N<SuiteStmt>(
      loop->getSuite(),
      N<AssignStmt>(clone(index), N<BinaryExpr>(clone(index), "+", N<IntExpr>(1)),
                    nullptr, AssignStmt::Update));
  Stmt *fill = nullptr;
  if (t->is(StdlibTypes::Tuple) && isHeterogenous(t)) {
    // The existing static tuple loop binds each field at its own type.
    auto *field = N<IdExpr>(getTemporaryVar("field"));
    fill = N<ForStmt>(clone(field), clone(source),
                      N<SuiteStmt>(N<AssignStmt>(loop->getVar(), field), body));
  } else if (!(t->is(StdlibTypes::Tuple) && !t->size() &&
               !cast<IdExpr>(loop->getVar()))) {
    // As with an ordinary loop, an empty tuple has no fields to unpack.
    Expr *item = nullptr;
    if (t->is(StdlibTypes::Range)) {
      item = N<CallExpr>(N<DotExpr>(clone(source), "_get"), clone(index));
    } else if (t->is(StdlibTypes::String)) {
      // As in str.__iter__, honor the string's indexing implementation.
      item = N<IndexExpr>(clone(source), clone(index));
    } else if (t->is(StdlibTypes::Tuple)) {
      // The empty tuple's iterator has element type int but never yields.
      if (t->size())
        item = N<CallExpr>(N<DotExpr>(N<IdExpr>("__magic__"), "getitem"), clone(source),
                           clone(index));
      else
        item = N<IntExpr>(0);
    } else {
      // List iteration snapshots the backing pointer even if the body resizes it.
      auto *ptr = N<IdExpr>(getTemporaryVar("data"));
      block->addStmt(N<AssignStmt>(clone(ptr), N<DotExpr>(clone(source), "_ptr")));
      item = N<IndexExpr>(ptr, clone(index));
      if (t->name == "bytes")
        item = N<CallExpr>(N<IndexExpr>(N<IdExpr>(StdlibTypes::Int), N<IntExpr>(64)),
                           item);
    }
    fill = N<WhileStmt>(N<BinaryExpr>(clone(index), "<", clone(size)),
                        N<SuiteStmt>(N<AssignStmt>(loop->getVar(), item), body));
  }
  block->addStmt(N<AssignStmt>(
      clone(result),
      N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::List), "_literal_new"),
                  clone(size))));
  block->addStmt(N<AssignStmt>(clone(index), N<IntExpr>(0)));
  block->addStmt(fill);
  block->addStmt(N<AssignStmt>(N<DotExpr>(clone(result), "_len"), size));
  return transform(N<StmtExpr>(block, result));
}

/// Transform comprehensions and generator expressions.
void TypecheckVisitor::visit(GeneratorExpr *expr) {
  // List comprehension optimization:
  // Use `iter.__len__()` when creating list if there is a single for loop
  // without any if conditions in the comprehension
  bool canOptimize =
      expr->kind == GeneratorExpr::ListGenerator && expr->loopCount() == 1;
  if (canOptimize) {
    auto iter = transform(clone(cast<ForStmt>(expr->getFinalSuite())->getIter()));
    auto ce = cast<CallExpr>(iter);
    if (IdExpr *id = nullptr; ce && ((id = cast<IdExpr>(ce->getExpr())))) {
      // Turn off this optimization for static items
      canOptimize &= !startswith(id->getValue(), "std.internal.static");
    }
    // A user-defined __len__ is only a reservation hint. Only the matching
    // builtin length/iteration pair justifies an unchecked destination write.
    if (auto *t = iter->getClassType(); canOptimize && t && t->canRealize()) {
      if (t->name == StdlibTypes::Range || t->name == StdlibTypes::List ||
          t->name == StdlibTypes::Tuple || t->name == StdlibTypes::String ||
          t->name == "bytes" ||
          t->name ==
              getMangledClass("std.internal.types.collections.tuple", "DynamicTuple")) {
        auto builtin = [&](const std::string &name) {
          auto *f = findBestMethod(t, name, std::vector<Type *>{t});
          auto *impl = f ? getFunction(f) : nullptr;
          auto *origin = impl ? in(ctx->cache->imports, impl->module) : nullptr;
          return origin && origin->ctx &&
                 origin->ctx->getModuleInfo().status == ImportFile::STDLIB;
        };
        if (!cast<ForStmt>(expr->getFinalSuite())->isAsync() && builtin("__len__") &&
            builtin("__iter__")) {
          resultExpr = transformSizedListComprehension(expr, iter);
          return;
        }
      }
    }
  }

  Expr *var = N<IdExpr>(getTemporaryVar("gen"));
  if (expr->kind == GeneratorExpr::ListGenerator) {
    // List comprehensions
    expr->setFinalExpr(
        N<CallExpr>(N<DotExpr>(clone(var), "_append"), expr->getFinalExpr()));
    auto suite = expr->getFinalSuite();
    auto noOptStmt = N<SuiteStmt>(
        N<AssignStmt>(clone(var), N<CallExpr>(N<IdExpr>(StdlibTypes::List))), suite);

    if (canOptimize) {
      auto optimizeVar = getTemporaryVar("i");
      auto origIter = cast<ForStmt>(expr->getFinalSuite())->getIter();

      auto optStmt = clone(noOptStmt);
      cast<ForStmt>((*cast<SuiteStmt>(optStmt))[1])->iter = N<IdExpr>(optimizeVar);
      optStmt = N<SuiteStmt>(
          N<AssignStmt>(N<IdExpr>(optimizeVar), clone(origIter)),
          N<AssignStmt>(
              clone(var),
              N<CallExpr>(N<IdExpr>(StdlibTypes::List),
                          N<CallExpr>(N<DotExpr>(N<IdExpr>(optimizeVar), "__len__")))),
          (*cast<SuiteStmt>(optStmt))[1]);
      resultExpr = N<IfExpr>(
          N<CallExpr>(N<IdExpr>("hasattr"), clone(origIter), N<StringExpr>("__len__")),
          N<StmtExpr>(optStmt, clone(var)), N<StmtExpr>(noOptStmt, var));
    } else {
      resultExpr = N<StmtExpr>(noOptStmt, var);
    }
    resultExpr = transform(resultExpr);
  } else if (expr->kind == GeneratorExpr::SetGenerator) {
    // Set comprehensions
    auto head = N<AssignStmt>(clone(var), N<CallExpr>(N<IdExpr>(StdlibTypes::Set)));
    expr->setFinalExpr(
        N<CallExpr>(N<DotExpr>(clone(var), "add"), expr->getFinalExpr()));
    auto suite = expr->getFinalSuite();
    resultExpr = transform(N<StmtExpr>(N<SuiteStmt>(head, suite), var));
  } else if (expr->kind == GeneratorExpr::DictGenerator) {
    // Dictionary comprehensions
    auto head = N<AssignStmt>(clone(var), N<CallExpr>(N<IdExpr>(StdlibTypes::Dict)));
    expr->setFinalExpr(N<CallExpr>(N<DotExpr>(clone(var), "__setitem__"),
                                   N<StarExpr>(expr->getFinalExpr())));
    auto suite = expr->getFinalSuite();
    resultExpr = transform(N<StmtExpr>(N<SuiteStmt>(head, suite), var));
  } else if (expr->kind == GeneratorExpr::TupleGenerator) {
    seqassert(expr->loopCount() == 1, "invalid tuple generator");
    auto gen = transform(cast<ForStmt>(expr->getFinalSuite())->getIter());
    if (!gen->getType()->canRealize())
      return; // Wait until the iterator can be realized

    auto block = N<SuiteStmt>();
    // `tuple = tuple_generator`
    auto tupleVar = getTemporaryVar("tuple");
    block->addStmt(N<AssignStmt>(N<IdExpr>(tupleVar), gen));

    auto forStmt = clone(cast<ForStmt>(expr->getFinalSuite()));
    auto finalExpr = expr->getFinalExpr();
    auto [ok, delay, preamble, staticItems] = transformStaticLoopCall(
        cast<ForStmt>(expr->getFinalSuite())->getVar(), &forStmt->suite, gen,
        [&](Stmt *wrap) { return N<StmtExpr>(clone(wrap), clone(finalExpr)); }, true);
    if (!ok)
      E(Error::CALL_BAD_ITER, gen, gen->getType()->prettyString());
    if (delay)
      return;

    std::vector<Expr *> tupleItems;
    for (auto &i : staticItems)
      tupleItems.push_back(cast<Expr>(i));
    if (preamble)
      block->addStmt(preamble);
    resultExpr = transform(N<StmtExpr>(block, N<TupleExpr>(tupleItems)));
  } else {
    expr->loops =
        transform(expr->getFinalSuite()); // assume: internal data will be changed
    if (!expr->getFinalExpr()) {
      // Case such as (0 for _ in static.range(2))
      // TODO: make this better.
      E(Error::CUSTOM, expr,
        "generator cannot be compiled. If using static tuple generator, use tuple(...) "
        "instead.");
    }
    unify(expr->getType(), instantiateType(getStdLibType("Generator"),
                                           {expr->getFinalExpr()->getType()}));
    if (realize(expr->getType()))
      expr->setDone();
  }
}

/// Transform a collection of type `type` to a statement expression:
/// Fixed-size lists write directly into their preallocated slots.
/// Union parameters in expectedType fix storage; other parameters use common-type
/// inference. Dictionary keys and values are inferred independently.
/// Any star-expression within the collection will be expanded:
///   `[a, *b]` -> `cont.[fn](a); for i in b: cont.[fn](i)`.
/// @example
///   `[a, *b, c]`  -> ```cont = List[T]._literal_new(3)
///                       cont._append(a)
///                       for i in b: cont._append(i)
///                       cont._append(c)```
///   `{a, *b, c}`  -> ```cont = Set()
///                       cont.add(a)
///                       for i in b: cont.add(i)
///                       cont.add(c)```
///   `{a: 1, **d}` -> ```cont = Dict()
///                       cont.__setitem__((a, 1))
///                       for i in b.items(): cont.__setitem__((i[0], i[i]))```
Expr *TypecheckVisitor::transformComprehension(const std::string &type,
                                               const std::string &fn,
                                               std::vector<Expr *> &items,
                                               types::Type *expectedType) {
  // Deduce the lowest common type of the collection--- in other words, the lowest
  // common ancestor of all types in the collection. For example, `type([1, 1.2]) ==
  // type([1.2, 1]) == float` because float is an "ancestor" of int.
  // TODO: use wrapExpr...
  auto lctyp = [&](ClassType *collectionCls, ClassType *ti) -> TypePtr {
    if (!collectionCls)
      return ti->shared_from_this();
    // NoneType introduces nullability without becoming the element type.
    if (collectionCls->is(StdlibTypes::NoneType) != ti->is(StdlibTypes::NoneType)) {
      auto member = collectionCls->is(StdlibTypes::NoneType) ? ti : collectionCls;
      return member->is(StdlibTypes::Optional)
                 ? member->shared_from_this()
                 : instantiateType(getStdLibType(StdlibTypes::Optional),
                                   std::vector<Type *>{member});
    }
    if (collectionCls->is("Int") && ti->is("float")) {
      // Rule: int derives from float
      return ti->shared_from_this();
    } else if (collectionCls->name != StdlibTypes::Optional &&
               ti->name == StdlibTypes::Optional) {
      // Rule: T derives from Optional[T]
      return instantiateType(getStdLibType(StdlibTypes::Optional),
                             std::vector<types::Type *>{collectionCls});
    } else if (collectionCls->name == StdlibTypes::Optional &&
               ti->name != StdlibTypes::Optional) {
      return instantiateType(getStdLibType(StdlibTypes::Optional),
                             std::vector<types::Type *>{ti});
    } else if (!collectionCls->is("pyobj") && ti->is("pyobj")) {
      // Rule: anything derives from pyobj
      return ti->shared_from_this();
    } else if (collectionCls->name != ti->name) {
      // Rule: subclass derives from its base class
      const auto &mros = getClass(collectionCls)->mro;
      const auto &tMros = getClass(ti)->mro;
      for (size_t i = 0; i < mros.size(); i++) {
        auto t = instantiateType(mros[i].get(), collectionCls);
        for (size_t j = 0; j < tMros.size(); j++) {
          auto tj = instantiateType(tMros[j].get(), ti);
          if (t->unify(tj.get(), nullptr) >= 0) {
            return t->shared_from_this();
          }
        }
      }
    }
    return nullptr;
  };

  bool isDict = type == StdlibTypes::Dict;
  auto root = getStdLibType(type);
  if (isDict) // Instantiate Dict's class template, not the alias.
    root = getStdLibType(root->name);
  std::vector<TypePtr> elementTypes;
  std::vector<bool> declaredUnions;
  for (int di = 0; di < (isDict ? 2 : 1); ++di) {
    // Dict is an alias: compare the resolved class, e.g. OrderedDict.
    auto member = expectedType && expectedType->is(root->name)
                      ? extractClassGeneric(expectedType, di)
                      : nullptr;
    declaredUnions.push_back(member && member->getUnion());
    elementTypes.push_back(declaredUnions.back() ? member->shared_from_this()
                                                 : instantiateUnbound());
  }
  bool done = true;
  bool hasStar = false;
  for (auto &i : items) {
    ClassType *typ = nullptr;
    if (!isDict && cast<StarExpr>(i)) {
      hasStar = true;
      auto star = cast<StarExpr>(i);
      star->expr = transform(N<CallExpr>(N<DotExpr>(star->getExpr(), "__iter__")));
      if (star->getExpr()->getType()->is("Generator"))
        typ = extractClassGeneric(star->getExpr()->getType())->getClass();
    } else if (isDict && cast<KeywordStarExpr>(i)) {
      auto star = cast<KeywordStarExpr>(i);
      star->expr = transform(N<CallExpr>(N<DotExpr>(star->getExpr(), "items")));
      // Empty tuples contribute no key/value constraints.
      if (star->getExpr()->getType()->is(StdlibTypes::Tuple) &&
          !star->getExpr()->getClassType()->size())
        continue;
      star->expr = transform(N<CallExpr>(N<DotExpr>(star->getExpr(), "__iter__")));
      if (star->getExpr()->getType()->is("Generator"))
        typ = extractClassGeneric(star->getExpr()->getType())->getClass();
    } else {
      i = transform(i);
      typ = i->getClassType();
    }
    if (!typ) {
      done = false;
      continue;
    }
    if (isDict)
      typ = unify(typ, instantiateType(generateTuple(2)))->getClass();
    for (size_t di = 0; di < elementTypes.size(); ++di) {
      // A declared union fixes storage; only inferred slots participate in lctyp.
      // Keep dict keys/values independent (union_collection_common_type).
      if (declaredUnions[di])
        continue;
      auto member = isDict ? extractClassGeneric(typ, di) : typ;
      if (!elementTypes[di]->getClass())
        unify(elementTypes[di].get(), member);
      else if (auto t = lctyp(elementTypes[di]->getClass(), member->getClass()))
        elementTypes[di] = t;
    }
  }
  if (!done)
    return nullptr;
  auto ta = instantiateType(root, ctx->cache->castVectorPtr(elementTypes));
  std::vector<Stmt *> stmts;
  Expr *var = N<IdExpr>(getTemporaryVar("cont"));

  Expr *ctor = N<IdExpr>(isDict ? root->name : type);
  ctor->setType(instantiateTypeVar(ta.get()));
  bool isList = type == StdlibTypes::List;
  std::vector<Expr *> constructorArgs;
  if (isList) {
    ctor = N<DotExpr>(ctor, "_literal_new");
    if (!items.empty())
      constructorArgs.push_back(N<IntExpr>(items.size()));
  }
  auto *container = N<CallExpr>(ctor, constructorArgs);
  container->setType(ta);
  stmts.push_back(N<AssignStmt>(clone(var), container));
  if (isList && !hasStar) {
    for (size_t i = 0; i < items.size(); ++i) {
      items[i]->setAttribute(Attr::ExprSequenceItem);
      stmts.push_back(N<ExprStmt>(
          N<CallExpr>(N<DotExpr>(clone(var), "_set"), N<IntExpr>(i), items[i])));
    }
    if (!items.empty())
      stmts.push_back(
          N<AssignStmt>(N<DotExpr>(clone(var), "_len"), N<IntExpr>(items.size())));
    return transform(N<StmtExpr>(stmts, var));
  }
  for (const auto &it : items) {
    if (!isDict && cast<StarExpr>(it)) {
      // Unpack star-expression by iterating over it
      // `*star` -> `for i in star: cont.[fn](i)`
      auto star = cast<StarExpr>(it);
      Expr *forVar = N<IdExpr>(getTemporaryVar("i"));
      star->getExpr()->setAttribute(Attr::ExprStarSequenceItem);
      stmts.push_back(N<ForStmt>(
          clone(forVar), star->getExpr(),
          N<ExprStmt>(N<CallExpr>(N<DotExpr>(clone(var), fn), clone(forVar)))));
    } else if (isDict && cast<KeywordStarExpr>(it)) {
      // Expand kwstar-expression by iterating over it: see the example above
      auto star = cast<KeywordStarExpr>(it);
      if (star->getExpr()->getType()->is(StdlibTypes::Tuple) &&
          !star->getExpr()->getClassType()->size()) {
        stmts.push_back(N<ExprStmt>(star->getExpr()));
        continue;
      }
      Expr *forVar = N<IdExpr>(getTemporaryVar("it"));
      star->getExpr()->setAttribute(Attr::ExprStarSequenceItem);
      stmts.push_back(N<ForStmt>(
          clone(forVar), star->getExpr(),
          N<ExprStmt>(N<CallExpr>(N<DotExpr>(clone(var), fn),
                                  N<IndexExpr>(clone(forVar), N<IntExpr>(0)),
                                  N<IndexExpr>(clone(forVar), N<IntExpr>(1))))));
    } else {
      it->setAttribute(Attr::ExprSequenceItem);
      if (isDict) {
        Expr *head = it, *lead = nullptr;
        if (hasSideEffect(head)) {
          auto var = getTemporaryVar("star");
          lead = N<AssignExpr>(N<IdExpr>(var), head);
          head = N<IdExpr>(var);
        } else {
          lead = clone(head);
        }
        lead->setAttribute(Attr::ExprSequenceItem);
        head->setAttribute(Attr::ExprSequenceItem);
        stmts.push_back(N<ExprStmt>(N<CallExpr>(N<DotExpr>(clone(var), fn),
                                                N<IndexExpr>(lead, N<IntExpr>(0)),
                                                N<IndexExpr>(head, N<IntExpr>(1)))));
      } else {
        it->setAttribute(Attr::ExprSequenceItem);
        stmts.push_back(N<ExprStmt>(N<CallExpr>(N<DotExpr>(clone(var), fn), it)));
      }
    }
  }
  return transform(N<StmtExpr>(stmts, var));
}

} // namespace codon::ast

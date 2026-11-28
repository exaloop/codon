// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <memory>
#include <string>
#include <vector>

#include "codon/parser/ast/types/class.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

namespace codon::ast::types {

ClassType *ClassType::getPartial() {
  return name == StdlibTypes::Partial ? getClass() : nullptr;
}

std::string ClassType::Generic::debugString(char mode) const {
  if (!staticKind && type->getStatic() && mode != 2)
    return type->getStatic()->getNonStaticType()->debugString(mode);
  return type->debugString(mode);
}

std::string ClassType::Generic::realizedName() const {
  if (!staticKind && type->getStatic())
    return type->getStatic()->getNonStaticType()->realizedName();
  return type->realizedName();
}

ClassType::Generic ClassType::Generic::generalize(int atLevel) const {
  TypePtr t = nullptr;
  if (!staticKind && type && type->getStatic())
    t = type->getStatic()->getNonStaticType()->generalize(atLevel);
  else if (type)
    t = type->generalize(atLevel);
  return {name, t, id, staticKind};
}

ClassType::Generic ClassType::Generic::instantiate(int atLevel, int *unboundCount,
                                                   InstantiationCache *cache) const {
  TypePtr t = nullptr;
  if (!staticKind && type && type->getStatic())
    t = type->getStatic()->getNonStaticType()->instantiate(atLevel, unboundCount,
                                                           cache);
  else if (type)
    t = type->instantiate(atLevel, unboundCount, cache);
  return {name, t, id, staticKind};
}

ClassType::ClassType(Cache *cache, std::string_view name, std::vector<Generic> generics,
                     std::vector<Generic> hiddenGenerics)
    : ClassType(cache, InternedString(name), std::move(generics),
                std::move(hiddenGenerics)) {}
ClassType::ClassType(Cache *cache, InternedString name, std::vector<Generic> generics,
                     std::vector<Generic> hiddenGenerics)
    : Type(cache), name(name), generics(std::move(generics)),
      hiddenGenerics(std::move(hiddenGenerics)) {}
ClassType::ClassType(const ClassType *base)
    : Type(*base), name(base->name), generics(base->generics),
      hiddenGenerics(base->hiddenGenerics), isTuple(base->isTuple) {}

bool ClassType::freeze() {
  if (immutable)
    return true;
  // Do not freeze mutable function signatures, unions, NTuple expansion, or
  // stored templates.
  if (typeid(*this) != typeid(ClassType) || name == StdlibTypes::UnrealizedType ||
      name == StdlibTypes::NTuple)
    return false;
  auto stable = [](const Generic &generic) {
    if (!generic.type)
      return false;
    if (generic.type->getStatic())
      return true;
    // Links that point to frozen types are fixed in realize() during typechecking
    if (generic.type->getLink())
      return false;
    auto *child = generic.type->getClass();
    return child && child->freeze();
  };
  for (const auto &generic : generics)
    if (!stable(generic))
      return false;
  for (const auto &generic : hiddenGenerics)
    if (!stable(generic))
      return false;
  immutable = true;
  return true;
}

int ClassType::unify(Type *typ, Unification *us) {
  if (auto canonical = canonicalOptional())
    return canonical->unify(typ, us);
  if (auto tc = typ->getClass()) {
    // A defaulted None payload also resolves the original optional slot.
    if (name == StdlibTypes::Optional && tc->name == StdlibTypes::NoneType &&
        generics.size() == 1 && generics[0].type->getUnbound())
      return generics[0].type->unify(tc, us);
    if (name == StdlibTypes::NoneType && tc->name == StdlibTypes::Optional)
      return tc->unify(this, us);
    if (name == StdlibTypes::UnrealizedType && tc->name == name) {
      if (generics[0].type == tc->generics[0].type)
        return 0;
      // instantiate + unify!
      types::InstantiationCache genericCache;
      auto l = generics[0].type->instantiate(0, &(cache->unboundCount), &genericCache);
      genericCache.clear();
      auto r =
          tc->generics[0].type->instantiate(0, &(cache->unboundCount), &genericCache);
      return l->unify(r.get(), us);
    }

    int s1 = 3, s = 0;
    if (name == StdlibTypes::NTuple && tc->name == name) {
      auto n1 = generics[0].getType()->getIntStatic();
      auto n2 = tc->generics[0].getType()->getIntStatic();
      if (n1 && n2) {
        auto t1 = generics[1].getType()->getClass();
        auto t2 = tc->generics[1].getType()->getClass();
        seqassert(t1 && t2, "bad ntuples");
        if (n1->value * t1->generics.size() != n2->value * t2->generics.size())
          return -1;
        for (size_t i = 0; i < t1->generics.size() * n1->value; i++) {
          if ((s = t1->generics[i % t1->generics.size()].getType()->unify(
                   t2->generics[i % t2->generics.size()].getType(), us)) == -1)
            return -1;
          s1 += s;
        }
        return s1;
      }
    } else if (tc->name == StdlibTypes::NTuple) {
      return tc->unify(this, us);
    } else if (name == StdlibTypes::NTuple && tc->name == StdlibTypes::Tuple) {
      auto n1 = generics[0].getType()->getIntStatic();
      if (!n1) {
        auto n = tc->generics.size();
        auto tn = std::make_shared<IntStaticType>(cache, n);
        // If we are unifying NT[N, T] and T[X, X, ...], we assume that N is number of
        // X's
        if (generics[0].type->unify(tn.get(), us) == -1)
          return -1;

        auto tv = TypecheckVisitor(cache->typeCtx);
        TypePtr tt;
        if (n) {
          tt = tv.instantiateType(tv.generateTuple(1), {tc->generics[0].getType()});
          for (size_t i = 1; i < tc->generics.size(); i++) {
            if ((s = tt->getClass()->generics[0].getType()->unify(
                     tc->generics[i].getType(), us)) == -1)
              return -1;
            s1 += s;
          }
        } else {
          tt = tv.instantiateType(tv.generateTuple(1));
          // tt = tv.instantiateType(tv.generateTuple(0));
        }
        if (generics[1].type->unify(tt.get(), us) == -1)
          return -1;
      } else {
        auto t1 = generics[1].getType()->getClass();
        seqassert(t1, "bad ntuples");
        if (n1->value * t1->generics.size() != tc->generics.size())
          return -1;
        for (size_t i = 0; i < t1->generics.size() * n1->value; i++) {
          if ((s = t1->generics[i % t1->generics.size()].getType()->unify(
                   tc->generics[i].getType(), us)) == -1)
            return -1;
          s1 += s;
        }
      }
      return s1;
    }

    // Check names.
    if (name != tc->name) {
      return -1;
    }
    // Check generics.
    if (generics.size() != tc->generics.size())
      return -1;
    for (int i = 0; i < generics.size(); i++) {
      if ((s = generics[i].type->unify(tc->generics[i].type.get(), us)) == -1) {
        return -1;
      }
      s1 += s;
    }
    for (int i = 0; i < hiddenGenerics.size(); i++) {
      if ((s = hiddenGenerics[i].type->unify(tc->hiddenGenerics[i].type.get(), us)) ==
          -1) {
        return -1;
      }
      s1 += s;
    }
    return s1;
  } else if (auto tl = typ->getLink()) {
    return tl->unify(this, us);
  } else {
    return -1;
  }
}

TypePtr ClassType::generalize(int atLevel) const {
  if (immutable)
    return const_cast<ClassType *>(this)->shared_from_this();
  // A plain monomorphic leaf has no inference variables or generic slots to
  // substitute. Derived function/union types must retain their own behavior.
  if (generics.empty() && hiddenGenerics.empty() && typeid(*this) == typeid(ClassType))
    return const_cast<ClassType *>(this)->shared_from_this();
  // UnrealizedType needs this to avoid recursive references.
  if (name == StdlibTypes::UnrealizedType && !generics.empty() && generics[0].type &&
      generics[0].type->getClass())
    return const_cast<ClassType *>(this)->shared_from_this();
  std::vector<Generic> g, hg;
  g.reserve(generics.size());
  hg.reserve(hiddenGenerics.size());
  for (auto &t : generics)
    g.push_back(t.generalize(atLevel));
  for (auto &t : hiddenGenerics)
    hg.push_back(t.generalize(atLevel));
  auto c = std::make_shared<ClassType>(cache, name, std::move(g), std::move(hg));
  c->isTuple = isTuple;
  c->setSrcInfo(getSrcInfo());
  return c;
}

TypePtr ClassType::instantiate(int atLevel, int *unboundCount,
                               InstantiationCache *cache) const {
  if (immutable)
    return const_cast<ClassType *>(this)->shared_from_this();
  if (generics.empty() && hiddenGenerics.empty() && typeid(*this) == typeid(ClassType))
    return const_cast<ClassType *>(this)->shared_from_this();
  // Share stored templates as in generalize(), rather than copying their graphs.
  if (name == StdlibTypes::UnrealizedType && !generics.empty() && generics[0].type &&
      generics[0].type->getClass())
    return const_cast<ClassType *>(this)->shared_from_this();
  std::vector<Generic> g, hg;
  g.reserve(generics.size());
  hg.reserve(hiddenGenerics.size());
  for (auto &t : generics)
    g.push_back(t.instantiate(atLevel, unboundCount, cache));
  for (auto &t : hiddenGenerics)
    hg.push_back(t.instantiate(atLevel, unboundCount, cache));
  auto c = std::make_shared<ClassType>(this->cache, name, std::move(g), std::move(hg));
  c->isTuple = isTuple;
  c->setSrcInfo(getSrcInfo());
  return c;
}

bool ClassType::hasUnbounds(bool includeGenerics) const {
  if (name == StdlibTypes::UnrealizedType)
    return false;
  auto pred = [includeGenerics](const auto &t) {
    return t.type && t.type->hasUnbounds(includeGenerics);
  };
  return std::ranges::any_of(generics.begin(), generics.end(), pred) ||
         std::ranges::any_of(hiddenGenerics.begin(), hiddenGenerics.end(), pred);
}

std::vector<Type *> ClassType::getUnbounds(bool includeGenerics) const {
  std::vector<Type *> u;
  if (name == StdlibTypes::UnrealizedType)
    return u;
  for (auto &t : generics)
    if (t.type) {
      auto tu = t.type->getUnbounds(includeGenerics);
      u.insert(u.begin(), tu.begin(), tu.end());
    }
  for (auto &t : hiddenGenerics)
    if (t.type) {
      auto tu = t.type->getUnbounds(includeGenerics);
      u.insert(u.begin(), tu.begin(), tu.end());
    }
  return u;
}

bool ClassType::canRealize() const {
  if (cache->incompleteClasses.contains(name.str()))
    return false;
  if (name == StdlibTypes::Type) {
    if (!hasUnbounds(false))
      return true; // always true!
  }
  if (name == StdlibTypes::UnrealizedType)
    return generics[0].type->getClass() != nullptr;
  auto pred = [](auto &t) { return !t.type || t.type->canRealize(); };
  return std::ranges::all_of(generics.begin(), generics.end(), pred) &&
         std::ranges::all_of(hiddenGenerics.begin(), hiddenGenerics.end(), pred);
}

bool ClassType::isInstantiated() const {
  if (name == StdlibTypes::UnrealizedType)
    return generics[0].type->getClass() != nullptr;
  auto pred = [](auto &t) { return !t.type || t.type->isInstantiated(); };
  return std::ranges::all_of(generics.begin(), generics.end(), pred) &&
         std::ranges::all_of(hiddenGenerics.begin(), hiddenGenerics.end(), pred);
}

std::string ClassType::debugString(char mode) const {
  if (auto canonical = canonicalOptional())
    return canonical->debugString(mode);
  if (name == StdlibTypes::Partial && generics[3].type->getClass() && mode != 2) {
    // Name: function[full_args](instantiated_args...)
    std::vector<std::string> as;
    auto known = getPartialMask();
    auto func = getPartialFunc();

    std::vector<std::string> args;
    if (auto ta = generics[1].type->getClass())
      for (const auto &i : ta->generics)
        args.push_back(i.debugString(mode));
    size_t ai = 0, gi = 0;
    for (size_t i = 0; i < known.size(); i++) {
      if ((*func->ast)[i].isValue()) {
        as.emplace_back(
            ai < args.size()
                ? (known[i] == ClassType::PartialFlag::Included ? args[ai] : "...")
                : "...");
        if (known[i] == ClassType::PartialFlag::Included)
          ai++;
      } else {
        auto s = func->funcGenerics[gi].debugString(mode);
        as.emplace_back((known[i] == ClassType::PartialFlag::Included
                             ? s
                             : ("..." + (mode == 0 ? "" : s))));
        gi++;
      }
    }
    auto *lastArg = args.empty() ? nullptr
                                 : generics[1].type->getClass()->generics.back().type->getClass();
    if (!args.empty() && !(lastArg && lastArg->is(StdlibTypes::Tuple) &&
                           lastArg->generics.empty())) {
      // unused *args (by default always 0 in mask)
      as.push_back(args.back());
    }
    if (auto keywords = generics[2].type->getClass()) {
      auto shape = keywords->generics[0].type->getIntStatic();
      auto values = keywords->generics[1].type->getClass();
      if (shape && values) {
        auto id = shape->value;
        seqassert(id >= 0 && id < cache->generatedTupleNames.size(), "bad id: {}", id);
        const auto &names = cache->generatedTupleNames[id];
        for (size_t index = 0; index < names.size(); ++index)
          as.push_back(names[index] + "=" + values->generics[index].debugString(mode));
      }
    }

    auto fnname = func->ast->getName();
    if (mode == 0) {
      fnname = cache->rev(func->ast->getName());
    } else {
      fnname = func->ast->getName();
    }
    return fnname + "(" + join(as, ",") + ")";
  }
  std::vector<std::string> gs;
  for (auto &a : generics)
    if (!a.name.empty())
      gs.push_back(a.debugString(mode));
  if ((mode == 2) && !hiddenGenerics.empty()) {
    for (auto &a : hiddenGenerics)
      if (!a.name.empty())
        gs.push_back("-" + a.debugString(mode));
  }
  // Special formatting for Functions and Tuples
  auto n = mode == 0 ? cache->rev(name) : name;
  auto s = n + (gs.empty() ? "" : ("[" + join(gs, ",") + "]"));
  if (s == "Int[64]")
    return "int";
  return s;
}

std::string ClassType::realizedName() const {
  if (auto canonical = canonicalOptional())
    return canonical->realizedName();
  if (!_rn.empty())
    return _rn;

  std::string s;
  if (name == StdlibTypes::Partial) {
    s = debugString(1);
  } else {
    std::vector<std::string> gs;
    if (name == StdlibTypes::Union && generics[0].type->getClass()) {
      std::set<std::string> gss;
      for (auto &a : generics[0].type->getClass()->generics)
        gss.insert(a.realizedName());
      gs = {join(gss, "|")};
    } else {
      for (auto &a : generics)
        if (!a.name.empty())
          gs.push_back(a.realizedName());
    }
    s = join(gs, ",");
    s = name + (s.empty() ? "" : ("[" + s + "]"));
  }
  if (canRealize())
    const_cast<ClassType *>(this)->_rn = s;

  return s;
}

ClassType *ClassType::canonicalOptional() const {
  // Preserve provisional payloads until inference resolves or defaults them.
  if (name == StdlibTypes::Optional && generics.size() == 1 && generics[0].type) {
    auto member = generics[0].type->getClass();
    if (member && member->canRealize() &&
        (member->name == StdlibTypes::Optional ||
         member->name == StdlibTypes::NoneType))
      return member;
  }
  return nullptr;
}

ClassType *ClassType::getClass() {
  auto canonical = canonicalOptional();
  return canonical ? canonical : this;
}

FuncType *ClassType::getPartialFunc() const {
  seqassert(name == StdlibTypes::Partial, "not a partial");
  auto n = generics[3].type->getClass()->generics[0].type;
  seqassert(n->getFunc(), "not a partial func");
  return n->getFunc();
}

std::string ClassType::getPartialMask() const {
  seqassert(name == StdlibTypes::Partial, "not a partial");
  auto n = generics[0].type->getStrStatic()->value;
  return isPartialVirtual() ? n.substr(1) : n;
}

bool ClassType::isPartialVirtual() const {
  seqassert(name == StdlibTypes::Partial, "not a partial");
  return generics[0].type->getStrStatic()->value.starts_with("v");
}

bool ClassType::isPartialEmpty() const {
  auto a = generics[1].type->getClass();
  auto ka = generics[2].type->getClass();
  return a->generics.size() == 1 && a->generics[0].type->getClass()->generics.empty() &&
         ka->generics[1].type->getClass()->generics.empty();
}

} // namespace codon::ast::types

// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "ctx.h"

#include <algorithm>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/format/format.h"
#include "codon/parser/visitors/scoping/scoping.h"

using namespace codon::error;

namespace codon::ast {

TypecheckItem::TypecheckItem(std::string canonicalName, InternedString baseName,
                             InternedString moduleName, types::TypePtr type,
                             int blockLevel)
    : canonicalName(std::move(canonicalName)), baseName(std::move(baseName)),
      moduleName(std::move(moduleName)), type(std::move(type)), blockLevel(blockLevel) {
}

TypecheckItem::TypecheckItem(std::string canonicalName, std::string_view baseName,
                             InternedString moduleName, types::TypePtr type,
                             int blockLevel)
    : TypecheckItem(std::move(canonicalName), InternedString(baseName), moduleName,
                    std::move(type), blockLevel) {}

TypeContext::TypeContext(Cache *cache, std::string filename) : cache(cache) {
  state.filename = std::move(filename);
  state.stack.emplace_front();
  state.bases.emplace_back();
  auto e = cache->N<NoneExpr>();
  e->setSrcInfo(cache->generateSrcInfo());
  pushNode(e); // Always have srcInfo() around
}

void TypeContext::recordBinding(const std::string &name) {
  if (!activeCheckpoint)
    return;
  for (auto *checkpoint = activeCheckpoint; checkpoint;
       checkpoint = checkpoint->previous) {
    checkpoint->prepare();
    if (checkpoint->bindings.count(name))
      continue;
    auto current = map.find(name);
    if (current == map.end())
      checkpoint->bindings.emplace(name, std::nullopt);
    else
      checkpoint->bindings.emplace(name, current->second);
  }
}

void TypeContext::prepareCheckpoint() {
  if (!activeCheckpoint)
    return;
  for (auto *checkpoint = activeCheckpoint; checkpoint;
       checkpoint = checkpoint->previous)
    checkpoint->prepare();
}

void TypeContext::add(const std::string &name, const Item &var) {
  seqassertn(!name.empty(), "adding an empty identifier");
  recordBinding(name);
  auto &bindings = map[name];
  bindings.insert(bindings.begin(), var);
  state.stack.front().push_back(name);
}

void TypeContext::remove(const std::string &name) {
  removeFromMap(name);
  for (auto &s : state.stack) {
    auto i = std::ranges::find(s, name);
    if (i != s.end()) {
      s.erase(i);
      return;
    }
  }
}

void TypeContext::addBlock() {
  if (activeCheckpoint)
    prepareCheckpoint();
  state.stack.emplace_front();
}

void TypeContext::popBlock() {
  for (auto &name : state.stack.front())
    removeFromMap(name);
  state.stack.pop_front();
}

void TypeContext::removeFromMap(const std::string &name) {
  auto i = map.find(name);
  if (i == map.end())
    return;
  recordBinding(name);
  seqassertn(i->second.size(), "identifier {} not found in the map", name);
  i->second.erase(i->second.begin());
  if (!i->second.size())
    map.erase(i);
}

TypeContext::Item TypeContext::addVar(const std::string &name,
                                      const std::string &canonicalName,
                                      const types::TypePtr &type, int64_t time,
                                      const SrcInfo &srcInfo) {
  seqassert(!canonicalName.empty(), "empty canonical name for '{}'", name);
  // seqassert(type->getLink(), "bad var");
  auto t = std::make_shared<TypecheckItem>(canonicalName, getBaseName(), getModule(),
                                           type, state.blockLevel);
  t->setSrcInfo(srcInfo);
  t->time = time;
  add(name, t);
  addAlwaysVisible(t);
  return t;
}

TypeContext::Item TypeContext::addType(const std::string &name,
                                       const std::string &canonicalName,
                                       const types::TypePtr &type,
                                       const SrcInfo &srcInfo) {
  seqassert(!canonicalName.empty(), "empty canonical name for '{}'", name);
  // seqassert(type->getClass(), "bad type");
  auto t = std::make_shared<TypecheckItem>(canonicalName, getBaseName(), getModule(),
                                           type, state.blockLevel);
  t->setSrcInfo(srcInfo);
  add(name, t);
  addAlwaysVisible(t);
  return t;
}

TypeContext::Item TypeContext::addFunc(const std::string &name,
                                       const std::string &canonicalName,
                                       const types::TypePtr &type,
                                       const SrcInfo &srcInfo) {
  seqassert(!canonicalName.empty(), "empty canonical name for '{}'", name);
  seqassert(type->getFunc(), "bad func");
  auto t = std::make_shared<TypecheckItem>(canonicalName, getBaseName(), getModule(),
                                           type, state.blockLevel);
  t->setSrcInfo(srcInfo);
  add(name, t);
  addAlwaysVisible(t);
  return t;
}

TypeContext::Item TypeContext::addAlwaysVisible(const TypeContext::Item &item,
                                                bool pop) {
  add(item->canonicalName, item);
  if (pop)
    state.stack.front().pop_back(); // do not remove it later!
  if (!cache->typeCtx->findLocal(item->canonicalName)) {
    cache->typeCtx->add(item->canonicalName, item);
    if (pop)
      cache->typeCtx->state.stack.front().pop_back(); // do not remove it later!

    // Realizations etc.
    if (!in(cache->reverseIdentifierLookup, item->canonicalName))
      cache->reverseIdentifierLookup[item->canonicalName] = item->canonicalName;
  }
  return item;
}

TypeContext::Item TypeContext::find(const std::string &name, int64_t time,
                                    const char *inBase) const {
  Item forward = nullptr, typeOnly = nullptr;
  auto it = map.find(name);
  bool isMangled = in(name, ".");
  if (it != map.end()) {
    if (isMangled)
      return it->second.front();
    std::string_view base =
        inBase ? std::string_view(inBase) : std::string_view(state.bases.back().name);
    for (auto &i : it->second) {
      const bool sameBase =
          inBase ? i->baseName == base : i->baseName == state.bases.back().name;
      if (!sameBase && !base.starts_with(i->baseName.str())) {
        continue; // avoid middle realizations
      }
      if (sameBase && time && i->moduleName == getModule() && i->getTime() > time)
        continue;
      // Look past annotation-only imports, but don't expose the placeholder
      // introduced by scoping for a conditional declaration as a runtime value.
      if (i->typeOnlyImport && !state.inAnnotation && !state.typeOnlyImports) {
        if (!typeOnly)
          typeOnly = i;
        continue;
      }
      if (typeOnly && i->conditionalPlaceholder)
        continue;
      // Forward names are for annotations and should not shadow existing items
      if (!state.deferTypeRealization && !inBase && name != i->getName() &&
          i->isType() && cache->incompleteClasses.contains(i->getName())) {
        if (!forward)
          forward = i;
        continue;
      }
      return i;
    }
  }

  // Item is not found in the current module. Time to look in the standard library!
  // Note: the standard library items cannot be dominated.
  TypeContext::Item t = nullptr;
  auto stdlib = cache->imports[STDLIB_IMPORT].ctx;
  if (stdlib.get() != this)
    t = stdlib->findLocal(name);

  // Maybe we are looking for a canonical identifier?
  if (!t && cache->typeCtx.get() != this)
    t = cache->typeCtx->findLocal(name);

  return t ? t : (forward ? forward : typeOnly);
}

TypeContext::Item TypeContext::forceFind(const std::string &name) const {
  auto f = find(name);
  seqassert(f, "cannot find '{}'", name);
  return f;
}

/// Getters and setters

InternedString TypeContext::getBaseName() const { return state.bases.back().name; }

void TypeContext::setModule(ImportFile module) {
  std::string base = module.status == ImportFile::STDLIB ? "std." : "";
  base += module.module;
  if (auto sz = startswith(base, "__main__"))
    base = base.substr(sz);
  InternedString identifier(base);
  state.moduleInfo = std::move(module);
  state.moduleIdentifier = identifier;
}

std::string TypeContext::getModulePath() const { return state.moduleInfo.path; }

void TypeContext::dump() { dump(0); }

std::string TypeContext::generateCanonicalName(const std::string &name,
                                               bool includeBase, bool noSuffix) const {
  if (name.find('.') != std::string::npos)
    return name;
  std::string newName = name;
  includeBase &= !(!name.empty() && name[0] == '%');
  if (!includeBase && state.moduleInfo.module == "internal.core" && isGlobal() &&
      !name.empty() && name[0] != '%')
    newName = "." + newName;
  if (includeBase) {
    std::string base = getBaseName();
    if (base.empty())
      base = getModule();
    if (base == "std.internal.core") {
      noSuffix = true;
      base = "."; // core names are prefixed with .
    }
    newName = (base.empty() ? "" : base == "." ? base : base + ".") + newName;
  }
  auto num = cache->identifierCount[newName]++;
  if (!noSuffix)
    newName = fmt::format("{}.{}", newName, num);
  if (name != newName)
    cache->identifierCount[newName]++;
  cache->reverseIdentifierLookup[newName] = name;
  return newName;
}

bool TypeContext::isGlobal() const { return state.bases.size() == 1; }

bool TypeContext::isConditional() const { return state.blockLevel > 0; }

TypeContext::Base *TypeContext::getBase() {
  return state.bases.empty() ? nullptr : &(state.bases.back());
}

bool TypeContext::inFunction() const {
  return !isGlobal() && !state.bases.back().isType();
}

bool TypeContext::inClass() const { return !isGlobal() && state.bases.back().isType(); }

bool TypeContext::isOuter(const Item &val) const {
  return getBaseName() != val->getBaseName() || getModule() != val->getModule();
}

size_t TypeContext::getRealizationDepth() const { return state.bases.size(); }

std::string TypeContext::getRealizationStackName() const {
  if (state.bases.empty())
    return "";
  std::vector<std::string> s;
  for (auto &b : state.bases)
    if (b.type)
      s.push_back(b.type->realizedName());
  return join(s, ":");
}

void TypeContext::dump(int pad) {
  auto ordered =
      std::map<std::string, decltype(map)::mapped_type>(map.begin(), map.end());
  LOG("current module: {} ({})", state.moduleInfo.module, state.moduleInfo.path);
  LOG("current base:   {} / {}", getRealizationStackName(), getBase()->name);
  for (auto &i : ordered) {
    std::string s;
    auto t = i.second.front();
    LOG("{}{:.<25}", std::string(static_cast<size_t>(pad) * 2, ' '), i.first);
    LOG("   ... kind:      {}", t->isType() * 100 + t->isFunc() * 10 + t->isVar());
    LOG("   ... canonical: {}", t->canonicalName);
    LOG("   ... base:      {}", t->baseName);
    LOG("   ... module:    {}", t->moduleName);
    LOG("   ... type:      {}", t->type ? t->type->debugString(2) : "<null>");
    LOG("   ... gnrc/sttc: {} / {}", t->generic, static_cast<int>(t->getStaticKind()));
  }
}

} // namespace codon::ast

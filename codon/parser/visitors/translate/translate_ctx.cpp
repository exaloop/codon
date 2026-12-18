// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "translate_ctx.h"

#include <memory>
#include <vector>

#include "codon/parser/common.h"
#include "codon/parser/visitors/translate/translate.h"
#include "codon/parser/visitors/typecheck/ctx.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

namespace codon::ast {

TranslateContext::TranslateContext(Cache *cache) : cache(cache) {
  stack.emplace_front();
}

void TranslateContext::add(const std::string &name, const Item &var) {
  seqassertn(!name.empty(), "adding an empty identifier");
  auto &bindings = map[name];
  bindings.insert(bindings.begin(), var);
  stack.front().push_back(name);
}

void TranslateContext::popBlock() {
  for (const auto &name : stack.front()) {
    auto i = map.find(name);
    if (i == map.end())
      continue;
    seqassertn(!i->second.empty(), "identifier {} not found in the map", name);
    i->second.erase(i->second.begin());
    if (i->second.empty())
      map.erase(i);
  }
  stack.pop_front();
}

std::shared_ptr<TranslateItem> TranslateContext::find(const std::string &name) const {
  if (auto it = map.find(name); it != map.end())
    return it->second.front();
  std::shared_ptr<TranslateItem> ret = nullptr;
  auto tt = cache->typeCtx->find(name);
  if (tt && tt->isType() && tt->type->canRealize()) {
    auto t = tt->getType();
    if (name != t->realizedName()) // type prefix
      t = TypecheckVisitor(cache->typeCtx).extractType(t);
    auto n = t->getClass()->name;
    if (!in(cache->classes, n) || !in(cache->classes[n].realizations, name))
      return nullptr;
    ret = std::make_shared<TranslateItem>(TranslateItem::Type);
    ret->handle.type = cache->classes[n].realizations[name]->ir;
  } else if (tt && tt->type->getFunc() && tt->type->canRealize()) {
    ret = std::make_shared<TranslateItem>(TranslateItem::Func);
    seqassertn(
        in(cache->functions, tt->type->getFunc()->ast->getName()) &&
            in(cache->functions[tt->type->getFunc()->ast->getName()].realizations,
               name),
        "cannot find function realization {}", name);
    ret->handle.func =
        cache->functions[tt->type->getFunc()->ast->getName()].realizations[name]->ir;
  }
  return ret;
}

std::shared_ptr<TranslateItem>
TranslateContext::add(TranslateItem::Kind kind, const std::string &name, void *type) {
  auto it = std::make_shared<TranslateItem>(kind);
  if (kind == TranslateItem::Var)
    it->handle.var = static_cast<ir::Var *>(type);
  else if (kind == TranslateItem::Func)
    it->handle.func = static_cast<ir::Func *>(type);
  else
    it->handle.type = static_cast<ir::Type *>(type);
  add(name, it);
  return it;
}

void TranslateContext::addSeries(codon::ir::SeriesFlow *s) { series.push_back(s); }
void TranslateContext::popSeries() { series.pop_back(); }

codon::ir::Module *TranslateContext::getModule() const {
  return dynamic_cast<codon::ir::Module *>(bases[0]->getModule());
}
codon::ir::BodiedFunc *TranslateContext::getBase() const { return bases.back(); }
codon::ir::SeriesFlow *TranslateContext::getSeries() const { return series.back(); }

} // namespace codon::ast

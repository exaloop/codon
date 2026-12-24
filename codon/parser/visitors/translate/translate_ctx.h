// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "codon/cir/cir.h"
#include "codon/parser/cache.h"

namespace codon::ast {

/**
 * IR context object description.
 * This represents an identifier that can be either a function, a class (type), or a
 * variable.
 */
struct TranslateItem {
  enum Kind { Func, Type, Var } kind;
  /// IR handle.
  union {
    codon::ir::Var *var;
    codon::ir::Func *func;
    codon::ir::Type *type;
  } handle;

  explicit TranslateItem(Kind k) : kind(k), handle{nullptr} {}
  codon::ir::Func *getFunc() const { return kind == Func ? handle.func : nullptr; }
  codon::ir::Type *getType() const { return kind == Type ? handle.type : nullptr; }
  codon::ir::Var *getVar() const { return kind == Var ? handle.var : nullptr; }
};

/**
 * A variable table (context) for the IR translation stage.
 */
struct TranslateContext {
  using Item = std::shared_ptr<TranslateItem>;
  using BindingStack = llvm::SmallVector<Item, 2>;
  using Map = std::unordered_map<std::string, BindingStack>;

  Map map;
  std::deque<std::vector<std::string>> stack;
  /// A pointer to the shared cache.
  Cache *cache;
  /// Stack of function bases.
  std::vector<codon::ir::BodiedFunc *> bases;
  /// Stack of IR series (blocks).
  std::vector<codon::ir::SeriesFlow *> series;
  /// Stack of sequence items for attribute initialization.
  std::vector<std::vector<std::pair<int, ir::Value *>>> seqItems;
  /// Function holding top-level code: main, or the current JIT cell.
  codon::ir::BodiedFunc *mainFunc = nullptr;
  /// First user statement after the runtime preamble. Late parsed code runs here.
  codon::ir::Value *mainUserStart = nullptr;

public:
  TranslateContext(Cache *cache);

  void add(const std::string &name, const Item &var);
  /// Convenience method for adding an object to the context.
  Item add(TranslateItem::Kind kind, const std::string &name, void *type);
  Item find(const std::string &name) const;
  void addBlock() { stack.emplace_front(); }
  void popBlock();

  /// Convenience method for adding a series.
  void addSeries(codon::ir::SeriesFlow *s);
  void popSeries();

public:
  codon::ir::Module *getModule() const;
  codon::ir::BodiedFunc *getBase() const;
  codon::ir::SeriesFlow *getSeries() const;
};

} // namespace codon::ast

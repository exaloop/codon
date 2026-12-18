// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/visitors/typecheck/ctx.h"
#include "codon/parser/visitors/visitor.h"

namespace codon::ast {

struct BindingsAttribute : public ir::Attribute {
  static const int AttributeID = 190;

  enum CaptureType { Read, Global, Nonlocal };
  std::unordered_map<std::string, CaptureType> captures;

  struct Binding {
    std::string name;
    size_t count;
    bool isNonlocal = false;
  };
  std::unordered_map<std::string, Binding> bindings;

  std::unordered_map<std::string, std::string> localRenames;

  std::unique_ptr<Attribute> clone() const override {
    auto p = std::make_unique<BindingsAttribute>();
    p->captures = captures;
    p->bindings = bindings;
    p->localRenames = localRenames;
    return p;
  }

private:
  std::ostream &doFormat(std::ostream &os) const override { return os << "Bindings"; }
};

struct LoopMutationsAttribute : public ir::Attribute {
  static const int AttributeID = 191;

  std::unordered_set<std::string> vars;
  std::unordered_set<std::string> fields;
  bool hasCalls = false;

  bool empty() const { return vars.empty() && fields.empty() && !hasCalls; }

  void merge(const LoopMutationsAttribute &other) {
    vars.insert(other.vars.begin(), other.vars.end());
    fields.insert(other.fields.begin(), other.fields.end());
    hasCalls |= other.hasCalls;
  }

  std::unique_ptr<Attribute> clone() const override {
    auto p = std::make_unique<LoopMutationsAttribute>();
    p->vars = vars;
    p->fields = fields;
    p->hasCalls = hasCalls;
    return p;
  }

private:
  std::ostream &doFormat(std::ostream &os) const override {
    return os << "LoopMutations";
  }
};

auto format_as(BindingsAttribute::CaptureType c);

class ScopingVisitor : public CallbackASTVisitor<bool, bool> {
  struct Context {
    /// A pointer to the shared cache.
    Cache *cache;

    /// Holds the information about current scope.
    /// A scope is defined as a stack of conditional blocks
    /// (i.e., blocks that might not get executed during the runtime).
    /// Used mainly to support Python's variable scoping rules.
    struct ScopeBlock {
      int id;
      // Associated SuiteStmt
      Stmt *suite;
      /// List of variables "seen" before their assignment within a loop.
      /// Used to dominate variables that are updated within a loop.
      std::unique_ptr<std::unordered_set<std::string>> seenVars = nullptr;
      ScopeBlock(int id, Stmt *s = nullptr) : id(id), suite(s), seenVars(nullptr) {}
    };
    /// Current hierarchy of conditional blocks.
    std::vector<ScopeBlock> scope;
    std::vector<int> getScope() const {
      std::vector<int> result;
      result.reserve(scope.size());
      for (const auto &b : scope)
        result.emplace_back(b.id);
      return result;
    }

    struct Item : public codon::SrcObject {
      std::vector<int> scope;
      ASTNode *binding = nullptr;
      bool ignore = false;

      /// List of scopes where the identifier is accessible
      /// without __used__ check
      std::vector<std::vector<int>> accessChecked;
      Item(const codon::SrcInfo &src, std::vector<int> scope,
           ASTNode *binding = nullptr, std::vector<std::vector<int>> accessChecked = {})
          : scope(std::move(scope)), binding(std::move(binding)), ignore(false),
            accessChecked(std::move(accessChecked)) {
        setSrcInfo(src);
      }
    };
    std::unordered_map<std::string, std::list<Item>> map;

    std::unordered_map<std::string, BindingsAttribute::CaptureType> captures;
    std::unordered_map<std::string, BindingsAttribute::CaptureType>
        childCaptures; // for functions!
    std::map<std::string, SrcInfo> firstSeen;
    std::pair<std::string, std::unordered_set<std::string>> classDeduce;

    // bool adding = false;
    ASTNode *root = nullptr;
    FunctionStmt *functionScope = nullptr;
    bool inClass = false;
    // bool isConditional = false;

    std::vector<std::unordered_map<std::string, std::string>> renames = {{}};
    bool tempScope = false;

    // Time to track positions of assignments and references to them.
    int64_t time = 0;

    std::vector<LoopMutationsAttribute> loopMutations;
  };
  std::shared_ptr<Context> ctx = nullptr;

  struct LoopMutationScope {
    Context *ctx;
    Stmt *loop;
    LoopMutationScope(Context *ctx, Stmt *loop) : ctx(ctx), loop(loop) {
      ctx->loopMutations.emplace_back();
    }
    ~LoopMutationScope() {
      auto muts = std::move(ctx->loopMutations.back());
      ctx->loopMutations.pop_back();
      if (!muts.empty()) {
        if (!ctx->loopMutations.empty())
          ctx->loopMutations.back().merge(muts);
        if (loop)
          loop->setAttribute(Attr::LoopMutations,
                             std::make_unique<LoopMutationsAttribute>(std::move(muts)));
      }
    }
  };

  struct ConditionalBlock {
    Context *ctx;
    ConditionalBlock(Context *ctx, Stmt *s, int id = -1) : ctx(ctx) {
      if (s)
        seqassertn(cast<SuiteStmt>(s), "not a suite");
      ctx->scope.emplace_back(id == -1 ? ctx->cache->blockCount++ : id, s);
    }
    ~ConditionalBlock() {
      seqassertn(!ctx->scope.empty() &&
                     (ctx->scope.back().id == 0 || ctx->scope.size() > 1),
                 "empty scope");
      ctx->scope.pop_back();
    }
  };

public:
  ParserErrors errors;
  bool hasErrors() const { return !errors.empty(); }
  bool canContinue() const { return errors.size() <= MAX_ERRORS; }

  template <class... TA>
  void addError(error::Error e, const SrcInfo &o, const TA &...args) {
    auto msg = ErrorMessage(error::Emsg(e, args...), o.file, o.line, o.col, o.len,
                            static_cast<int>(e));
    errors.addError({msg});
  }
  template <class... TA> void addError(error::Error e, ASTNode *o, const TA &...args) {
    this->addError(e, o->getSrcInfo(), args...);
  }
  void addError(llvm::Error &&e) {
    llvm::handleAllErrors(std::move(e), [this](const error::ParserErrorInfo &e) {
      this->errors.append(e.getErrors());
    });
  }

  static llvm::Error apply(Cache *, Stmt *s,
                           std::unordered_map<std::string, size_t> * = nullptr,
                           bool dominateAll = false);
  bool transform(Expr *expr) override;
  bool transform(Stmt *stmt) override;

  // Can error!
  bool visitName(const std::string &name, bool = false, ASTNode * = nullptr,
                 const SrcInfo & = SrcInfo());
  // bool transformAdding(Expr *e, ASTNode *);
  bool transformScope(Expr *);
  bool transformScope(Stmt *);
  bool transformPattern(Expr *);

  void visit(StringExpr *) override;
  void visit(IdExpr *) override;
  void visit(DotExpr *) override;
  void visit(IndexExpr *) override;
  void visit(CallExpr *) override;
  void visit(PipeExpr *) override;
  void visit(GeneratorExpr *) override;
  void visit(IfExpr *) override;
  void visit(BinaryExpr *) override;
  void visit(LambdaExpr *) override;
  void visit(YieldExpr *) override;
  void visit(AssignExpr *) override;

  void visit(AssignStmt *) override;
  void visit(AssignMemberStmt *) override;
  void visit(DelStmt *) override;
  void visit(YieldStmt *) override;
  void visit(YieldFromStmt *) override;
  void visit(WhileStmt *) override;
  void visit(ForStmt *) override;
  void visit(IfStmt *) override;
  void visit(MatchStmt *) override;
  void visit(ImportStmt *) override;
  void visit(TryStmt *) override;
  void visit(GlobalStmt *) override;
  void visit(FunctionStmt *) override;
  void visit(ClassStmt *) override;
  void visit(WithStmt *) override;

  Context::Item *findDominatingBinding(const std::string &, bool = true);
  void processChildCaptures();
  void switchToUpdate(ASTNode *binding, const std::string &, bool);

  std::vector<StringExpr::String> unpackFString(const std::string &value);

  template <typename Tn, typename... Ts> Tn *N(Ts &&...args) {
    Tn *t = ctx->cache->N<Tn>(std::forward<Ts>(args)...);
    t->setSrcInfo(getSrcInfo());
    return t;
  }
};

} // namespace codon::ast

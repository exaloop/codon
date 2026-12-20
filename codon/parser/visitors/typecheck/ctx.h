// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "codon/parser/cache.h"
#include "codon/parser/common.h"

namespace codon::ast {

class TypecheckVisitor;

/**
 * Typecheck context identifier.
 * Can be either a function, a class (type), or a variable.
 */
struct TypecheckItem : public SrcObject {
  /// Unique identifier (canonical name)
  std::string canonicalName;
  /// Base name (e.g., foo.bar.baz)
  InternedString baseName;
  /// Full module name
  InternedString moduleName;
  /// Type
  types::TypePtr type = nullptr;

  /// Information about number of nested conditionals (blocks).
  int blockLevel = 0;
  /// Specifies at which time the name was added to the context.
  /// Used to prevent using later definitions early (can happen in
  /// advanced type checking iterations).
  int64_t time = 0;

  /// Set if an identifier is a class or a function generic
  bool generic = false;
  bool typeOnlyImport = false;
  bool conditionalPlaceholder = false;

  TypecheckItem(std::string, InternedString, InternedString, types::TypePtr, int = 0);
  TypecheckItem(std::string, std::string_view, InternedString, types::TypePtr, int = 0);

  /* Convenience getters */
  const std::string &getBaseName() const { return baseName.str(); }
  const std::string &getModule() const { return moduleName.str(); }
  bool isVar() const { return !generic && !isFunc() && !isType(); }
  bool isFunc() const { return type->getFunc() != nullptr; }
  bool isType() const { return type->is(StdlibTypes::Type); }

  bool isGlobal() const { return blockLevel == 0 && baseName.empty(); }
  /// True if an identifier is within a conditional block
  /// (i.e., a block that might not be executed during the runtime)
  bool isConditional() const { return blockLevel > 0; }
  bool isGeneric() const { return generic; }
  types::LiteralKind getStaticKind() const { return type->getStaticKind(); }

  types::Type *getType() const { return type.get(); }
  const std::string &getName() const { return canonicalName; }

  int64_t getTime() const { return time; }
};

/** Context class that tracks identifiers during the typechecking. **/
struct TypeContext {
  using Item = std::shared_ptr<TypecheckItem>;
  using BindingStack = llvm::SmallVector<Item, 2>;
  using Map = std::unordered_map<std::string, BindingStack>;

  /// A pointer to the shared cache.
  Cache *cache;
  /// Maps an identifier to a stack of bindings (top is the current block).
  Map map;

  /// Holds the information about current base.
  /// A base is defined as a function or a class block.
  struct Base {
    /// Canonical name of a function or a class that owns this base.
    InternedString name;
    /// Function type
    types::TypePtr type;
    /// The return type of currently realized function
    types::TypePtr returnType;
    /// Typechecking iteration
    int iteration = 0;
    /// Only set for functions.
    FunctionStmt *func = nullptr;
    Stmt *suite = nullptr;
    /// Collect reached returns before committing to a result type or wrapping them.
    bool inferReturnType = false;
    /// Reached returns and whether each was originally bare, for nullable joining.
    std::vector<std::pair<ReturnStmt *, bool>> returnStatements;

    /// A stack of nested loops enclosing the current statement used for transforming
    /// "break" statement in loop-else constructs. Each loop is defined by a "break"
    /// variable created while parsing a loop-else construct. If a loop has no else
    /// block, the corresponding loop variable is empty.
    struct Loop {
      std::string breakVar;
      /// False if a loop has continue/break statement. Used for flattening static
      /// loops.
      bool flat = true;
      Loop(const std::string &breakVar) : breakVar(breakVar) {}
    };
    std::vector<Loop> loops;

    static constexpr int NONE_ARGUMENT_DEFAULT_PRIORITY = -1;
    std::map<int, std::set<types::TypePtr>> pendingDefaults;
    std::set<types::TypePtr> recursiveDependencies;
    /// True if a deferred realization is waiting on this base's return type.
    bool hasDependents = false;

  public:
    Base() = default;
    Base(std::string_view name, types::TypePtr type = nullptr,
         types::TypePtr returnType = nullptr)
        : name(name), type(std::move(type)), returnType(std::move(returnType)) {}
    Loop *getLoop() { return loops.empty() ? nullptr : &(loops.back()); }
    bool isType() const { return func == nullptr; }
  };

  struct BaseGuard {
    TypeContext *holder;
    BaseGuard(TypeContext *holder, const std::string &name) : holder(holder) {
      holder->state.bases.emplace_back();
      holder->state.bases.back().name = name;
      holder->addBlock();
    }
    ~BaseGuard() {
      holder->state.bases.pop_back();
      holder->popBlock();
    }
  };

  struct NarrowingPath {
    std::string root;
    std::vector<std::string> fields;

    auto operator<=>(const NarrowingPath &other) const = default;
    bool isPrefixOf(const NarrowingPath &other) const {
      if (root != other.root || fields.size() > other.fields.size())
        return false;
      for (size_t i = 0; i < fields.size(); i++)
        if (fields[i] != other.fields[i])
          return false;
      return true;
    }
    bool hasField(const std::string &field) const {
      for (const auto &f : fields)
        if (f == field)
          return true;
      return false;
    }
  };
  struct NarrowingFact {
    types::TypePtr targetType;
    bool stale = false;
    bool immutablePath = false;

    bool sameTarget(const NarrowingFact &other) const {
      return targetType && other.targetType &&
             (targetType == other.targetType ||
              (targetType->canRealize() && other.targetType->canRealize() &&
               targetType->realizedName() == other.targetType->realizedName()));
    }
  };
  // A path and all its descendants form one contiguous range.
  using NarrowingMap = std::map<NarrowingPath, NarrowingFact>;
  struct ConditionFacts {
    NarrowingMap onTrue;
    NarrowingMap onFalse;
    bool empty() const { return onTrue.empty() && onFalse.empty(); }
  };
  struct StmtNarrowingEffect {
    NarrowingMap added;
    std::vector<NarrowingPath> killed;
    std::vector<std::string> killedFields;
    bool callsOccurred = false;
    bool empty() const {
      return added.empty() && killed.empty() && killedFields.empty() && !callsOccurred;
    }
    void mergeFrom(const StmtNarrowingEffect &other) {
      killed.insert(killed.end(), other.killed.begin(), other.killed.end());
      killedFields.insert(killedFields.end(), other.killedFields.begin(),
                          other.killedFields.end());
      callsOccurred |= other.callsOccurred;
      for (const auto &[p, f] : other.added)
        added[p] = f;
    }
  };

  /// Mutable inference state saved and restored together on speculative rollback.
  struct InferenceState {
    /// Stack of blocks and their corresponding identifiers. Top of the stack is the
    /// current block.
    std::deque<std::vector<std::string>> stack;
    /// The absolute path of the current module.
    std::string filename;
    /// SrcInfo stack used for obtaining source information of the current expression.
    std::vector<ASTNode *> nodeStack;
    /// Current base stack (the last enclosing base is the last base in the stack).
    std::vector<Base> bases;
    /// Module information and its normalized identifier are assigned together.
    ImportFile moduleInfo = {ImportFile::PACKAGE, "", ""};
    InternedString moduleIdentifier;
    /// Set if the standard library is currently being loaded.
    bool isStdlibLoading = false;
    /// Resolve imports in a TYPE_CHECKING block without emitting initializer calls.
    bool typeOnlyImports = false;
    /// The current type-checking level (for type instantiation and generalization).
    int typecheckLevel = 0;
    int changedNodes = 0;
    /// Number of nested blocks (0 for toplevel)
    int blockLevel = 0;
    /// True if an early return is found (anything afterwards won't be typechecked)
    bool returnEarly = false;
    /// Stack of static loop control variables (used to emulate goto statements).
    std::vector<std::string> staticLoops = {};
    /// Current statement time.
    int64_t time = 0;
    bool autoPython = false;
    /// True if no side-effects allowed
    bool simpleTypes = false;

    NarrowingMap narrowings;
    // An exiting guard only needs to restore the paths it changed.
    NarrowingMap *guardUndo = nullptr;
    void rememberPath(const NarrowingPath &path) {
      if (guardUndo) {
        auto it = narrowings.find(path);
        guardUndo->try_emplace(path,
                               it == narrowings.end() ? NarrowingFact{} : it->second);
      }
    }
    std::unordered_map<const Expr *, ConditionFacts> condFacts;
    std::unordered_map<const Stmt *, StmtNarrowingEffect> stmtEffects;
    StmtNarrowingEffect *activeStmtEffect = nullptr;
    bool suppressNarrowing = false;
    /// Resolving an annotation without evaluating its types as class values.
    bool deferTypeRealization = false;
    bool inAnnotation = false;
    std::unordered_map<std::string, size_t> globalShadows;
  } state;

  /// Record bindings and inference state changed during a speculative realization.
  class BindingCheckpoint {
    TypeContext *context;
    BindingCheckpoint *previous;
    std::unordered_map<std::string, std::optional<BindingStack>> bindings;
    std::optional<InferenceState> savedState;
    friend struct TypeContext;

  public:
    explicit BindingCheckpoint(TypeContext *context)
        : context(context), previous(context->activeCheckpoint) {
      context->activeCheckpoint = this;
    }
    BindingCheckpoint(const BindingCheckpoint &) = delete;
    void prepare() {
      if (!savedState)
        savedState = context->state;
    }
    ~BindingCheckpoint() { context->activeCheckpoint = previous; }
    template <typename Preserve> void rollback(Preserve preserve) {
      if (!savedState)
        return;
      for (auto &[name, saved] : bindings) {
        if (saved) {
          context->map[name] = std::move(*saved);
        } else {
          auto current = context->map.find(name);
          if (current != context->map.end() && !current->second.empty() &&
              preserve(current->second.back())) {
            auto item = current->second.back();
            current->second.clear();
            current->second.push_back(std::move(item));
          } else {
            context->map.erase(name);
          }
        }
      }
      context->state = std::move(*savedState);
      savedState.reset();
    }
  };

private:
  BindingCheckpoint *activeCheckpoint = nullptr;
  void recordBinding(const std::string &name);
  void removeFromMap(const std::string &name);

public:
  explicit TypeContext(Cache *cache, std::string filename = "");
  TypeContext(const TypeContext &other)
      : cache(other.cache), map(other.map), state(other.state) {}
  TypeContext &operator=(const TypeContext &other) {
    if (this != &other) {
      cache = other.cache;
      map = other.map;
      state = other.state;
      activeCheckpoint = nullptr;
    }
    return *this;
  }
  TypeContext(TypeContext &&other) noexcept
      : cache(other.cache), map(std::move(other.map)), state(std::move(other.state)) {}
  TypeContext &operator=(TypeContext &&other) noexcept {
    if (this != &other) {
      cache = other.cache;
      map = std::move(other.map);
      state = std::move(other.state);
      activeCheckpoint = nullptr;
    }
    return *this;
  }

  void prepareCheckpoint();

  /// Add an object to the top of the stack.
  void add(const std::string &name, const Item &var);
  /// Remove the top-most object with a given identifier.
  void remove(const std::string &name);
  /// Return a top-most local object with a given identifier or nullptr if it does not
  /// exist.
  Item findLocal(const std::string &name) const {
    auto it = map.find(name);
    return it != map.end() ? it->second.front() : nullptr;
  }
  /// Add a new block (i.e. adds a stack level).
  void addBlock();
  /// Remove the top-most block and all variables it holds.
  void popBlock();
  const std::vector<std::string> &getBlock() const { return state.stack.front(); }

  /// The absolute path of a current module.
  std::string getFilename() const { return state.filename; }
  /// Sets the absolute path of a current module.
  void setFilename(std::string file) { state.filename = std::move(file); }

  /// Convenience functions to allow range-based for loops over a context.
  Map::iterator begin() { return map.begin(); }
  Map::iterator end() { return map.end(); }

  /* SrcInfo helpers */
  void pushNode(ASTNode *n) { state.nodeStack.emplace_back(n); }
  void popNode() { state.nodeStack.pop_back(); }
  ASTNode *getParentNode() const {
    assert(state.nodeStack.size() > 1);
    return state.nodeStack[state.nodeStack.size() - 2];
  }
  SrcInfo getSrcInfo() const { return state.nodeStack.back()->getSrcInfo(); }

  /// Convenience method for adding an object to the context.
  Item addVar(const std::string &name, const std::string &canonicalName,
              const types::TypePtr &type, int64_t time = 0,
              const SrcInfo &srcInfo = SrcInfo());
  Item addType(const std::string &name, const std::string &canonicalName,
               const types::TypePtr &type, const SrcInfo &srcInfo = SrcInfo());
  Item addFunc(const std::string &name, const std::string &canonicalName,
               const types::TypePtr &type, const SrcInfo &srcInfo = SrcInfo());
  /// Add the item to the standard library module, thus ensuring its visibility from all
  /// modules.
  Item addAlwaysVisible(const Item &item, bool = false);

  /// Get an item from the context before given srcInfo. If the item does not exist,
  /// nullptr is returned.
  Item find(const std::string &name, int64_t time = 0, const char * = nullptr) const;
  /// Get an item that exists in the context. If the item does not exist, assertion is
  /// raised.
  Item forceFind(const std::string &name) const;

  /// Return a canonical name of the current base.
  /// An empty string represents the toplevel base.
  InternedString getBaseName() const;
  /// Return the current module.
  InternedString getModule() const { return state.moduleIdentifier; }
  /// Assign module information and compute its normalized identifier once.
  void setModule(ImportFile module);
  const ImportFile &getModuleInfo() const { return state.moduleInfo; }
  /// Return the current module path.
  std::string getModulePath() const;
  /// Pretty-print the current context state.
  void dump();

  /// Generate a unique identifier (name) for a given string.
  std::string generateCanonicalName(const std::string &name, bool includeBase = false,
                                    bool noSuffix = false) const;
  /// True if we are at the toplevel.
  bool isGlobal() const;
  /// True if we are within a conditional block.
  bool isConditional() const;
  /// Get the current base.
  Base *getBase();
  /// True if the current base is function.
  bool inFunction() const;
  /// True if the current base is class.
  bool inClass() const;
  /// True if an item is defined outside of the current base or a module.
  bool isOuter(const Item &val) const;

  /// Convenience method for adding an object to the context.
  std::shared_ptr<TypecheckItem>
  addToplevel(const std::string &name, const std::shared_ptr<TypecheckItem> &item) {
    recordBinding(name);
    auto &bindings = map[name];
    bindings.insert(bindings.begin(), item);
    return item;
  }

public:
  /// Get the current realization depth (i.e., the number of nested realizations).
  size_t getRealizationDepth() const;
  /// Get the name of the current realization stack (e.g., `fn1:fn2:...`).
  std::string getRealizationStackName() const;

private:
  /// Pretty-print the current context state.
  void dump(int pad);
};

} // namespace codon::ast

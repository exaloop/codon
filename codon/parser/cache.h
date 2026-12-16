// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <map>
#include <memory_resource>
#include <ostream>
#include <set>
#include <string>
#include <vector>

#include "codon/cir/cir.h"
#include "codon/cir/pyextension.h"
#include "codon/compiler/error.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/ctx.h"

#define FILE_GENERATED "<generated>"

#define MODULE_MAIN "__main__"
#define STDLIB_INTERNAL_MODULE "internal"

#define MAIN_IMPORT ""
#define STDLIB_IMPORT ":stdlib:"

#define FN_DISPATCH_SUFFIX ":dispatch"
#define FN_SETTER_SUFFIX ":set_"

#define VAR_CLASS_TOPLEVEL ":toplevel"
#define VAR_USED_SUFFIX ":used"

#define MAX_ERRORS 5
#define MAX_TUPLE 2048
#define MAX_INT_WIDTH 10000
#define MAX_REALIZATION_DEPTH 200
#define MAX_STATIC_ITER 1024

namespace codon {
class Compiler;
}

namespace codon::ast {

struct TypecheckItem;

extern CODON_API const std::string VAR_ARGV;
extern CODON_API const std::string VAR_ARGC;
extern CODON_API const std::string FN_OPTIONAL_UNWRAP;

namespace StdlibTypes {
extern CODON_API const std::string Any;
extern CODON_API const std::string Array;
extern CODON_API const std::string BaseException;
extern CODON_API const std::string Bool;
extern CODON_API const std::string Callable;
extern CODON_API const std::string Capsule;
extern CODON_API const std::string Complex;
extern CODON_API const std::string Complex64;
extern CODON_API const std::string Coroutine;
extern CODON_API const std::string Dict;
extern CODON_API const std::string Float;
extern CODON_API const std::string Float16;
extern CODON_API const std::string Float32;
extern CODON_API const std::string Float128;
extern CODON_API const std::string BFloat16;
extern CODON_API const std::string Function;
extern CODON_API const std::string Generator;
extern CODON_API const std::string Int;
extern CODON_API const std::string Int64;
extern CODON_API const std::string List;
extern CODON_API const std::string FixedDict;
extern CODON_API const std::string LiteralTuple;
extern CODON_API const std::string NDArray;
extern CODON_API const std::string NoneType;
extern CODON_API const std::string Object;
extern CODON_API const std::string Optional;
extern CODON_API const std::string Ptr;
extern CODON_API const std::string PyError;
extern CODON_API const std::string Range;
extern CODON_API const std::string Set;
extern CODON_API const std::string Slice;
extern CODON_API const std::string String;
extern CODON_API const std::string ThreadLocal;
extern CODON_API const std::string Tuple;
extern CODON_API const std::string Type;
extern CODON_API const std::string TypeWrap;
extern CODON_API const std::string UInt;
extern CODON_API const std::string Union;
extern CODON_API const std::string UnrealizedType;
extern CODON_API const std::string UInt8;
extern CODON_API const std::string Vec;

extern CODON_API const std::string AsyncGenerator;
extern CODON_API const std::string ByRef;
extern CODON_API const std::string Bytes;
extern CODON_API const std::string ByVal;
extern CODON_API const std::string CallableTrait;
extern CODON_API const std::string ClassVar;
extern CODON_API const std::string Ellipsis;
extern CODON_API const std::string HasAttr;
extern CODON_API const std::string HasAttrDynamic;
extern CODON_API const std::string GetAttr;
extern CODON_API const std::string SetAttr;
extern CODON_API const std::string CompileError;
extern CODON_API const std::string Import;
extern CODON_API const std::string Internal;
extern CODON_API const std::string InternalArray;
extern CODON_API const std::string IsInstance;
extern CODON_API const std::string Literal;
extern CODON_API const std::string LiteralBool;
extern CODON_API const std::string LiteralInt;
extern CODON_API const std::string LiteralStr;
extern CODON_API const std::string Magic;
extern CODON_API const std::string NTuple;
extern CODON_API const std::string Overload;
extern CODON_API const std::string Partial;
extern CODON_API const std::string PtrOf;
extern CODON_API const std::string PyObject;
extern CODON_API const std::string RTTIType;
extern CODON_API const std::string Super;
extern CODON_API const std::string SuperF;
extern CODON_API const std::string SuperType;
extern CODON_API const std::string TypeInfo;
extern CODON_API const std::string TypeTrait;
}; // namespace StdlibTypes

/// Forward declarations
struct TypeContext;
struct TranslateContext;

/**
 * Cache encapsulation that holds data structures shared across various transformation
 * stages (AST transformation, type checking etc.). The subsequent stages (e.g. type
 * checking) assumes that previous stages populated this structure correctly.
 * Implemented to avoid a bunch of global objects.
 */
struct Cache {
  /// Filesystem object used for accessing files.
  std::shared_ptr<IFilesystem> fs;
  /// Stores a count for each identifier (name) seen in the code.
  /// Used to generate unique identifier for each name in the code (e.g. Foo -> Foo.2).
  std::unordered_map<std::string, int> identifierCount;
  /// Maps a unique identifier back to the original name in the code
  /// (e.g. Foo.2 -> Foo).
  std::unordered_map<std::string, std::string> reverseIdentifierLookup;
  /// Number of code-generated source code positions. Used to generate the next unique
  /// source-code position information.
  int generatedSrcInfoCount = 0;
  /// Number of unbound variables so far. Used to generate the next unique unbound
  /// identifier.
  int unboundCount = 256;
  /// Number of auto-generated variables so far. Used to generate the next unique
  /// variable name in getTemporaryVar() below.
  int varCount = 0;
  /// Scope counter. Each conditional block gets a new scope ID.
  int blockCount = 1;

  /// Holds module import data.
  struct Module {
    /// Predeclared classes, keyed by source identity (preserved by AST cloning).
    std::unordered_map<int, std::shared_ptr<TypecheckItem>> classHeaders;
    /// Relative module name (e.g., `foo.bar`)
    std::string name;
    /// Absolute filename of an import.
    std::string filename;
    /// Import typechecking context.
    std::shared_ptr<TypeContext> ctx;
    /// Unique import variable for checking already loaded imports.
    std::string importVar;
    /// File content (line:col indexable)
    std::vector<std::string> content;
    /// Set if loaded at toplevel
    bool loadedAtToplevel = true;

    void update(const std::string &name, const std::string &filename,
                const std::shared_ptr<TypeContext> &ctx) {
      this->name = name;
      this->filename = filename;
      this->ctx = ctx;
    }
  };

  /// Compiler
  Compiler *compiler = nullptr;
  /// IR module.
  ir::Module *module = nullptr;

  /// Table of imported files that maps an absolute filename to an Import structure.
  /// By convention, the key of the Codon's standard library is ":stdlib:",
  /// and the main module is "".
  std::unordered_map<std::string, Module> imports;

  /// Classes whose field layouts have not been checked yet.
  std::unordered_set<std::string> incompleteClasses;

  /// Set of unique (canonical) global identifiers for marking such variables as global
  /// in code-generation step and in JIT.
  std::map<std::string, ir::Var *> globals;

  /// Stores class data for each class (type) in the source code.
  struct Class {
    /// Module information
    std::string module;

    /// Generic (unrealized) class template AST.
    ClassStmt *ast = nullptr;
    /// Non-simplified AST. Used for base class instantiation.
    ClassStmt *originalAst = nullptr;
    std::vector<Param> headerParams;
    /// Maps constructor parameters to the class generics they determine.
    std::unordered_map<std::string, std::string> deducedInitGenerics;

    /// Class method lookup table. Each non-canonical name points
    /// to a root function name of a corresponding method.
    std::unordered_map<std::string, std::string> methods;

    /// A class field (member).
    struct ClassField {
      /// Field name.
      std::string name;
      /// A corresponding generic field type.
      types::TypePtr type;
      /// Base class name (if available)
      std::string baseClass;
      Expr *typeExpr;
      /// Whether this field was inferred from this class's initializer.
      bool autoDeduced = false;

      ClassField(const std::string &name, const types::TypePtr &type,
                 const std::string &baseClass, Expr *typeExpr = nullptr)
          : name(name), type(type), baseClass(baseClass), typeExpr(typeExpr) {}
      types::Type *getType() const { return type.get(); }
    };
    /// A list of class' ClassField instances. List is needed (instead of map) because
    /// the order of the fields matters.
    std::vector<ClassField> fields;

    /// Dictionary of class variables: a name maps to a canonical name.
    std::unordered_map<std::string, std::string> classVars;

    /// A class realization.
    struct ClassRealization {
      /// Realized class type.
      std::shared_ptr<types::ClassType> type;
      /// A list of field names and realization's realized field types.
      std::vector<std::pair<std::string, types::TypePtr>> fields;
      /// IR type pointer.
      codon::ir::Type *ir = nullptr;
      // Bases (in MRO order)
      std::vector<std::shared_ptr<types::ClassType>> bases;

      /// Realization vtable (for each base class).
      /// Maps {base, function signature} to {thunk realization, thunk ID}.
      /// Base can be the realization itself.
      /// Order is important so map is used instead of unordered_map.
      std::map<size_t, std::shared_ptr<types::FuncType>> vtable;
      /// Realization ID
      size_t id = 0;

      types::ClassType *getType() const { return type.get(); }
    };
    /// Realization lookup table that maps a realized class name to the corresponding
    /// ClassRealization instance.
    std::unordered_map<std::string, std::shared_ptr<ClassRealization>> realizations;

    /// Set if a class is polymorphic and has RTTI.
    bool rtti = false;
    /// MRO
    std::vector<std::shared_ptr<types::ClassType>> mro;
    /// Classes whose base is this class
    std::unordered_set<std::string> descendants;

    int jitCell = 0;

    bool hasRTTI() const {
      return mro.size() > 1 || ast->getName() == StdlibTypes::Object;
    }
  };
  /// Class lookup table that maps a canonical class identifier to the corresponding
  /// Class instance.
  std::unordered_map<std::string, Class> classes;
  size_t classRealizationCnt = 0;

  Class *getClass(const types::ClassType *);

  std::map<std::string, size_t> thunkIds;
  struct VirtualCall {
    /// Caller's ABI and the receiver type before coercing the self argument.
    std::shared_ptr<types::FuncType> signature;
    std::shared_ptr<types::ClassType> receiver;
    /// Whether the receiver can require runtime dispatch.
    bool active = false;
  };
  std::map<size_t, VirtualCall> virtualCalls;
  std::map<size_t, std::shared_ptr<types::FuncType>> superCalls;
  std::map<size_t, std::shared_ptr<types::FuncType>> superCallSignatures;

  struct Function {
    /// Module information
    std::string module;
    std::string rootName;
    /// Generic (unrealized) function template AST.
    FunctionStmt *ast;
    /// Unrealized function type.
    std::shared_ptr<types::FuncType> type;

    /// Non-simplified AST.
    FunctionStmt *origAst = nullptr;
    bool isToplevel = false;

    /// A function realization.
    struct FunctionRealization {
      /// Realized function type.
      std::shared_ptr<types::FuncType> type;
      /// Realized function AST (stored here for later realization in code generations
      /// stage).
      FunctionStmt *ast;
      /// IR function pointer.
      ir::Func *ir;
      /// Resolved captures
      std::vector<std::string> captures;
      /// Whether this constructor requires an independent field-initialization check.
      /// Targets realized only for super() dispatch are checked through the caller.
      bool checkInitialization = false;

      types::FuncType *getType() const { return type.get(); }
    };
    /// Realization lookup table that maps a realized function name to the corresponding
    /// FunctionRealization instance.
    std::unordered_map<std::string, std::shared_ptr<FunctionRealization>> realizations =
        {};
    std::set<std::string> captures = {};

    types::FuncType *getType() const { return type.get(); }
  };
  /// Function lookup table that maps a canonical function identifier to the
  /// corresponding Function instance.
  std::unordered_map<std::string, Function> functions;

  /// Maps a "root" name of each function to the list of names of the function
  /// overloads (canonical names).
  std::unordered_map<std::string, std::vector<std::string>> overloads;

  /// Pointer to the later contexts needed for IR API access.
  std::shared_ptr<TypeContext> typeCtx = nullptr;
  std::shared_ptr<TranslateContext> codegenCtx = nullptr;
  /// Set of function realizations that are to be translated to IR.
  std::set<std::pair<std::string, std::string>> pendingRealizations;

  /// Custom operators
  std::unordered_map<std::string,
                     std::pair<bool, std::function<Stmt *(ast::TypecheckVisitor *,
                                                          ast::CustomStmt *)>>>
      customBlockStmts;
  std::unordered_map<std::string,
                     std::function<Stmt *(ast::TypecheckVisitor *, ast::CustomStmt *)>>
      customExprStmts;

  int jitCell = 0;

  std::unordered_set<size_t> generatedTuples;
  std::unordered_map<std::string, int> generatedKwTuples;
  std::vector<std::vector<std::string>> generatedTupleNames = {{}};
  ParserErrors errors;

public:
  explicit Cache(std::vector<ASTNodePtr> &nodes, std::string argv0,
                 const std::shared_ptr<IFilesystem> &fs,
                 std::pmr::memory_resource *nodeStorage);

  /// Return a uniquely named temporary variable of a format
  /// "{sigil}_{prefix}{counter}". A sigil should be a non-lexable symbol.
  std::string getTemporaryVar(const std::string &prefix = "", char sigil = '%');
  /// Get the non-canonical version of a canonical name.
  std::string rev(const std::string &s);

  /// Generate a unique SrcInfo for internally generated AST nodes.
  SrcInfo generateSrcInfo();
  /// Get file contents at the given location.
  std::string getContent(const SrcInfo &info);

  /// Realization API.

  /// Find a class with a given canonical name and return a matching types::Type pointer
  /// or a nullptr if a class is not found.
  /// Returns an _uninstantiated_ type.
  types::ClassType *findClass(const std::string &name) const;
  /// Find a function with a given canonical name and return a matching types::Type
  /// pointer or a nullptr if a function is not found.
  /// Returns an _uninstantiated_ type.
  types::FuncType *findFunction(const std::string &name) const;
  /// Find the canonical name of a class method.
  std::string getMethod(types::ClassType *typ, const std::string &member);
  /// Find the class method in a given class type that best matches the given arguments.
  /// Returns an _uninstantiated_ type.
  types::FuncType *findMethod(types::ClassType *typ, const std::string &member,
                              const std::vector<types::Type *> &args) const;

  /// Given a class type and the matching generic vector, instantiate the type and
  /// realize it.
  ir::Type *realizeType(types::ClassType *type,
                        const std::vector<types::TypePtr> &generics = {});
  /// Given a function type and function arguments, instantiate the type and
  /// realize it. The first argument is the function return type.
  /// You can also pass function generics if a function has one (e.g. T in def
  /// foo[T](...)). If a generic is used as an argument, it will be auto-deduced. Pass
  /// only if a generic cannot be deduced from the provided args.
  ir::Func *realizeFunction(types::FuncType *type,
                            const std::vector<types::TypePtr> &args,
                            const std::vector<types::TypePtr> &generics = {},
                            types::ClassType *parentClass = nullptr);

  ir::Type *makeTuple(const std::vector<types::TypePtr> &types);
  ir::Type *makeFunction(const std::vector<types::TypePtr> &types);
  ir::Type *makeUnion(const std::vector<types::TypePtr> &types);

  size_t getRealizationId(types::ClassType *type);
  std::vector<size_t> getBaseRealizationIds(types::ClassType *type);
  std::vector<size_t> getChildRealizationIds(types::ClassType *type);

  std::vector<ir::SeriesFlow *> parseCode(const std::string &code);

  static std::vector<std::shared_ptr<types::ClassType>>
  mergeC3(std::vector<std::vector<types::TypePtr>> &);

  std::shared_ptr<ir::PyModule> pyModule = nullptr;
  void populatePythonModule();

private:
  std::vector<ASTNodePtr> *_nodes;
  std::pmr::memory_resource *_nodeStorage;

public:
  /// Convenience method that constructs a node with the visitor's source location.
  template <typename Tn, typename... Ts> Tn *N(Ts &&...args) {
    auto *storage = _nodeStorage->allocate(sizeof(Tn), alignof(Tn));
    ASTNodePtr node(::new (storage) Tn(std::forward<Ts>(args)...));
    Tn *t = static_cast<Tn *>(node.get());
    t->cache = this;
    _nodes->push_back(std::move(node));
    return t;
  }
  template <typename Tn, typename... Ts> Tn *NS(const ASTNode *srcInfo, Ts &&...args) {
    Tn *t = N<Tn>(std::forward<Ts>(args)...);
    t->setSrcInfo(srcInfo->getSrcInfo());
    return t;
  }

  /// Monotonic counter incremented whenever a realization or return-type inference
  /// makes progress; guards memoized deferred realizations against redundant retries.
  uint64_t tcProgressEpoch = 0;
  struct DeferredRealization {
    uint64_t epoch = 0;
    std::set<types::TypePtr> dependencies;
  };
  std::unordered_map<std::string, DeferredRealization> deferredRealizations;

  std::unordered_map<std::string, double> _timings;
  struct CTimer {
    Cache *c;
    Timer t;
    std::string name;
    CTimer(Cache *c, std::string n) : c(c), t(Timer("")), name(std::move(n)) {}
    double elapsed() const { return t.elapsed(); }
    ~CTimer() {
      c->_timings[name] += t.elapsed();
      t.logged = true;
    }
  };

  template <typename T>
  std::vector<T *> castVectorPtr(std::vector<std::shared_ptr<T>> v) {
    std::vector<T *> r;
    r.reserve(v.size());
    for (const auto &i : v)
      r.emplace_back(i.get());
    return r;
  }
};

} // namespace codon::ast

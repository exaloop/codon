// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include "codon/cir/cir.h"
#include "codon/cir/llvm/llvm.h"
#include "codon/cir/pyextension.h"
#include "codon/compiler/options.h"
#include "codon/dsl/plugins.h"
#include "codon/util/common.h"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace codon {
namespace ir {

class LLVMVisitor : public util::ConstVisitor {
private:
  struct CoroData {
    /// Coroutine promise (where yielded values are stored)
    llvm::Value *promise;
    /// Coroutine handle
    llvm::Value *handle;
    /// Coroutine cleanup block
    llvm::BasicBlock *cleanup;
    /// Coroutine suspend block
    llvm::BasicBlock *suspend;
    /// Coroutine exit block
    llvm::BasicBlock *exit;
    /// True if coroutine represents 'async' function
    bool async;

    void reset() {
      promise = handle = cleanup = suspend = exit = nullptr;
      async = false;
    }
  };

  struct NestableData {
    int sequenceNumber;

    NestableData() : sequenceNumber(-1) {}
  };

  struct LoopData : NestableData {
    /// Block to branch to in case of "break"
    llvm::BasicBlock *breakBlock;
    /// Block to branch to in case of "continue"
    llvm::BasicBlock *continueBlock;
    /// Loop id
    id_t loopId;

    LoopData(llvm::BasicBlock *breakBlock, llvm::BasicBlock *continueBlock, id_t loopId)
        : NestableData(), breakBlock(breakBlock), continueBlock(continueBlock),
          loopId(loopId) {}

    void reset() { breakBlock = continueBlock = nullptr; }
  };

  struct TryCatchData : NestableData {
    /// Possible try-catch states when reaching finally block
    enum State { NOT_THROWN = 0, THROWN, CAUGHT, RETURN, BREAK, CONTINUE, RETHROW };
    /// Exception block
    llvm::BasicBlock *exceptionBlock;
    /// Exception route block
    llvm::BasicBlock *exceptionRouteBlock;
    /// Finally start block
    llvm::BasicBlock *finallyBlock;
    /// Block to support exceptions raised from 'except' and 'else' blocks
    llvm::BasicBlock *finallyExceptionBlock;
    /// Try-catch catch types
    std::vector<Type *> catchTypes;
    /// Try-catch handlers, corresponding to catch types
    std::vector<llvm::BasicBlock *> handlers;
    /// Exception state flag (see "State")
    llvm::Value *excFlag;
    /// Storage for caught exception
    llvm::Value *catchStore;
    /// How far to delegate up the finally chain
    llvm::Value *delegateDepth;
    /// Storage for postponed return
    llvm::Value *retStore;
    /// Loop being manipulated
    llvm::Value *loopSequence;

    TryCatchData()
        : NestableData(), exceptionBlock(nullptr), exceptionRouteBlock(nullptr),
          finallyBlock(nullptr), finallyExceptionBlock(nullptr), catchTypes(),
          handlers(), excFlag(nullptr), catchStore(nullptr), delegateDepth(nullptr),
          retStore(nullptr), loopSequence(nullptr) {}

    void reset() {
      exceptionBlock = exceptionRouteBlock = finallyBlock = finallyExceptionBlock =
          nullptr;
      catchTypes.clear();
      handlers.clear();
      excFlag = catchStore = delegateDepth = loopSequence = nullptr;
    }
  };

  struct CatchData : NestableData {
    /// Exception object
    llvm::Value *exception;
    /// Exception type ID
    llvm::Value *typeId;
  };

  struct DebugInfo {
    /// LLVM debug info builder
    std::unique_ptr<llvm::DIBuilder> builder;
    /// Current compilation unit
    llvm::DICompileUnit *unit;
    /// Program command-line flags
    std::string flags;
    /// Cached DIFile nodes keyed by source path
    std::unordered_map<std::string, llvm::DIFile *> fileCache;
    /// Cached DIType nodes keyed by canonical CIR Type pointer
    std::unordered_map<const Type *, llvm::DIType *> typeCache;
    /// Cached DICompositeType nodes keyed by type name (breaks recursive cycles)
    std::unordered_map<std::string, llvm::DICompositeType *> compositeCache;

    DebugInfo() : builder(), unit(nullptr), flags() {}

    llvm::DIFile *getFile(const std::string &path);

    void reset() {
      builder = {};
      unit = nullptr;
      fileCache.clear();
      typeCache.clear();
      compositeCache.clear();
    }
  };

  /// Compiler options
  Options *options;
  /// LLVM context used for compilation
  std::unique_ptr<llvm::LLVMContext> context;
  /// Module we are compiling
  std::unique_ptr<llvm::Module> M;
  /// LLVM IR builder used for constructing LLVM IR
  std::unique_ptr<llvm::IRBuilder<>> B;
  /// Current function we are compiling
  llvm::Function *func;
  /// Current basic block we are compiling
  llvm::BasicBlock *block;
  /// Last compiled value
  llvm::Value *value;
  /// LLVM values corresponding to IR variables
  std::unordered_map<id_t, llvm::Value *> vars;
  /// LLVM functions corresponding to IR functions
  std::unordered_map<id_t, llvm::Function *> funcs;
  /// Native entry points for first-class functions; direct Codon calls use funcs.
  std::unordered_map<llvm::Function *, llvm::Function *> winCallbacks;
  /// Cached AOT LLVM function names keyed by CIR function ID
  std::unordered_map<id_t, std::string> functionNames;
  /// Next numeric suffix per full CIR function name, distinguishing clones
  std::unordered_map<std::string, size_t> functionNameCounts;
  /// AOT resolution of an owner's segment offset, before adding a field's local
  /// offset. Neither a constant nor a function means dynamic MRO lookup is needed.
  struct FieldOffsetResolver {
    /// True when all known subtypes place this owner's segment at the same offset
    bool constant;
    /// Common byte offset from the allocation start, valid when constant is true
    uint64_t offset;
    /// Shared i64(dynamic type ID) -> segment offset resolver, or nullptr
    llvm::Function *function;
  };
  /// (Static receiver type ID, declaring owner type ID) -> AOT offset resolution.
  /// LLVM function pointers belong to the current module; cleared by clearLLVMData().
  std::map<std::pair<id_t, id_t>, FieldOffsetResolver> fieldOffsetResolvers;
  /// LLVM VIRTUAL_LOOKUP helpers -> their static CIR receiver types. Retains the
  /// information needed to recognize lowered dispatch at a call site; per-module.
  std::unordered_map<llvm::Function *, const RefType *> virtualLookupTypes;
  /// (Static receiver type ID, semantic thunk ID) -> complete AOT target set.
  /// Empty entries retain general lookup. All LLVM pointers are per-module.
  std::map<std::pair<int64_t, int64_t>,
           std::vector<std::pair<int64_t, llvm::Function *>>>
      virtualTargets;
  /// Type IDs whose descriptors have been emitted; retained across JIT modules
  std::unordered_set<int64_t> emittedTypeInfo;
  /// Last emitted semantic-thunk -> CIR-function-ID map for each type. Comparing
  /// these maps detects JIT method-table changes without retaining LLVM pointers.
  std::unordered_map<int64_t, std::map<size_t, id_t>> emittedTypeMethods;
  /// Pending (existing JIT descriptor, new initializer) updates. Only dispatch
  /// fields are copied before publishing the registry; layout fields stay immutable.
  std::vector<std::pair<llvm::GlobalVariable *, llvm::Constant *>> typeInfoUpdates;
  /// Whether the shared registry global has been emitted; later JIT modules refer
  /// to its existing storage rather than defining another registry
  bool emittedTypeRegistry = false;
  /// Unique suffix for generated descriptor/registry initializer functions
  size_t runtimeInitializerCount = 0;
  /// Latest initializer's symbol name; the JIT invokes it before executing the cell
  std::string runtimeInitializerName;
  /// Coroutine data, if current function is a coroutine
  CoroData coro;
  /// Loop data stack, containing break/continue blocks
  std::vector<LoopData> loops;
  /// Try-block data stack
  std::vector<TryCatchData> trycatch;
  /// Finally-block data stack
  std::vector<TryCatchData> finally;
  /// Catch-block data stack
  std::vector<CatchData> catches;
  /// Deferred AOT TypeInfo._lookup function; populated at the end of visit(Module)
  /// once the complete set of reachable runtime TypeInfo descriptors is known.
  llvm::Function *aotTypeInfoLookup = nullptr;
  /// Debug information
  DebugInfo db;
  /// Plugin manager
  PluginManager *plugins;

  llvm::DIType *getDITypeHelper(Type *t);
  void finalizeAOTRuntimeTypeInfo(const Module *module);

  /// GC allocation functions
  llvm::FunctionCallee makeAllocFunc(bool atomic, bool uncollectable = false);
  // GC reallocation function
  llvm::FunctionCallee makeReallocFunc();
  // GC free function
  llvm::FunctionCallee makeFreeFunc();
  /// Personality function for exception handling
  llvm::FunctionCallee makePersonalityFunc();
  /// Win64 SEH filter referenced by JIT'd catchpad scope tables. Returns an
  /// in-module thunk (compiled into the JIT slab, hence within the __ImageBase
  /// window) that forwards to the real `seq_exc_filter` in codonrt via a 64-bit
  /// pointer — avoids an out-of-range `.xdata` IMGREL when codonrt is loaded far
  /// from the anchor. AOT and non-Windows callers use `seq_exc_filter` directly.
  llvm::FunctionCallee makeWinEHFilter();
  /// Exception allocation function
  llvm::FunctionCallee makeExcAllocFunc();
  /// Exception throw function
  llvm::FunctionCallee makeThrowFunc();
  /// Program termination function
  llvm::FunctionCallee makeTerminateFunc();

  // Try-catch types and utilities
  llvm::StructType *getTypeInfoType();
  /// Gets the shared runtime type descriptor layout.
  /// Must match runtime::TypeInfo and the stdlib TypeInfo.
  /// @return the LLVM type of a runtime type descriptor
  llvm::StructType *getRuntimeTypeInfoType();
  /// Gets the layout of fields declared by a class, excluding inherited fields.
  /// @param type the reference type with runtime metadata
  /// @return the class's own-field layout
  llvm::StructType *getOwnLayout(RefType *type);
  /// Gets the allocation layout of a reference type.
  /// Plain classes contain only fields; polymorphic classes have a header and
  /// base-first segments in reverse MRO order. References point to the allocation
  /// start.
  /// @param type the reference type
  /// @return the object allocation layout
  llvm::StructType *getObjectLayout(RefType *type);
  /// Gets the allocation offset of a declaring class's own-field segment.
  /// @param type the concrete reference type
  /// @param owner the declaring class in the type's MRO
  /// @return the byte offset from the allocation start
  uint64_t getObjectOwnerOffset(RefType *type, RefType *owner);
  /// Gets a field offset for an allocation of the given concrete type.
  /// @param type the concrete reference type
  /// @param index the source-visible field index, including inherited fields
  /// @return the byte offset from the allocation start, including padding
  uint64_t getObjectFieldOffset(RefType *type, size_t index);
  /// Emits or references a runtime type descriptor.
  /// AOT descriptors are constant; JIT descriptor addresses remain stable across cells.
  /// @param type the type with runtime metadata
  /// @return the descriptor global in the current LLVM module
  llvm::GlobalVariable *getRuntimeTypeInfo(Type *type);
  /// @return the shared JIT {count, table} global for type-ID lookup across cells
  llvm::GlobalVariable *getRuntimeTypeRegistry();
  /// Emits a JIT initializer to refresh method tables and publish the registry.
  /// @param module the CIR module containing the current runtime type metadata
  void prepareRuntimeTypeInfo(Module *module);
  /// Loads a field from a runtime type descriptor.
  /// @param info the descriptor pointer
  /// @param field the runtime::TypeInfoField ABI index
  /// @return the loaded field value
  llvm::Value *loadRuntimeField(llvm::Value *info, unsigned field);
  /// Resolves a field address using the static receiver type and runtime layout.
  /// Chooses a proven AOT offset/resolver or a dynamic MRO search.
  /// @param object the canonical pointer to the start of the allocation
  /// @param type the static receiver type
  /// @param field the field name
  /// @return the field's address
  llvm::Value *getFieldAddress(llvm::Value *object, RefType *type,
                               const std::string &field, RefType *exactType = nullptr);
  /// Evaluates a type query with this module's target layout.
  /// @param function the valid type-query intrinsic declaration
  /// @return the query result as an LLVM constant
  llvm::Constant *codegenTypeQuery(const InternalFunc *function);
  /// Emits a compiler intrinsic, including its normal control-flow effects.
  /// @param function the valid intrinsic declaration
  /// @param args the lowered runtime arguments
  /// @return the generated intrinsic result
  llvm::Value *codegenIntrinsic(const InternalFunc *function,
                                const std::vector<llvm::Value *> &args);
  llvm::StructType *getPadType();
  llvm::StructType *getExceptionType();
  llvm::GlobalVariable *getTypeIdxVar(Type *catchType);
  int getTypeIdx(Type *catchType = nullptr);

  // General function helpers
  llvm::Value *call(llvm::FunctionCallee callee, llvm::ArrayRef<llvm::Value *> args);
  llvm::Function *makeLLVMFunction(const Func *, bool declarationOnly = false);
  void makeYield(llvm::Value *value = nullptr, bool finalYield = false);
  std::string buildLLVMCodeString(const LLVMFunc *);
  void callStage(const PipelineFlow::Stage *stage);
  void codegenPipeline(const std::vector<const PipelineFlow::Stage *> &stages,
                       unsigned where = 0);

  // Loop and try-catch state
  void enterLoop(LoopData data);
  void exitLoop();
  void enterTry(TryCatchData data);
  void exitTry();
  void enterFinally(TryCatchData data);
  void exitFinally();
  void enterCatch(CatchData data);
  void exitCatch();
  TryCatchData *getInnermostTryCatch();
  TryCatchData *getInnermostTryCatchBeforeLoop();

  // Global constructor setup
  void setupGlobalCtor();

  // Python extension setup
  llvm::Function *createPyTryCatchWrapper(llvm::Function *func);

  // LLVM passes
  void runLLVMPipeline();

  llvm::Value *getVar(const Var *var);
  void insertVar(const Var *var, llvm::Value *x) { vars.emplace(var->getId(), x); }
  llvm::Function *getFunc(const Func *func);
  void insertFunc(const Func *func, llvm::Function *x) {
    funcs.emplace(func->getId(), x);
  }
  llvm::Value *getDummyVoidValue() { return llvm::ConstantTokenNone::get(*context); }
  bool isStorableType(llvm::Type *type);
  llvm::Value *getDummyValue(llvm::Type *type);
  llvm::DISubprogram *getDISubprogramForFunc(const Func *x);
  std::string getLLVMNameForFunction(const Func *function);
  bool needsWinExportWrapper(const Func *function);
  llvm::Function *makeWinExportWrapper(llvm::StringRef name, llvm::Function *body,
                                       bool exported = true);
  llvm::Function *getFunctionValue(const Func *function);
  void prepareWinExports();
  void clearLLVMData();

public:
  static std::string getGlobalCtorName();
  static std::string getNameForFunction(const Func *x);
  static std::string getNameForVar(const Var *x);

  static std::string getDebugNameForVariable(const Var *x) {
    std::string name = x->getName();
    auto pos = name.find(".");
    if (pos != 0 && pos != std::string::npos) {
      return name.substr(0, pos);
    } else {
      return name;
    }
  }

  static const SrcInfo *getDefaultSrcInfo() {
    static SrcInfo defaultSrcInfo("<internal>", 0, 0, 0);
    return &defaultSrcInfo;
  }

  static const SrcInfo *getSrcInfo(const Node *x) {
    if (auto *srcInfo = x->getAttribute<SrcInfoAttribute>()) {
      return &srcInfo->info;
    } else {
      return getDefaultSrcInfo();
    }
  }

  /// Constructs an LLVM visitor.
  explicit LLVMVisitor(Options *options);

  llvm::LLVMContext &getContext() { return *context; }
  llvm::IRBuilder<> &getBuilder() { return *B; }
  llvm::Module *getModule() { return M.get(); }
  llvm::FunctionCallee getFunc() { return func; }
  llvm::BasicBlock *getBlock() { return block; }
  llvm::Value *getValue() { return value; }
  std::unordered_map<id_t, llvm::Value *> &getVars() { return vars; }
  std::unordered_map<id_t, llvm::Function *> &getFuncs() { return funcs; }
  CoroData &getCoro() { return coro; }
  std::vector<LoopData> &getLoops() { return loops; }
  std::vector<TryCatchData> &getTryCatch() { return trycatch; }
  DebugInfo &getDebugInfo() { return db; }

  void setFunc(llvm::Function *f) { func = f; }
  void setBlock(llvm::BasicBlock *b) { block = b; }
  void setValue(llvm::Value *v) { value = v; }

  /// Registers a new global variable or function with
  /// this visitor.
  /// @param var the global variable (or function) to register
  void registerGlobal(const Var *var);

  /// Returns a new LLVM module initialized for the host
  /// architecture.
  /// @param context LLVM context used for creating module
  /// @param src source information for the new module
  /// @return a new module
  std::unique_ptr<llvm::Module> makeModule(llvm::LLVMContext &context,
                                           const SrcInfo *src = nullptr);

  /// Returns the current module/LLVM context and replaces them
  /// with new, fresh ones. References to variables or functions
  /// from the old module will be included as "external".
  /// @param module the IR module
  /// @param src source information for the new module
  /// @return the current module/context, replaced internally
  std::pair<std::unique_ptr<llvm::Module>, std::unique_ptr<llvm::LLVMContext>>
  takeModule(Module *module, const SrcInfo *src = nullptr);
  /// Gets the most recently emitted runtime type initializer's symbol name.
  /// The JIT must run this initializer before executing the corresponding cell.
  /// @return the initializer's symbol name, or an empty string before one is emitted
  const std::string &getRuntimeInitializerName() const {
    return runtimeInitializerName;
  }

  /// Sets current debug info based on a given node.
  /// @param node the node whose debug info to use
  void setDebugInfoForNode(const Node *node);

  /// Compiles a given IR node, updating the internal
  /// LLVM value and/or function as a result.
  /// @param node the node to compile
  void process(const Node *node);

  /// Dumps the unoptimized module IR to a file.
  /// @param filename name of file to write IR to
  void dump(const std::string &filename = "_dump.ll");
  /// Writes module as native object file.
  /// @param filename the .o file to write to
  /// @param pic true to write position-independent code
  /// @param assembly true to write assembly instead of binary
  void writeToObjectFile(const std::string &filename, bool pic = false,
                         bool assembly = false);
  /// Writes module as LLVM bitcode file.
  /// @param filename the .bc file to write to
  void writeToBitcodeFile(const std::string &filename);
  /// Writes module as LLVM IR file.
  /// @param filename the .ll file to write to
  void writeToLLFile(const std::string &filename, bool optimize = true);
  /// Writes module as native executable. Invokes an
  /// external linker to generate the final executable.
  /// @param filename the file to write to
  /// @param argv0 compiler's argv[0] used to set rpath
  /// @param library whether to make a shared library
  /// @param libs library names to link
  /// @param lflags extra flags to pass linker
  void writeToExecutable(const std::string &filename, const std::string &argv0,
                         bool library = false,
                         const std::vector<std::string> &libs = {},
                         const std::string &lflags = "");
  /// Writes module as Python extension object.
  /// @param pymod extension module
  /// @param filename the file to write to
  void writeToPythonExtension(const PyModule &pymod, const std::string &filename);
  /// Runs optimization passes on module and writes the result
  /// to the specified file. The output type is determined by
  /// the file extension (.ll for LLVM IR, .bc for LLVM bitcode
  /// .o or .obj for object file, other for executable).
  /// @param filename name of the file to write to
  /// @param argv0 compiler's argv[0] used to set rpath
  /// @param libs library names to link to, if creating executable
  /// @param lflags extra flags to pass linker, if creating executable
  void compile(const std::string &filename, const std::string &argv0,
               const std::vector<std::string> &libs = {},
               const std::string &lflags = "");
  /// Runs optimization passes on module and executes it.
  /// @param args vector of arguments to program
  /// @param libs vector of libraries to load
  /// @param envp program environment
  void run(const std::vector<std::string> &args = {},
           const std::vector<std::string> &libs = {},
           const char *const *envp = nullptr);

  /// Gets LLVM type from IR type
  /// @param t the IR type
  /// @return corresponding LLVM type
  llvm::Type *getLLVMType(Type *t);
  /// Gets LLVM function type from IR function type
  /// @param t the IR type (must be FuncType)
  /// @return corresponding LLVM function type
  llvm::FunctionType *getLLVMFuncType(Type *t);
  /// Gets the LLVM debug info type from the IR type
  /// @param t the IR type
  /// @return corresponding LLVM DI type
  llvm::DIType *getDIType(Type *t);
  /// Gets loop data for a given loop id
  /// @param loopId the IR id of the loop
  /// @return the loop's datas
  LoopData *getLoopData(id_t loopId);

  /// Sets the plugin manager
  /// @param p the plugin manager
  void setPluginManager(PluginManager *p) { plugins = p; }
  /// @return the plugin manager
  PluginManager *getPluginManager() { return plugins; }

  void visit(const Module *) override;
  void visit(const BodiedFunc *) override;
  void visit(const ExternalFunc *) override;
  void visit(const InternalFunc *) override;
  void visit(const LLVMFunc *) override;
  void visit(const Var *) override;
  void visit(const VarValue *) override;
  void visit(const PointerValue *) override;

  void visit(const IntConst *) override;
  void visit(const FloatConst *) override;
  void visit(const BoolConst *) override;
  void visit(const StringConst *) override;
  void visit(const BytesConst *) override;
  void visit(const dsl::CustomConst *) override;

  void visit(const SeriesFlow *) override;
  void visit(const IfFlow *) override;
  void visit(const WhileFlow *) override;
  void visit(const ForFlow *) override;
  void visit(const ImperativeForFlow *) override;
  void visit(const TryCatchFlow *) override;
  void visit(const PipelineFlow *) override;
  void visit(const dsl::CustomFlow *) override;

  void visit(const AssignInstr *) override;
  void visit(const ExtractInstr *) override;
  void visit(const InsertInstr *) override;
  void visit(const CallInstr *) override;
  void visit(const StackAllocInstr *) override;
  void visit(const YieldInInstr *) override;
  void visit(const TernaryInstr *) override;
  void visit(const BreakInstr *) override;
  void visit(const ContinueInstr *) override;
  void visit(const ReturnInstr *) override;
  void visit(const YieldInstr *) override;
  void visit(const AwaitInstr *) override;
  void visit(const ThrowInstr *) override;
  void visit(const FlowInstr *) override;
  void visit(const dsl::CustomInstr *) override;
};

} // namespace ir
} // namespace codon

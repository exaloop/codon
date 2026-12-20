// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/typecheck/ctx.h"
#include "codon/parser/visitors/visitor.h"

namespace codon::ast {

/**
 * Visitor that infers expression types and performs type-guided transformations.
 *
 * -> Note: this stage *modifies* the provided AST. Clone it before simplification
 *    if you need it intact.
 */
class TypecheckVisitor : public ReplacingCallbackASTVisitor {
  /// Shared simplification context.
  std::shared_ptr<TypeContext> ctx;
  /// Statements to prepend before the current statement.
  std::shared_ptr<std::vector<Stmt *>> prependStmts = nullptr;
  SuiteStmt *preamble = nullptr;

  /// Each new expression is stored here (as @c visit does not return anything) and
  /// later returned by a @c transform call.
  Expr *resultExpr = nullptr;
  /// Each new statement is stored here (as @c visit does not return anything) and
  /// later returned by a @c transform call.
  Stmt *resultStmt = nullptr;

public:
  // static Stmt * apply(Cache *cache, const Stmt * &stmts);
  static Stmt *
  apply(Cache *cache, Stmt *node, const std::string &file,
        const std::unordered_map<std::string, std::string> &defines = {},
        const std::unordered_map<std::string, std::string> &earlyDefines = {},
        bool barebones = false);
  static Stmt *apply(const std::shared_ptr<TypeContext> &cache, Stmt *node,
                     const std::string &file = "<internal>",
                     bool sweepForceRealize = true);

private:
  static void loadStdLibrary(Cache *, SuiteStmt *,
                             const std::unordered_map<std::string, std::string> &,
                             bool);

public:
  explicit TypecheckVisitor(
      std::shared_ptr<TypeContext> ctx, SuiteStmt *preamble = nullptr,
      const std::shared_ptr<std::vector<Stmt *>> &stmts = nullptr);

public: // Convenience transformators
  Expr *transform(Expr *e) override;
  Expr *transform(Expr *expr, bool allowTypes);
  Stmt *transform(Stmt *s) override;
  Expr *transformType(Expr *expr, bool simple = false);

  static std::optional<bool> evalStaticTrue(types::Type *t);

private:
  void defaultVisit(Expr *e) override;
  void defaultVisit(Stmt *s) override;

private: // Node typechecking rules
  /* Basic type expressions (basic.cpp) */
  void visit(NoneExpr *) override;
  void visit(BoolExpr *) override;
  void visit(IntExpr *) override;
  Expr *transformInt(IntExpr *);
  void visit(FloatExpr *) override;
  Expr *transformFloat(FloatExpr *);
  void visit(StringExpr *) override;

  /* Identifier access expressions (access.cpp) */
  void visit(IdExpr *) override;
  void checkCapture(const TypeContext::Item &) const;
  void visit(DotExpr *) override;
  std::pair<size_t, TypeContext::Item> getImport(const std::vector<std::string> &);
  std::pair<Expr *, bool> getAttr(Expr *, const std::string &, types::Type * = nullptr,
                                  CallExpr * = nullptr);
  std::pair<Expr *, bool> getClassMember(Expr *, const std::string &,
                                         types::Type * = nullptr);
  types::FuncType *getDispatch(const std::string &);

  /* Collection and comprehension expressions (collections.cpp) */
  void visit(TupleExpr *) override;
  void visit(ListExpr *) override;
  void visit(SetExpr *) override;
  void visit(DictExpr *) override;
  Expr *prepareDictLiteral(Expr *, bool = false);
  Expr *transformFixedDict(const std::vector<Expr *> &);
  Expr *transformComprehension(const std::string &, const std::string &,
                               std::vector<Expr *> &, types::Type * = nullptr);
  void visit(GeneratorExpr *) override;

  /* Conditional expression and statements (cond.cpp) */
  void visit(RangeExpr *) override;
  void visit(IfExpr *) override;
  void visit(IfStmt *) override;
  void visit(MatchStmt *) override;
  Stmt *transformPattern(Expr *, Expr *, Stmt *);

  /* Operators (op.cpp) */
  void visit(UnaryExpr *) override;
  Expr *evaluateStaticUnary(const UnaryExpr *);
  void visit(BinaryExpr *) override;
  Expr *evaluateStaticBinary(const BinaryExpr *);
  Expr *transformBinarySimple(const BinaryExpr *);
  Expr *transformBinaryIs(const BinaryExpr *);
  std::pair<std::string, std::string> getMagic(const std::string &) const;
  Expr *transformBinaryInplaceMagic(BinaryExpr *, bool);
  Expr *transformBinaryMagic(const BinaryExpr *);
  void visit(ChainBinaryExpr *) override;
  void visit(PipeExpr *) override;
  void visit(IndexExpr *) override;
  std::pair<bool, Expr *> transformStaticTupleIndex(types::ClassType *, Expr *, Expr *);
  int64_t translateIndex(int64_t, int64_t, bool = false) const;
  int64_t sliceAdjustIndices(int64_t, int64_t *, int64_t *, int64_t) const;
  void visit(InstantiateExpr *) override;
  void visit(SliceExpr *) override;

  /* Calls (call.cpp) */
  void visit(PrintStmt *) override;
  /// Holds partial call information for a CallExpr.
  struct PartialCallData {
    std::vector<std::pair<int, Expr *>> emptyExpansions; // unpacking side effects
    bool isPartial = false;                              // true if the call is partial
    std::string var;                         // set if calling a partial type itself
    std::string known;                       // mask of known arguments
    Expr *args = nullptr, *kwArgs = nullptr; // partial *args/**kwargs expressions
  };
  void visit(StarExpr *) override;
  void visit(KeywordStarExpr *) override;
  void visit(EllipsisExpr *) override;
  void visit(CallExpr *) override;
  static void validateCall(CallExpr *expr);
  bool transformCallArgs(CallExpr *, PartialCallData &);
  Expr *extractCallArg(Expr *);
  Expr *transformOptionalCall(CallExpr *, types::ClassType *);
  std::pair<std::shared_ptr<types::FuncType>, Expr *> getCalleeFn(CallExpr *,
                                                                  PartialCallData &);
  Expr *callReorderArguments(types::FuncType *, CallExpr *, PartialCallData &);
  Expr *emitEmptyExpansionPreamble(CallExpr *, const PartialCallData &);
  Expr *packStarArguments(const std::vector<Expr *> &, bool literalTuple);
  void unifyCallGenerics(types::FuncType *, const std::vector<Expr *> &, bool partial);
  bool typecheckCallArgs(types::FuncType *, std::vector<CallArg> &,
                         const PartialCallData &);
  std::pair<bool, Expr *> transformSpecialCall(CallExpr *);
  std::vector<types::TypePtr> getMRO(types::ClassType *);
  bool isSubtypeMRO(types::ClassType *sub, types::Type *base);
  static bool canUnify(types::Type *a, types::Type *b);

  /* Assignments (assign.cpp) */
  void visit(AssignExpr *) override;
  void visit(AssignStmt *) override;
  Stmt *unpackAssignment(Expr *lhs, Expr *rhs, bool isLoopTarget = false);
  Stmt *transformUpdate(AssignStmt *);
  Stmt *transformAssignment(AssignStmt *, bool = false);
  void visit(DelStmt *) override;
  void visit(AssignMemberStmt *) override;
  std::pair<bool, Stmt *> transformInplaceUpdate(AssignStmt *);

  /* Imports (import.cpp) */
  void visit(ImportStmt *) override;
  Stmt *transformSpecialImport(const ImportStmt *);
  std::vector<std::string> getImportPath(Expr *, size_t = 0) const;
  Stmt *transformCImport(const std::string &, const std::vector<Param> &, Expr *,
                         const std::string &);
  Stmt *transformCVarImport(const std::string &, Expr *, const std::string &);
  Stmt *transformCDLLImport(Expr *, const std::string &, const std::vector<Param> &,
                            Expr *, const std::string &, bool);
  Stmt *transformPythonImport(Expr *, const std::vector<Param> &, Expr *,
                              const std::string &);
  Stmt *transformNewImport(const ImportFile &);

  /* Loops (loops.cpp) */
  void visit(BreakStmt *) override;
  void visit(ContinueStmt *) override;
  void visit(WhileStmt *) override;
  void visit(ForStmt *) override;
  Expr *transformForDecorator(Expr *);
  std::pair<bool, Stmt *> transformStaticForLoop(const ForStmt *);

  /* Errors and exceptions (error.cpp) */
  void visit(AssertStmt *) override;
  void visit(TryStmt *) override;
  void visit(ThrowStmt *) override;
  void visit(WithStmt *) override;

  /* Functions (function.cpp) */
  void visit(YieldExpr *) override;
  void visit(AwaitExpr *) override;
  void visit(ReturnStmt *) override;
  void visit(YieldStmt *) override;
  void visit(YieldFromStmt *) override;
  void visit(LambdaExpr *) override;
  void visit(GlobalStmt *) override;
  void visit(FunctionStmt *) override;
  bool parseFunctionDecorators(FunctionStmt *);
  void resolveFunctionCaptures(FunctionStmt *, const std::string &, bool);
  Expr *handleDefaultArgument(FunctionStmt *, const Param &, const std::string &, bool,
                              bool);
  Stmt *wrapDecoratedFunction(FunctionStmt *, FunctionStmt *, const std::string &, bool,
                              std::vector<Param>, Expr *);
  Stmt *transformPythonDefinition(const std::string &, const std::vector<Param> &,
                                  Expr *, Stmt *);
  Stmt *transformLLVMDefinition(Stmt *);
  std::tuple<bool, std::string, std::string> getDecorator(Expr *);
  std::shared_ptr<types::ClassType> getFuncTypeBase(size_t);
  std::string
  uniqueFunctionSignature(const FunctionStmt *stmt, const std::string &rootName,
                          const std::vector<Param> &args,
                          const std::vector<types::ClassType::Generic> &explicits,
                          types::ClassType *baseType) const;

private:
  /* Classes (class.cpp) */
  void visit(ClassStmt *) override;
  void bindClassGenerics(ClassStmt *, types::ClassType *, std::vector<Param> &,
                         const std::vector<Param> &, bool);
  void collectClassFields(ClassStmt *, Cache::Class &, const std::string &,
                          std::vector<Param> &, const std::vector<Param> &,
                          std::vector<Stmt *> &);
  void populateClassMemberTypes(Cache::Class &, const std::string &,
                                const std::vector<Param> &);
  void generateClassMethods(ClassStmt *, const std::string &, Expr *,
                            const std::vector<Param> &, std::vector<Stmt *> &);
  TypeContext::Item preregisterClasses(Stmt *,
                                       std::vector<Param> *localParams = nullptr);
  std::vector<std::shared_ptr<types::ClassType>>
  parseBaseClasses(std::vector<Expr *> &, std::vector<Param> &, const Stmt *,
                   const std::string &, types::ClassType *);
  bool autoDeduceMembers(ClassStmt *, Cache::Class &);
  /// Diagnose fields not initialized on every modeled normal constructor exit.
  void checkFieldInitialization(types::FuncType *, FunctionStmt *);
  std::vector<Stmt *> prepareEnum(ClassStmt *, types::ClassType *,
                                  std::vector<Stmt *> &);
  bool isEnum(types::ClassType *) const;
  static std::vector<Stmt *> getClassMethods(Stmt *s);
  void transformNestedClasses(const ClassStmt *, std::vector<Stmt *> &,
                              std::vector<Stmt *> &, std::vector<Stmt *> &);
  Stmt *codegenMagic(const std::string &, Expr *, const std::vector<Param> &, bool);
  int generateKwId(const std::vector<std::string> & = {}) const;

public:
  types::ClassType *generateTuple(size_t n, bool = true);

private:
  /* The rest (typecheck.cpp) */
  void visit(SuiteStmt *) override;
  void visit(ExprStmt *) override;
  void visit(StmtExpr *) override;
  void visit(CommentStmt *stmt) override;
  void visit(CustomStmt *) override;
  void visit(DirectiveStmt *) override;

public:
  /* Type inference (infer.cpp) */
  types::Type *unify(types::Type *a, types::Type *b) const;
  types::Type *unify(types::Type *a, types::TypePtr &&b) { return unify(a, b.get()); }
  types::Type *realize(types::Type *);
  types::TypePtr &&realize(types::TypePtr &&t) {
    realize(t.get());
    return std::move(t);
  }

private:
  types::Type *realizeExprType(types::Type *type);
  Stmt *inferTypes(Stmt *, bool sweepForceRealize = false);
  types::TypePtr joinNullableTypes(types::Type *, types::Type *);
  types::Type *realizeFunc(types::FuncType *, bool = false);
  types::Type *realizeType(types::ClassType *);
  SuiteStmt *generateSpecialAst(types::FuncType *);
  codon::ir::Type *makeIRType(types::ClassType *);
  codon::ir::Func *
  makeIRFunction(const std::shared_ptr<Cache::Function::FunctionRealization> &);

private:
  types::FuncType *findBestMethod(types::ClassType *typ, const std::string &member,
                                  const std::vector<types::Type *> &args);
  types::FuncType *findBestMethod(types::ClassType *typ, const std::string &member,
                                  const std::vector<Expr *> &args);
  types::FuncType *
  findBestMethod(types::ClassType *typ, const std::string &member,
                 const std::vector<std::pair<std::string, types::Type *>> &args);
  int canCall(types::FuncType *, const std::vector<CallArg> &,
              types::ClassType * = nullptr, std::vector<bool> * = nullptr,
              types::Type::Unification * = nullptr, bool = false,
              std::vector<bool> * = nullptr);
  int matchCallable(types::Type *, const std::vector<CallArg> &,
                    types::Type * = nullptr, types::Type::Unification * = nullptr,
                    types::ClassType * = nullptr, std::vector<bool> * = nullptr);
  int matchCallableImpl(types::Type *, const std::vector<CallArg> &, types::Type *,
                        types::Type::Unification *, types::ClassType *,
                        std::vector<bool> *, bool, std::vector<bool> * = nullptr);
  std::vector<types::Type *> getPartialArgTypes(types::FuncType *,
                                                types::ClassType *) const;
  Expr *getCallDefault(const Param &);
  types::Type *getCallArgType(types::FuncType *, size_t, size_t, types::Type *);
  std::vector<types::FuncType *> findMatchingMethods(
      types::ClassType *typ, const std::vector<types::FuncType *> &methods,
      const std::vector<CallArg> &args, types::ClassType *part = nullptr);
  struct RecordField {
    std::string name;
    std::vector<std::string> path;
  };
  bool isLiteralTupleParam(const Param &parameter) const;
  types::TypePtr makeLiteralTupleType(const std::vector<types::Type *> &elements,
                                      types::ClassType *storage = nullptr);
  types::TypePtr getTupleStorageType(types::ClassType *tuple) const;
  Expr *castTupleRepresentation(Expr *value, types::Type *target);
  std::vector<RecordField> getRecordFields(types::ClassType *) const;
  Expr *getRecordField(Expr *, const RecordField &);
  std::vector<std::pair<std::string, Expr *>> extractRecord(Expr *);
  std::vector<types::TypePtr> getClassFieldTypes(types::ClassType *);
  static std::vector<std::pair<size_t, Expr *>> findEllipsis(Expr *);

public:
  void prepareVTables();
  bool wrapExpr(Expr **expr, types::Type *expectedType,
                types::FuncType *callee = nullptr, bool allowUnwrap = true);
  std::tuple<bool, types::TypePtr, std::function<Expr *(Expr *)>>
  canWrapExpr(types::Type *exprType, types::Type *expectedType,
              types::FuncType *callee = nullptr, bool allowUnwrap = true,
              bool isEllipsis = false);
  std::tuple<bool, types::TypePtr, std::function<Expr *(Expr *)>>
  canWrapCallable(types::ClassType *exprClass, types::ClassType *expectedClass,
                  types::Type *expectedType);
  bool isSafeCovariantWidening(types::ClassType *src, types::ClassType *dst) const;
  std::pair<types::TypePtr, std::function<Expr *(Expr *)>>
  canWrapOptionalCovariance(types::ClassType *exprClass,
                            types::ClassType *expectedClass, types::FuncType *callee);
  std::pair<types::TypePtr, std::function<Expr *(Expr *)>>
  canWrapTupleCovariance(types::ClassType *exprClass, types::ClassType *expectedClass,
                         types::FuncType *callee);
  std::vector<Cache::Class::ClassField> getClassFields(types::ClassType *) const;
  types::TypePtr instantiateClassField(const Cache::Class::ClassField &,
                                       types::ClassType *);
  Expr *generatePartialCall(const std::string &, types::FuncType *, Expr * = nullptr,
                            Expr * = nullptr);
  size_t getVirtualCallId(const CallExpr *expr) const;

  friend struct Cache;
  friend struct TypeContext;
  friend class TranslateVisitor;
  friend class types::CallableTrait;
  friend class types::UnionType;

private: // Helpers
  /// Returns a stable value-adapter ID from the shared virtual-method ID registry.
  /// @param method the adapter name, kept in a separate internal key namespace
  /// @return the existing or newly allocated nonzero method ID
  size_t valueMethodId(const std::string &method);

  std::shared_ptr<std::vector<std::pair<std::string, types::Type *>>>
  unpackTupleTypes(const Expr *);
  std::tuple<bool, bool, Stmt *, std::vector<ASTNode *>>
  transformStaticLoopCall(Expr *, Expr *, const std::function<ASTNode *(Stmt *)> &,
                          bool = false);

public:
  template <typename Tn, typename... Ts> Tn *N(Ts &&...args) {
    Tn *t = ctx->cache->N<Tn>(std::forward<Ts>(args)...);
    t->setSrcInfo(getSrcInfo());
    if (cast<Stmt>(t) && getTime())
      t->setAttribute(Attr::ExprTime, getTime());
    return t;
  }
  template <typename Tn, typename... Ts> Tn *NC(Ts &&...args) {
    Tn *t = ctx->cache->N<Tn>(std::forward<Ts>(args)...);
    return t;
  }

private:
  template <typename... Ts> void log(const std::string &prefix, Ts &&...args) {
    fmt::print(codon::getLogger().log, fmt::runtime("[{}] [{}${}]: " + prefix + "\n"),
               ctx->getSrcInfo(), ctx->getBaseName(), ctx->getBase()->iteration,
               std::forward<Ts>(args)...);
  }
  template <typename... Ts>
  void logfile(const std::string &file, const std::string &prefix, Ts &&...args) {
    if (in(ctx->getSrcInfo().file, file))
      fmt::print(codon::getLogger().log, fmt::runtime("[{}] [{}${}]: " + prefix + "\n"),
                 ctx->getSrcInfo(), ctx->getBaseName(), ctx->getBase()->iteration,
                 std::forward<Ts>(args)...);
  }

public:
  types::Type *extractType(types::Type *t) const;
  types::Type *extractType(Expr *e) const;
  types::Type *extractType(const std::string &) const;
  types::ClassType *extractClassType(Expr *e) const;
  types::ClassType *extractClassType(types::Type *t) const;
  types::ClassType *extractClassType(const std::string &s) const;
  static bool isUnbound(types::Type *t);
  static bool isUnbound(const Expr *e);
  bool hasOverloads(const std::string &root) const;
  std::vector<std::string> getOverloads(const std::string &root) const;
  std::string getUnmangledName(const std::string &s) const;
  const std::string &getUnmangledNameRef(const std::string &s) const;
  std::string getUserFacingName(const std::string &s) const;
  Cache::Class *getClass(const std::string &t) const;
  Cache::Class *getClass(types::Type *t) const;
  Cache::Function *getFunction(const std::string &n) const;
  Cache::Function *getFunction(types::Type *t) const;
  Cache::Class::ClassRealization *getClassRealization(types::Type *t) const;
  std::string getRootName(const types::FuncType *t) const;
  static bool isTypeExpr(const Expr *e);
  static bool isFunctionExpr(const Expr *e, const std::string & = "");
  Cache::Module *getImport(const std::string &s) const;
  static bool isDispatch(const std::string &s);
  static bool isDispatch(const FunctionStmt *ast);
  static bool isDispatch(types::Type *f);
  size_t registerVirtualCall(const std::shared_ptr<types::FuncType> &,
                             types::ClassType *receiver);
  bool isHeterogenous(types::Type *);
  llvm::SmallVector<std::string_view, 8> addClassGenerics(types::ClassType *typ,
                                                          bool func = false,
                                                          bool onlyMangled = false,
                                                          bool instantiate = false);
  template <typename F>
  auto withClassGenerics(types::ClassType *typ, F fn, bool func = false,
                         bool onlyMangled = false, bool instantiate = false) {
    ctx->addBlock();
    auto added = addClassGenerics(typ, func, onlyMangled, instantiate);
    auto t = fn();
    // do not remove stuff that was added in the meantime, potentially by AssignExpr
    std::vector<std::pair<std::string, std::shared_ptr<TypecheckItem>>> addLater;
    for (auto &i : ctx->getBlock())
      if (std::find(added.begin(), added.end(), std::string_view(i)) == added.end()) {
        addLater.emplace_back(i, ctx->forceFind(i));
      }
    ctx->popBlock();
    for (auto &[n, v] : addLater)
      ctx->add(n, v);
    return t;
  }
  types::TypePtr instantiateTypeVar(types::Type *t);
  void registerGlobal(const std::string &s) const;
  types::ClassType *getStdLibType(const std::string &type) const;
  std::shared_ptr<types::ClassType> getMetaclassType() const;
  static bool isMetaclassType(types::Type *type);
  types::Type *extractClassGeneric(types::Type *t, size_t idx = 0) const;
  types::Type *extractFuncGeneric(types::Type *t, size_t idx = 0) const;
  types::Type *extractFuncArgType(types::Type *t, size_t idx = 0) const;
  std::string getClassMethod(types::Type *typ, const std::string &member) const;
  std::string getTemporaryVar(const std::string &s) const;
  static bool isImportFn(const std::string &s);
  int64_t getTime() const;
  types::Type *getUnderlyingStaticType(types::Type *t) const;
  types::TypePtr getSelfType(types::Type *t) const;

  int64_t getIntLiteral(types::Type *t, size_t pos = 0) const;
  bool getBoolLiteral(types::Type *t, size_t pos = 0) const;
  std::string getStrLiteral(types::Type *t, size_t pos = 0) const;
  Expr *getParamType(types::Type *t);
  static bool hasSideEffect(Expr *);
  static Expr *getHeadExpr(Expr *e);

  Expr *transformNamedTuple(CallExpr *);
  Expr *transformFunctoolsPartial(CallExpr *);
  Expr *transformSuperF(CallExpr *);
  Expr *transformSuper();
  Expr *transformPtr(CallExpr *);
  Expr *transformArray(CallExpr *);
  Expr *expandClassInfoOr(const std::string &fnName, Expr *srcObj,
                          const std::vector<Expr *> &targets);
  Expr *transformIsInstance(CallExpr *, bool allowDynamic = true);
  Expr *transformIsSubclass(CallExpr *);
  Expr *transformStaticLen(CallExpr *);
  Expr *transformHasAttr(CallExpr *, bool = false);
  Expr *transformGetAttr(CallExpr *);
  Expr *transformSetAttr(CallExpr *);
  Expr *transformCompileError(CallExpr *) const;
  Expr *transformTupleFn(CallExpr *);
  Expr *transformTypeFn(CallExpr *);
  Expr *transformRealizedFn(CallExpr *);
  Expr *transformStaticPrintFn(CallExpr *) const;
  Expr *transformHasRttiFn(const CallExpr *);
  Expr *transformStaticFnCanCall(CallExpr *);
  Expr *transformStaticFnArgHasType(CallExpr *);
  Expr *transformStaticFnArgGetType(CallExpr *);
  Expr *transformStaticFnArgs(CallExpr *);
  Expr *transformStaticFnArgKind(CallExpr *);
  Expr *transformStaticFnHasDefault(CallExpr *);
  Expr *transformStaticFnGetDefault(CallExpr *);
  Expr *transformStaticFnWrapCallArgs(CallExpr *);
  Expr *transformStaticVars(CallExpr *);
  Expr *transformStaticChildren(CallExpr *);
  Expr *transformStaticTupleType(const CallExpr *);
  Expr *transformStaticFormat(CallExpr *);
  Expr *transformStaticIntToStr(CallExpr *);
  Expr *transformStaticPlatform(CallExpr *);
  SuiteStmt *generateFunctionCallInternalAST(types::FuncType *);
  Expr *makeUnionTagCheck(Expr *unionExpr, size_t tag);
  Expr *makeUnionGetData(Expr *unionExpr, types::Type *memberType);
  Expr *makeUnionTypeExpr(const std::map<std::string, types::Type *> &members);
  std::vector<std::pair<std::string, types::Type *>>
  unpackFixedDictArgs(types::Type *tupleType, types::Type *fixedDictType) const;
  SuiteStmt *generateUnionNewAST(const types::FuncType *);
  SuiteStmt *generateUnionDispatchAST(types::FuncType *);
  SuiteStmt *generateUnionIteratorAST(types::FuncType *);
  SuiteStmt *generateUnionBinaryAST(types::FuncType *);
  SuiteStmt *generateNamedKeysAST(types::FuncType *);
  SuiteStmt *generateTupleMulAST(types::FuncType *);
  SuiteStmt *generateTypeInfoInitAST(types::FuncType *);
  SuiteStmt *generateSuperDispatchAST(types::FuncType *);
  std::vector<Stmt *> populateStaticTupleLoop(Expr *, const std::vector<std::string> &);
  std::vector<Stmt *> populateSimpleStaticRangeLoop(Expr *,
                                                    const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticRangeLoop(Expr *, const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticFnOverloadsLoop(Expr *,
                                                    const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticEnumerateLoop(Expr *,
                                                  const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticVarsLoop(Expr *, const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticMethodsLoop(Expr *,
                                                const std::vector<std::string> &);
  std::vector<Stmt *> populateStaticVarTypesLoop(Expr *,
                                                 const std::vector<std::string> &);
  std::vector<Stmt *>
  populateStaticHeterogenousTupleLoop(Expr *, const std::vector<std::string> &);
  ParserErrors findTypecheckErrors(Stmt *n) const;

public:
  /// Create an unbound type with the provided typechecking level.
  std::shared_ptr<types::LinkType> instantiateUnbound(const SrcInfo &info,
                                                      int level) const;
  std::shared_ptr<types::LinkType> instantiateUnbound(const SrcInfo &info) const;
  std::shared_ptr<types::LinkType> instantiateUnbound() const;

  /// Call `type->instantiate`.
  /// Prepare the generic instantiation table with the given a generic parameter.
  /// Example: when instantiating List[T].foo, generics=List[int].foo will ensure that
  ///          T=int.
  types::TypePtr instantiateType(const SrcInfo &info, types::Type *type,
                                 types::ClassType *generics = nullptr) const;
  types::TypePtr instantiateType(const SrcInfo &info, types::Type *root,
                                 const std::vector<types::Type *> &generics) const;
  template <typename T>
  std::shared_ptr<T> instantiateType(T *type, types::ClassType *generics = nullptr) {
    return std::static_pointer_cast<T>(
        instantiateType(getSrcInfo(), std::move(type), generics));
  }
  template <typename T>
  std::shared_ptr<T> instantiateType(T *root,
                                     const std::vector<types::Type *> &generics) {
    return std::static_pointer_cast<T>(
        instantiateType(getSrcInfo(), std::move(root), generics));
  }
  std::shared_ptr<types::IntStaticType> instantiateStatic(int64_t i) const {
    return std::make_shared<types::IntStaticType>(ctx->cache, i);
  }
  std::shared_ptr<types::StrStaticType> instantiateStatic(const std::string &s) const {
    return std::make_shared<types::StrStaticType>(ctx->cache, s);
  }
  std::shared_ptr<types::BoolStaticType> instantiateStatic(bool i) const {
    return std::make_shared<types::BoolStaticType>(ctx->cache, i);
  }

  /// Returns the list of generic methods that correspond to typeName.method.
  std::vector<types::FuncType *> findMethod(types::ClassType *type,
                                            const std::string &method);
  /// Returns the generic type of typeName.member, if it exists (nullptr otherwise).
  /// Special cases: __elemsize__ and __atomic__.
  Cache::Class::ClassField *findMember(types::ClassType *, const std::string &) const;

  using CallArgSlots = llvm::SmallVector<llvm::SmallVector<int, 1>, 8>;
  using ReorderDoneFn = std::function<int(int, int, const CallArgSlots &, bool)>;
  using ReorderErrorFn = std::function<int(error::Error, const SrcInfo &, std::string)>;
  /// Reorders a given vector or named arguments (consisting of names and the
  /// corresponding types) according to the signature of a given function.
  /// Returns the reordered vector and an associated reordering score (missing
  /// default arguments' score is half of the present arguments).
  /// Score is -1 if the given arguments cannot be reordered.
  /// @param known Bitmask that indicated if an argument is already provided
  ///              (partial function) or not.
  int reorderNamedArgs(const types::FuncType *func, const std::vector<CallArg> &args,
                       const ReorderDoneFn &onDone, const ReorderErrorFn &onError,
                       const std::string &known = "") const;
  void prepareCallLayout(FunctionStmt *ast) const;
  bool acceptsCallShape(const types::FuncType *func,
                        const std::vector<CallArg> &args) const;

  static types::FuncType *extractFunction(types::Type *t);

  void validatePythonExportOverloads(const std::vector<std::string> &overloads,
                                     types::ClassType *parentClass = nullptr);
  ir::PyType cythonizeClass(const std::string &name);
  ir::PyType cythonizeIterator(const std::string &name);
  ir::PyFunction cythonizeFunction(const std::string &name);
  ir::Func *realizeIRFunc(types::FuncType *fn,
                          const std::vector<types::TypePtr> &generics = {});

  struct NarrowingScope {
    TypeContext *ctx;
    TypeContext::NarrowingMap base;
    TypeContext::NarrowingMap *outerUndo;
    TypeContext::StmtNarrowingEffect *outerEffect;
    bool committed = false;

    explicit NarrowingScope(TypeContext *ctx)
        : ctx(ctx), base(ctx->state.narrowings),
          outerUndo(std::exchange(ctx->state.guardUndo, nullptr)),
          outerEffect(ctx->state.activeStmtEffect) {
      ctx->state.activeStmtEffect = nullptr;
    }
    ~NarrowingScope() {
      ctx->state.guardUndo = outerUndo;
      if (!committed) {
        ctx->state.narrowings = std::move(base);
        ctx->state.activeStmtEffect = outerEffect;
      }
    }
    void enter(const TypeContext::NarrowingMap &start,
               const TypeContext::NarrowingMap *facts = nullptr) {
      ctx->state.narrowings = start;
      if (facts)
        for (const auto &[p, f] : *facts)
          ctx->state.narrowings[p] = f;
    }
    void enter(const TypeContext::NarrowingMap *facts = nullptr) { enter(base, facts); }
    TypeContext::NarrowingMap leave() { return std::move(ctx->state.narrowings); }
    void commit(TypeContext::NarrowingMap result, const Stmt *stmtForEffect = nullptr);
  };

  std::optional<TypeContext::NarrowingPath>
  extractNarrowingPath(Expr *e, bool *immutableOut = nullptr) const;
  TypeContext::ConditionFacts extractConditionFacts(Expr *e);
  void setConditionFacts(const Expr *cond, Expr *subject, types::Type *onTrue,
                         types::Type *onFalse = nullptr);
  static void intersectNarrowings(TypeContext::NarrowingMap &acc,
                                  const TypeContext::NarrowingMap &branch);
  static TypeContext::NarrowingMap
  mergeBranchNarrowings(const TypeContext::NarrowingMap &base,
                        const TypeContext::NarrowingMap &branchA, bool exitsA,
                        const TypeContext::NarrowingMap &branchB, bool exitsB);
  static TypeContext::StmtNarrowingEffect
  diffNarrowings(const TypeContext::NarrowingMap &before,
                 const TypeContext::NarrowingMap &after, bool trackAdded = false);
  static TypeContext::ConditionFacts
  combineLogicalConditionFacts(bool isAnd, const TypeContext::ConditionFacts &lf,
                               const TypeContext::ConditionFacts &rf,
                               const TypeContext::NarrowingMap &afterRhs);
  Expr *applyNarrowingRead(Expr *e, const TypeContext::NarrowingPath &path);
  void applyNarrowingFacts(const TypeContext::NarrowingMap &facts);
  void killNarrowingPath(const TypeContext::NarrowingPath &path);
  void killNarrowingField(const std::string &field);
  void downgradeNarrowingsOnCall();
  void applyStmtEffect(const TypeContext::StmtNarrowingEffect &eff);
  static Expr *peelNarrowingRead(Expr *e);
  static bool isNarrowingExtractor(const std::string &fnName, bool includeRTTI = true);
  static bool isNarrowingCheck(const std::string &fnName, bool includeRTTI = true);
  static bool isPureNarrowingCall(const types::FuncType *fn);
  static bool stmtAlwaysExits(const Stmt *s);
  void killLoopMutations(const Stmt *loop);
};

} // namespace codon::ast

// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <map>
#include <string>
#include <tuple>

#include "codon/cir/attribute.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/cache.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/visitors/format/format.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"
using namespace codon::error;

namespace codon::ast {

using namespace types;
using namespace matcher;

namespace {
/// Initialization facts for the tracked receiver on a modeled control-flow path.
struct InitializedFields {
  /// Fields assigned on every reachable path merged into this state.
  std::set<std::string> fields;
  /// Local names known to refer to the receiver, including supported wrappers.
  std::set<std::string> aliases;
  /// Whether execution can continue along the current path.
  bool reachable = true;

  /// Keep only facts shared by continuing paths; terminated paths impose no facts.
  void intersect(const InitializedFields &other) {
    if (!other.reachable)
      return;
    if (!reachable) {
      *this = other;
      return;
    }
    std::erase_if(fields,
                  [&](const auto &field) { return !other.fields.count(field); });
    std::erase_if(aliases,
                  [&](const auto &alias) { return !other.aliases.count(alias); });
  }
};

class ReboundLocalsVisitor : public CallbackASTVisitor<void, void> {
public:
  std::set<std::string> names;

  void transform(Expr *expr) override {
    if (expr)
      expr->accept(*this);
  }

  void transform(Stmt *stmt) override {
    if (stmt)
      stmt->accept(*this);
  }

  void visit(FunctionStmt *) override {}
  void visit(ClassStmt *) override {}

  void visit(AssignStmt *stmt) override {
    if (auto target = cast<IdExpr>(stmt->getLhs()))
      names.insert(target->getValue());
    CallbackASTVisitor<void, void>::visit(stmt);
  }

  void visit(ForStmt *stmt) override {
    if (auto target = cast<IdExpr>(stmt->getVar()))
      names.insert(target->getValue());
    CallbackASTVisitor<void, void>::visit(stmt);
  }

  void visit(ExceptStmt *stmt) override {
    names.insert(stmt->getVar());
    CallbackASTVisitor<void, void>::visit(stmt);
  }
};

/// Conservatively track constructor field writes in a realized, typed AST.
/// Follow known helper bodies so delegated initialization is not spuriously rejected;
/// this analysis emits diagnostics only and does not insert runtime field guards.
class FieldInitializationVisitor : public CallbackASTVisitor<void, void> {
  /// Provides specialized helper bodies after call resolution.
  Cache *cache;
  /// Concrete receiver realization used to resolve cooperative super() dispatch.
  Cache::Class::ClassRealization *receiver;
  /// Shared recursion guard keyed by helper body and tracked parameter position.
  std::set<std::pair<FunctionStmt *, size_t>> &active;
  /// Reuse completed summaries across shared helper paths. A recursion guard alone
  /// does not prevent exponential work when both branches call the same next helper.
  /// The parameter index distinguishes writes to different receivers in one helper.
  std::map<std::pair<FunctionStmt *, size_t>, InitializedFields> &summaries;
  /// Facts at the current point in the body being analyzed.
  InitializedFields state;
  enum class ExitKind { Return, Break, Continue };
  struct Exit {
    ExitKind kind;
    InitializedFields state;
  };
  /// Pending abrupt exits, intercepted by enclosing loops and finally blocks.
  std::vector<Exit> exits;
  /// Facts shared by potential exceptions in each enclosing protected region.
  std::vector<InitializedFields> exceptions;

  void recordException() {
    if (state.reachable && !exceptions.empty())
      exceptions.back().intersect(state);
  }

  void forgetReboundAliases(Stmt *stmt) {
    ReboundLocalsVisitor rebound;
    rebound.transform(stmt);
    for (const auto &name : rebound.names)
      state.aliases.erase(name);
  }

  void analyzeLoopBody(Stmt *body) {
    auto incoming = state;
    auto previousExits = exits.size();
    transform(body);
    std::vector<Exit> pending(exits.begin() + previousExits, exits.end());
    exits.resize(previousExits);
    state = incoming;
    for (const auto &exit : pending) {
      if (exit.kind == ExitKind::Break)
        state.intersect(exit.state);
      else if (exit.kind == ExitKind::Return)
        exits.push_back(exit);
    }
  }

  /// Recognize receiver aliases through known casts and lowered super() wrappers.
  /// Super.__getattr__ captures the receiver in a Partial's first bound argument;
  /// its dispatcher extracts Super._obj before calling the base implementation.
  bool isInstance(Expr *expr) const {
    auto identifier = cast<IdExpr>(expr);
    if (identifier)
      return state.aliases.count(identifier->getValue());
    if (auto member = cast<DotExpr>(expr)) {
      if (member->getMember() == "_obj" &&
          member->getExpr()->getType()->is(StdlibTypes::SuperType))
        return isInstance(member->getExpr());
      if (auto arguments = cast<DotExpr>(member->getExpr());
          arguments && member->getMember() == "item1" &&
          arguments->getMember() == "args" &&
          arguments->getExpr()->getType()->is(StdlibTypes::Partial))
        return isInstance(arguments->getExpr());
    }
    if (auto call = cast<CallExpr>(expr); call && !call->empty()) {
      auto type = call->getExpr()->getType();
      auto function = type ? type->getFunc() : nullptr;
      if (!function)
        return false;
      auto name = function->getFuncName();
      if (startswith(name, getMangledFunc("std.internal.types.rtti", "force_cast")) ||
          startswith(name, getMangledMethod("", StdlibTypes::Type, "_force_cast")) ||
          startswith(name, getMangledMethod("", StdlibTypes::SuperType, "__getattr__")))
        return isInstance(call->front().getExpr());
      if (startswith(name, getMangledMethod("", StdlibTypes::SuperType, "__new__")))
        for (const auto &argument : *call)
          if (isInstance(argument.getExpr()))
            return true;
    }
    return false;
  }

public:
  /// Share cached summaries and the recursion guard, but keep helper dataflow local.
  FieldInitializationVisitor(
      Cache *cache, Cache::Class::ClassRealization *receiver,
      std::set<std::pair<FunctionStmt *, size_t>> &active,
      std::map<std::pair<FunctionStmt *, size_t>, InitializedFields> &summaries)
      : cache(cache), receiver(receiver), active(active), summaries(summaries) {}

  /// Summarize normal exits with the receiver bound to an AST parameter index.
  /// Recursive re-entry contributes no new facts rather than assuming a write.
  /// Publish a summary only after merging all exits, never from a partial traversal.
  InitializedFields analyze(FunctionStmt *function, size_t argument) {
    if (function->isAsync() || function->hasAttribute(Attr::IsGenerator))
      return {};
    auto key = std::make_pair(function, argument);
    if (auto summary = summaries.find(key); summary != summaries.end())
      return summary->second;
    if (!active.insert(key).second)
      return state;
    state.aliases.insert((*function)[argument].getName());
    transform(function->getSuite());
    for (const auto &exit : exits)
      if (exit.kind == ExitKind::Return)
        state.intersect(exit.state);
    active.erase(key);
    summaries.emplace(key, state);
    return state;
  }

  /// Ignore expression effects on paths that have already terminated.
  void transform(Expr *expr) override {
    if (expr && state.reachable)
      expr->accept(*this);
  }

  /// Stop traversing statements after an abrupt control-flow transfer.
  void transform(Stmt *stmt) override {
    if (stmt && state.reachable)
      stmt->accept(*this);
  }

  /// Declaring a nested function does not execute its initialization helpers.
  void visit(FunctionStmt *) override {}
  /// Nested class bodies do not initialize the tracked receiver.
  void visit(ClassStmt *) override {}

  /// Track local receiver aliases, discarding them when reassigned to other values.
  void visit(AssignStmt *stmt) override {
    transform(stmt->getRhs());
    if (auto target = cast<IdExpr>(stmt->getLhs()); target && stmt->getRhs()) {
      if (isInstance(stmt->getRhs()))
        state.aliases.insert(target->getValue());
      else
        state.aliases.erase(target->getValue());
    }
  }

  /// Credit writes to the receiver only after evaluating their operands.
  void visit(AssignMemberStmt *stmt) override {
    transform(stmt->getLhs());
    transform(stmt->getRhs());
    if (isInstance(stmt->getLhs()))
      state.fields.insert(stmt->getMember());
  }

  /// Incorporate guaranteed writes from known helpers receiving the receiver.
  /// Typed calls omit generic arguments, so match only value parameters in the AST.
  void visit(CallExpr *expr) override {
    CallbackASTVisitor<void, void>::visit(expr);
    if (!state.reachable)
      return;
    recordException();
    auto type = expr->getExpr()->getType();
    auto function = type ? type->getFunc() : nullptr;
    if (!function)
      return;
    if (auto thunk = TypecheckVisitor(cache->typeCtx).getVirtualCallId(expr)) {
      if (expr->empty() || !isInstance(expr->front().getExpr()))
        return;
      auto target = in(receiver->vtable, thunk);
      if (!target)
        return;
      function = target->get();
    }
    auto cached = in(cache->functions, function->getFuncName());
    if (!cached)
      return;
    auto realization = in(cached->realizations, function->realizedName());
    if (!realization || !(*realization)->ast)
      return;
    auto body = (*realization)->ast;
    for (size_t parameter = 0, argument = 0; parameter < body->size(); ++parameter) {
      if (!(*body)[parameter].isValue())
        continue;
      if (argument >= expr->size())
        break;
      if (!isInstance((*expr)[argument++].getExpr()))
        continue;
      FieldInitializationVisitor helper(cache, receiver, active, summaries);
      auto initialized = helper.analyze(body, parameter);
      state.fields.insert(initialized.fields.begin(), initialized.fields.end());
      state.reachable &= initialized.reachable;
    }
  }

  /// Merge branch facts without requiring initialization on terminated paths.
  void visit(IfStmt *stmt) override {
    transform(stmt->getCond());
    auto incoming = state;
    transform(stmt->getIf());
    auto first = state;
    state = incoming;
    transform(stmt->getElse());
    state.intersect(first);
  }

  /// Conditional expressions may invoke different initialization helpers.
  void visit(IfExpr *expr) override {
    transform(expr->getCond());
    auto incoming = state;
    transform(expr->getIf());
    auto first = state;
    state = incoming;
    transform(expr->getElse());
    state.intersect(first);
  }

  /// Collect body returns without assuming that the loop executes an iteration.
  void visit(WhileStmt *stmt) override {
    forgetReboundAliases(stmt);
    transform(stmt->getCond());
    analyzeLoopBody(stmt->getSuite());
  }

  /// Collect body returns while allowing an empty iterable to skip all writes.
  void visit(ForStmt *stmt) override {
    transform(stmt->getIter());
    forgetReboundAliases(stmt);
    recordException();
    analyzeLoopBody(stmt->getSuite());
  }

  /// Exclude statements after a break from the current loop-body path.
  void visit(BreakStmt *) override {
    exits.push_back({ExitKind::Break, state});
    state.reachable = false;
  }
  /// Exclude statements after a continue from the current loop-body path.
  void visit(ContinueStmt *) override {
    exits.push_back({ExitKind::Continue, state});
    state.reachable = false;
  }

  /// Save normal-return facts, including writes performed by the return expression.
  void visit(ReturnStmt *stmt) override {
    transform(stmt->getExpr());
    if (state.reachable)
      exits.push_back({ExitKind::Return, state});
    state.reachable = false;
  }

  /// Exceptional exits do not require a fully initialized returned instance.
  void visit(ThrowStmt *stmt) override {
    transform(stmt->getExpr());
    recordException();
    state.reachable = false;
  }

  /// Merge exception-site facts and apply finally to every pending exit kind.
  void visit(TryStmt *stmt) override {
    auto previousExits = exits.size();
    exceptions.push_back({{}, {}, false});
    transform(stmt->getSuite());
    auto thrown = exceptions.back();
    exceptions.back() = {{}, {}, false};
    transform(stmt->getElse());
    auto normal = state;
    bool catchesAll = false;
    for (auto handler : *stmt) {
      state = thrown;
      state.aliases.erase(handler->getVar());
      transform(handler->getSuite());
      normal.intersect(state);
      if (!handler->getException() ||
          TypecheckVisitor(cache->typeCtx)
              .extractType(handler->getException()->getType())
              ->is(StdlibTypes::BaseException))
        catchesAll = true;
    }
    if (!catchesAll)
      exceptions.back().intersect(thrown);
    auto unhandled = exceptions.back();
    exceptions.pop_back();
    std::vector<Exit> pending(exits.begin() + previousExits, exits.end());
    exits.resize(previousExits);
    for (const auto &exit : pending) {
      state = exit.state;
      transform(stmt->getFinally());
      if (state.reachable)
        exits.push_back({exit.kind, state});
    }
    state = unhandled;
    transform(stmt->getFinally());
    recordException();
    state = normal;
    transform(stmt->getFinally());
  }
};
} // namespace

/// Reject fields not proven initialized at a realized __init__'s normal exits.
/// Tuple classes & internal classes are exempt.
void TypecheckVisitor::checkFieldInitialization(types::FuncType *type,
                                                FunctionStmt *function) {
  if (!type->getParentType() || getUnmangledName(type->getFuncName()) != "__init__" ||
      function->size() == 0)
    return;
  auto parent = type->getParentType()->getClass();
  if (parent->isTuple)
    return;
  auto cls = getClass(parent);
  if (!cls || !cls->ast || cls->ast->hasAttribute(Attr::Internal))
    return;
  std::set<std::pair<FunctionStmt *, size_t>> active;
  std::map<std::pair<FunctionStmt *, size_t>, InitializedFields> summaries;
  auto receiverType = extractFuncArgType(type)->getClass();
  FieldInitializationVisitor visitor(
      ctx->cache, getClassRealization(receiverType ? receiverType : parent), active,
      summaries);
  auto initialized = visitor.analyze(function, 0);
  if (!initialized.reachable)
    return;
  for (const auto &field : getClassFields(parent)) {
    if (!initialized.fields.count(field.name)) {
      E(Error::CUSTOM, function,
        "field '{}.{}' may be uninitialized when __init__ returns",
        getUnmangledName(parent->name), field.name);
    }
  }
}

/// Register class types and explicit generic parameters, without checking their bodies.
TypeContext::Item
TypecheckVisitor::preregisterClasses(Stmt *stmt, std::vector<Param> *localParams) {
  auto preregister = [&](ClassStmt *cls, const std::string &qualifiedName,
                         const std::string &parent, std::vector<Param> &args) {
    const bool internal = cls->hasAttribute(Attr::Internal);
    std::string name;
    if (parent.empty()) {
      name = ctx->generateCanonicalName(qualifiedName, !internal, internal);
    } else {
      // Keep source names for lookup, but distinguish identical names in other modules.
      name = parent + "." + qualifiedName.substr(qualifiedName.rfind('.') + 1);
      ctx->cache->reverseIdentifierLookup[name] = qualifiedName;
    }
    auto type = name == StdlibTypes::Union
                    ? std::make_shared<UnionType>(ctx->cache)
                    : std::make_shared<ClassType>(ctx->cache, name);
    if (cls->isRecord())
      type->isTuple = true;
    type->setSrcInfo(cls->getSrcInfo());
    auto item = std::make_shared<TypecheckItem>(
        name, "", ctx->getModule(),
        name == StdlibTypes::Type ? type : instantiateTypeVar(type.get()),
        ctx->state.blockLevel);
    item->setSrcInfo(cls->getSrcInfo());

    if (cls->hasAttribute(Attr::ClassDeduce) &&
        !autoDeduceMembers(cls, ctx->cache->classes[name]))
      cls->eraseAttribute(Attr::ClassDeduce);

    TypeContext::BaseGuard base(ctx.get(), name);
    ctx->getBase()->type = type;
    for (auto &arg : *cls) {
      if (!arg.isGeneric())
        continue;
      auto varName = ctx->generateCanonicalName(arg.getName());
      auto generic = instantiateUnbound();
      generic->genericName = varName;
      auto def =
          localParams ? transformType(clone(arg.getDefault())) : arg.getDefault();
      if (localParams && def)
        generic->defaultType = extractType(def)->shared_from_this();
      generic->staticKind = getStaticGeneric(arg.getType());
      type->generics.emplace_back(varName,
                                  generic->generalize(ctx->state.typecheckLevel),
                                  generic->id, generic->staticKind);
      if (generic->getStaticKind()) {
        ctx->addVar(arg.getName(), varName, generic)->generic = true;
      } else {
        // Bootstrap the type[T] wrapper from its own header before publishing it.
        auto wrapped = name == StdlibTypes::Type
                           ? instantiateType(type.get(), {generic.get()})
                           : instantiateTypeVar(generic.get());
        ctx->addType(arg.getName(), varName, wrapped)->generic = true;
      }
      args.emplace_back(varName, arg.getType(), def, arg.status);
    }
    for (const auto &arg : args)
      extractType(arg.name)->getLink()->kind = LinkType::Generic;
    return item;
  };

  if (localParams) {
    auto *cls = cast<ClassStmt>(stmt);
    return preregister(cls, cls->getName(),
                       ctx->inClass() ? ctx->getBaseName().str() : "", *localParams);
  }

  auto &headers = getImport(ctx->getModulePath())->classHeaders;
  std::unordered_set<std::string> names;
  auto scan = [&](auto &&self, Stmt *node, const std::string &prefix,
                  const std::string &parent) -> void {
    if (auto *suite = cast<SuiteStmt>(node)) {
      for (auto *child : *suite)
        self(self, child, prefix, parent);
      return;
    }
    auto *cls = cast<ClassStmt>(node);
    if (!cls || cls->hasAttribute(Attr::Extend))
      return;

    auto name = prefix + cls->getName();
    std::vector<Param> args;
    auto item = preregister(cls, name, parent, args);
    ctx->cache->classes[item->getName()].headerParams = std::move(args);
    headers.emplace(cls->getSrcInfo().id, item);
    ctx->cache->incompleteClasses.insert(item->getName());
    ctx->addAlwaysVisible(item);
    // Let local classes shadow stdlib names
    if (names.insert(name).second && !ctx->findLocal(name))
      ctx->add(name, item);
    // Handle nested classes
    self(self, cls->getSuite(), name + ".", item->getName());
  };
  scan(scan, stmt, "", "");
  return nullptr;
}

/// Complete the predeclared type, or create one for a class in a local scope.
void TypecheckVisitor::visit(ClassStmt *stmt) {
  // Get root name
  std::string name = stmt->getName();

  // Generate/find class' canonical name (unique ID) and AST
  std::string canonicalName;
  std::vector<Param> &argsToParse = stmt->items;
  std::vector<Param> args;

  // classItem will be added later when the scope is different
  TypeContext::Item classItem;
  std::shared_ptr<TypecheckItem> timedItem = nullptr;
  types::ClassType *typ = nullptr;
  bool predeclared = false;
  if (!stmt->hasAttribute(Attr::Extend)) {
    if ((ctx->isGlobal() || ctx->inClass()) && !ctx->isConditional()) {
      if (auto *module = in(ctx->cache->imports, ctx->getModulePath()))
        if (auto *header = in(module->classHeaders, stmt->getSrcInfo().id);
            header && getUnmangledNameRef((*header)->getName()) == name)
          classItem = *header;
    }
    predeclared = bool(classItem);
    if (predeclared)
      args = std::move(getClass(classItem->getName())->headerParams);
    else
      classItem = preregisterClasses(stmt, &args);
    canonicalName = classItem->getName();
    typ = canonicalName == StdlibTypes::Type ? classItem->getType()->getClass()
                                             : extractClassType(classItem->getType());

    timedItem = std::make_shared<TypecheckItem>(*classItem);
    ctx->add(name, timedItem);
    if (!predeclared)
      ctx->addAlwaysVisible(classItem);
  } else {
    // Find the canonical name and AST of the class that is to be extended
    if (!ctx->isGlobal() || ctx->isConditional())
      E(Error::EXPECTED_TOPLEVEL, getSrcInfo(), "class extension");
    auto val = ctx->find(name, getTime());
    if (!val || !val->isType())
      E(Error::CLASS_ID_NOT_FOUND, getSrcInfo(), name);
    typ = val->getName() == StdlibTypes::Type ? val->getType()->getClass()
                                              : extractClassType(val->getType());
    if (!getClass(typ)->ast)
      E(Error::CLASS_ID_NOT_FOUND, getSrcInfo(), name);
    if (getClass(typ)->ast->hasAttribute(Attr::NoExtend))
      if (!ctx->state.isStdlibLoading && !stmt->hasAttribute(Attr::AutoGenerated))
        E(Error::CLASS_NO_EXTEND, getSrcInfo(), name);
    canonicalName = typ->name;
    argsToParse = getClass(typ)->ast->items;
  }
  auto &cls = ctx->cache->classes[canonicalName];

  std::vector<Stmt *> clsStmts; // Will be filled later!
  std::vector<Stmt *> nestedInit;
  std::vector<Stmt *> varStmts; // Will be filled later!
  std::vector<Stmt *> fnStmts;  // Will be filled later!
  std::vector<Stmt *> enumInit;
  std::vector<TypeContext::Item> addLater;
  try {
    // Add the class base
    TypeContext::BaseGuard br(ctx.get(), canonicalName);
    ctx->getBase()->type = typ->shared_from_this();

    // Parse and add class generics
    bindClassGenerics(stmt, typ, args, argsToParse, predeclared);

    enumInit = prepareEnum(stmt, typ, varStmts);

    // Form class type node (e.g. `Foo`, or `Foo[T, U]` for generic classes)
    Expr *transformedTypeAst = nullptr;
    if (!stmt->hasAttribute(Attr::Extend)) {
      transformedTypeAst = N<IdExpr>(canonicalName);
      for (auto &a : args) {
        if (a.isGeneric()) {
          if (!cast<InstantiateExpr>(transformedTypeAst)) {
            transformedTypeAst =
                N<InstantiateExpr>(N<IdExpr>(canonicalName), std::vector<Expr *>{});
          }
          cast<InstantiateExpr>(transformedTypeAst)
              ->items.push_back(transform(N<IdExpr>(a.getName()), true));
        }
      }
    }

    // A ClassStmt will be separated into class variable assignments, method-free
    // ClassStmts (that include nested classes) and method FunctionStmts
    transformNestedClasses(stmt, clsStmts, nestedInit, fnStmts);

    // Collect class fields
    collectClassFields(stmt, cls, canonicalName, args, argsToParse, varStmts);

    // Handle RTTI inheritance. Must come after other arguments are handled.
    if (!stmt->hasAttribute(Attr::Extend)) {
      parseBaseClasses(stmt->baseClasses, args, stmt, canonicalName, typ);
    }

    // ASTs for member arguments to be used for populating magic methods
    std::vector<Param> memberArgs;
    std::unordered_map<std::string, std::string> argBases;
    for (auto &f : cls.fields)
      argBases[f.name] = f.baseClass;
    for (auto &a : args) {
      if (a.isValue() && argBases[a.getName()] == canonicalName) {
        memberArgs.emplace_back(clone(a));
      }
    }

    // Handle class members
    if (!stmt->hasAttribute(Attr::Extend)) {
      populateClassMemberTypes(cls, canonicalName, args);
    }

    // Parse class members (arguments) and methods
    if (!stmt->hasAttribute(Attr::Extend)) {
      // Create a cached AST.
      stmt->setAttribute(Attr::Module, ctx->getModuleInfo().status == ImportFile::STDLIB
                                           ? STDLIB_IMPORT
                                           : ctx->getModuleInfo().path);
      cls.ast = N<ClassStmt>(canonicalName, args, N<SuiteStmt>());
      cls.ast->cloneAttributesFrom(stmt);
      cls.ast->baseClasses = stmt->baseClasses;
      cls.module = ctx->getModuleInfo().path;
      cls.jitCell = ctx->cache->jitCell;
      if (predeclared) {
        getImport(ctx->getModulePath())->classHeaders.erase(stmt->getSrcInfo().id);
        ctx->cache->incompleteClasses.erase(canonicalName);
      }
    }

    // Codegen default magic methods and transform user-defined class methods
    generateClassMethods(stmt, canonicalName, transformedTypeAst, memberArgs, fnStmts);

    // After popping context block, record types and nested classes will disappear.
    // Store their references and re-add them to the context after popping
    addLater.reserve(clsStmts.size() + 1);
    for (auto &c : clsStmts)
      addLater.emplace_back(ctx->find(cast<ClassStmt>(c)->getName()));
    if (stmt->hasAttribute(Attr::Tuple))
      addLater.emplace_back(ctx->forceFind(name));

    // Generalize generics and remove them from the context
    for (const auto &g : args)
      if (!g.isValue()) {
        auto generic = extractType(g.name);
        if (g.status == Param::Generic) {
          seqassert(generic && generic->getLink() &&
                        generic->getLink()->kind != types::LinkType::Link,
                    "generic has been unified");
          generic->getLink()->kind = LinkType::Generic;
        }
        ctx->remove(g.name);
      }

    // Debug information
    if (!startswith(canonicalName, StdlibTypes::Tuple)) {
      LOG_REALIZE("[class] {} -> {:c} / {}", canonicalName, *typ, cls.fields.size());
      for (auto &m : cls.fields)
        LOG_REALIZE("       - member: {}: {}", m.name,
                    m.type ? m.type->debugString(2) : "<deduced>");
      for (const auto &m : sorted_view(cls.methods))
        LOG_REALIZE("       - method: {}: {}", m.first, m.second);
      for (auto &m : cls.mro)
        LOG_REALIZE("       - mro: {:c}", *m);
    }
  } catch (const exc::ParserException &) {
    if (!stmt->hasAttribute(Attr::Extend)) {
      if (!stmt->hasAttribute(Attr::Tuple))
        ctx->remove(name);
      ctx->cache->classes.erase(canonicalName);
      ctx->cache->incompleteClasses.erase(canonicalName);
    }
    throw;
  }
  for (auto &i : addLater)
    ctx->add(getUnmangledName(i->canonicalName), i);

  // Extensions are not needed as the cache is already populated
  if (!stmt->hasAttribute(Attr::Extend)) {
    auto c = cls.ast;
    seqassert(c, "not a class AST for {}", canonicalName);
    c->setDone();
    clsStmts.push_back(c);

    if (canonicalName == StdlibTypes::Int) {
      // Auto-realize int64
      auto rt = instantiateType(typ);
      auto rn = StdlibTypes::Int + "[64]";
      auto val = std::make_shared<TypecheckItem>(rn, "", ctx->getModule(), rt);
      val->type = instantiateTypeVar(rt.get());
      ctx->addAlwaysVisible(val, true);
      ctx->cache->typeCtx->add("int", val);
      unify(extractClassGeneric(rt.get()), instantiateStatic(int64_t(64)));

      auto realization = getClass(canonicalName)->realizations[rn] =
          std::make_shared<Cache::Class::ClassRealization>();
      realization->type = rt;
      realization->id = ++ctx->cache->classRealizationCnt;
      makeIRType(rt.get());
    }
  }

  // Method defaults are evaluated at class definition time. For example,
  // `def f(self, mode: Mode = Mode.Read)` must see the nested enum's singleton.
  for (auto *s : nestedInit)
    clsStmts.push_back(transform(s));
  clsStmts.insert(clsStmts.end(), fnStmts.begin(), fnStmts.end());
  for (auto &a : varStmts) {
    // Transform class variables here to allow self-references
    clsStmts.push_back(transform(a));
  }
  // enum_test: allocate singletons only after the class layout and methods exist.
  for (auto *s : enumInit)
    clsStmts.push_back(transform(s));
  resultStmt = N<SuiteStmt>(clsStmts);
}

void TypecheckVisitor::bindClassGenerics(ClassStmt *stmt, types::ClassType *typ,
                                         std::vector<Param> &args,
                                         const std::vector<Param> &argsToParse,
                                         bool predeclared) {
  if (stmt->hasAttribute(Attr::Extend)) {
    for (const auto &a : argsToParse) {
      if (!a.isGeneric())
        continue;
      auto val = ctx->forceFind(a.name);
      extractType(val->getType())->getLink()->kind = LinkType::Unbound;
      ctx->add(getUnmangledName(val->canonicalName), val);
      args.emplace_back(val->canonicalName, nullptr, nullptr, a.status);
    }
  } else {
    for (size_t i = 0; i < args.size(); ++i) {
      auto &param = args[i];
      auto val = ctx->forceFind(param.name);
      auto *generic = extractType(val->getType())->getLink();
      if (predeclared && param.getDefault()) {
        // Defaults can refer to names imported before the class declaration.
        param.defaultValue = transformType(clone(param.getDefault()));
        auto *def = extractType(param.getDefault());
        generic->defaultType = def->shared_from_this();
        typ->generics[i].getType()->getLink()->defaultType =
            def->generalize(ctx->state.typecheckLevel);
      }
      generic->kind = LinkType::Unbound;
      generic->level = ctx->state.typecheckLevel;
      if (!generic->getStaticKind()) {
        // Resolve traits
        if (cast<IndexExpr>(param.type)) {
          param.type = transform(param.type);
          auto ti = cast<InstantiateExpr>(param.type);
          seqassert(ti && isId(ti->getExpr(), StdlibTypes::TypeTrait),
                    "not a TypeTrait instantiation: {}", *(param.type));
          auto l = extractType(ti->front());
          if (l->getLink() && l->getLink()->trait)
            generic->trait = l->getLink()->trait;
          else
            generic->trait = std::make_shared<TypeTrait>(l->shared_from_this());
          typ->generics[i].getType()->getLink()->trait =
              std::static_pointer_cast<Trait>(
                  generic->trait->generalize(ctx->state.typecheckLevel));
        }
      }
      ctx->add(getUnmangledNameRef(param.name), val);
      ctx->add(param.name, val);
    }
  }
}

void TypecheckVisitor::collectClassFields(ClassStmt *stmt, Cache::Class &cls,
                                          const std::string &canonicalName,
                                          std::vector<Param> &args,
                                          const std::vector<Param> &argsToParse,
                                          std::vector<Stmt *> &varStmts) {
  for (const auto &a : argsToParse) {
    if (a.isValue()) {
      if (ClassStmt::isClassVar(a)) {
        // Handle class variables. Transform them later to allow self-references
        auto varName = fmt::format("{}.{}", canonicalName, a.getName());
        auto h = transform(N<AssignStmt>(N<IdExpr>(varName), nullptr, nullptr));
        preamble->addStmt(h);
        auto val = ctx->forceFind(varName);
        val->baseName = "";
        val->blockLevel = 0;
        registerGlobal(val->canonicalName);
        if (a.getDefault()) {
          auto assign = N<AssignStmt>(
              N<IdExpr>(varName), transform(a.getDefault()),
              a.getType() ? cast<IndexExpr>(a.getType())->getIndex() : nullptr);
          assign->setUpdate();
          varStmts.push_back(assign);
        }
        cls.classVars[a.getName()] = varName;
        ctx->add(a.getName(), val);
      } else if (!stmt->hasAttribute(Attr::Extend)) {
        std::string varName = a.getName();
        auto ta = transformType(clean_clone(a.getType()), true);
        args.emplace_back(varName, ta, transform(clone(a.getDefault()), true));
        cls.fields.emplace_back(varName, nullptr, canonicalName);
        cls.fields.back().autoDeduced =
            stmt->hasAttribute(Attr::ClassDeduce) && !a.getType() && !a.getDefault();
      }
    }
  }
}

void TypecheckVisitor::populateClassMemberTypes(Cache::Class &cls,
                                                const std::string &canonicalName,
                                                const std::vector<Param> &args) {
  ctx->state.typecheckLevel++; // to avoid unifying generics early
  if (canonicalName == StdlibTypes::Tuple) {
    // Special tuple handling!
    for (auto aj = 0; aj < MAX_TUPLE; aj++) {
      auto genName = fmt::format("T{}", aj + 1);
      auto genCanName = ctx->generateCanonicalName(genName);
      auto generic = instantiateUnbound();
      generic->getLink()->genericName = genName;
      Expr *te = N<IdExpr>(genCanName);
      cls.fields.emplace_back(fmt::format("item{}", aj + 1),
                              generic->generalize(ctx->state.typecheckLevel), "", te);
    }
  } else {
    for (auto ai = 0, aj = 0; ai < args.size(); ai++) {
      if (args[ai].isValue() && !ClassStmt::isClassVar(args[ai])) {
        if (auto *typAnn = args[ai].getType()) {
          cls.fields[aj].typeExpr = clean_clone(typAnn);
          cls.fields[aj].type =
              extractType(typAnn)->generalize(ctx->state.typecheckLevel - 1);
          cls.fields[aj].type->setSrcInfo(typAnn->getSrcInfo());
        }
        aj++;
      }
    }
  }
  ctx->state.typecheckLevel--;
}

void TypecheckVisitor::generateClassMethods(ClassStmt *stmt,
                                            const std::string &canonicalName,
                                            Expr *transformedTypeAst,
                                            const std::vector<Param> &memberArgs,
                                            std::vector<Stmt *> &fnStmts) {
  if (!stmt->hasAttribute(Attr::Extend)) {
    // Codegen default magic methods
    // __new__ must be the first
    auto methods = getClassMethods(stmt->getSuite());
    bool customNew = std::ranges::any_of(methods, [](auto *s) {
      auto f = cast<FunctionStmt>(s);
      return f && f->getName() == "__new__";
    });
    if (auto aa = stmt->getAttribute<ir::StringListAttribute>(Attr::ClassMagic))
      for (const auto &m : aa->values) {
        // class_custom_new_err: a custom allocator must not silently fall back
        // to the generated zero-argument allocator on an invalid call.
        if (m == "new" && customNew && !stmt->isRecord())
          continue;
        fnStmts.push_back(transform(codegenMagic(m, transformedTypeAst, memberArgs,
                                                 stmt->hasAttribute(Attr::Tuple))));
      }
  }

  // Add class methods
  for (const auto &sp : getClassMethods(stmt->getSuite())) {
    if (auto fp = cast<FunctionStmt>(sp)) {
      for (auto *&dc : fp->decorators) {
        // Handle @setter setters
        if (match(dc, M<DotExpr>(M<IdExpr>(fp->getName()), "setter")) &&
            std::ranges::count_if(*fp, [](const Param &p) { return p.isValue(); }) ==
                2) {
          fp->name = fmt::format("{}{}", FN_SETTER_SUFFIX, fp->getName());
          dc = nullptr;
          break;
        }
      }
      // All tuple methods are marked with AutoGenerated for later convenience
      // (e.g. heterogenous tuple processing).
      if (canonicalName == StdlibTypes::Tuple)
        sp->setAttribute(Attr::AutoGenerated);
      fnStmts.emplace_back(transform(sp));
    }
  }
}

bool TypecheckVisitor::isEnum(ClassType *typ) const {
  for (const auto &base : getClass(typ)->mro)
    if (base->is(getMangledClass("std.enum", "Enum")))
      return true;
  return false;
}

/// Lower Enum declarations to ordinary reference classes and singleton globals.
std::vector<Stmt *> TypecheckVisitor::prepareEnum(ClassStmt *stmt, ClassType *typ,
                                                  std::vector<Stmt *> &values) {
  if (stmt->hasAttribute(Attr::Extend))
    return {};
  bool enumeration = false;
  for (auto *base : stmt->getBaseClasses()) {
    auto t = extractClassType(transformType(clone(base), true));
    if (!t)
      continue;
    if (!isEnum(t))
      continue;
    // enum_extend_err: members already have ordinary classVars bindings;
    // enum_test: memberless bases may also have ordinary typed ClassVars;
    // only bindings holding instances of the enum are enumeration members.
    for (const auto &[name, var] : getClass(t)->classVars)
      if (!startswith(name, "__") && ctx->forceFind(var)->getType()->is(t->name))
        E(Error::CUSTOM, stmt, "cannot extend an enumeration with members");
    enumeration = true;
  }
  if (!enumeration)
    return {};
  if (stmt->getBaseClasses().size() != 1 || stmt->hasAttribute(Attr::Tuple))
    E(Error::CUSTOM, stmt, "Enum requires a single enumeration base class");
  for (auto *s : getClassMethods(stmt->getSuite()))
    if (auto f = cast<FunctionStmt>(s);
        f && (f->getName() == "__init__" || f->getName() == "__new__"))
      E(Error::CUSTOM, f, "custom enumeration constructors are not supported");

  std::vector<std::string> names;
  std::vector<Expr *> rawValues, members;
  std::vector<Stmt *> init;
  auto memberBuffer = getTemporaryVar("enum_members");
  std::string autoMaximum;
  auto self = [&]() { return N<IdExpr>(typ->name); };
  auto helper = [&](const std::string &name) {
    return N<IdExpr>(getMangledFunc("std.enum", name));
  };
  auto classVar = [&]() {
    return N<IndexExpr>(N<IdExpr>(StdlibTypes::ClassVar), self());
  };

  // enum_test: class-body references use raw values (B = A + 1), and each
  // initializer runs once. Bindings are replaced by members later in visit(ClassStmt).
  for (auto &a : *stmt) {
    if (!a.isValue() || !ClassStmt::isClassVar(a) || !a.getDefault() ||
        startswith(a.getName(), "__"))
      continue;
    if (a.getName() == "_name_" || a.getName() == "_value_" || a.getName() == "name" ||
        a.getName() == "value")
      E(Error::CUSTOM, a.getSrcInfo(), "reserved enumeration member name '{}'",
        a.getName());
    Expr *value = clone(a.getDefault());
    if (auto call = cast<CallExpr>(value)) {
      auto head = transform(clone(call->getExpr()));
      if (isTypeExpr(head) &&
          extractClassType(head)->is(getMangledClass("std.enum", "auto"))) {
        if (!call->empty())
          E(Error::CUSTOM, call, "auto() does not accept arguments");
        value = rawValues.empty()
                    ? static_cast<Expr *>(N<IntExpr>(1))
                    : N<CallExpr>(helper("_next_value"), N<IdExpr>(autoMaximum),
                                  clone(rawValues.front()));
      }
    }
    auto raw = getTemporaryVar("enum_value");
    values.push_back(transform(N<AssignStmt>(N<IdExpr>(raw), value)));
    auto binding = ctx->forceFind(raw);
    binding->baseName = "";
    binding->blockLevel = 0;
    registerGlobal(binding->canonicalName);
    ctx->add(a.getName(), binding);
    rawValues.push_back(N<IdExpr>(binding->canonicalName));
    if (autoMaximum.empty()) {
      autoMaximum = getTemporaryVar("enum_maximum");
      values.push_back(transform(
          N<AssignStmt>(N<IdExpr>(autoMaximum),
                        N<CallExpr>(helper("_auto_maximum"), clone(rawValues.back()),
                                    N<IntExpr>(0), N<BoolExpr>(true)))));
      auto maximumBinding = ctx->forceFind(autoMaximum);
      maximumBinding->baseName = "";
      maximumBinding->blockLevel = 0;
      registerGlobal(maximumBinding->canonicalName);
      autoMaximum = maximumBinding->canonicalName;
    } else {
      values.push_back(transform(
          N<AssignStmt>(N<IdExpr>(autoMaximum),
                        N<CallExpr>(helper("_auto_maximum"), clone(rawValues.back()),
                                    N<IdExpr>(autoMaximum), N<BoolExpr>(false)),
                        nullptr, AssignStmt::Update)));
    }
    auto member = N<IdExpr>(fmt::format("{}.{}", typ->name, a.getName()));
    init.push_back(
        N<AssignStmt>(clone(member),
                      N<CallExpr>(helper("_make_member"), self(),
                                  N<StringExpr>(a.getName()), clone(rawValues.back()),
                                  N<IdExpr>(memberBuffer), N<IntExpr>(members.size())),
                      self(), AssignStmt::Update));
    names.push_back(a.getName());
    members.push_back(member);
    a.type = classVar();
    a.defaultValue = nullptr;
  }
  if (!rawValues.empty()) {
    auto valueType =
        ctx->forceFind(cast<IdExpr>(rawValues.front())->getValue())->getType();
    for (auto *value : rawValues) {
      auto t = ctx->forceFind(cast<IdExpr>(value)->getValue())->getType();
      if (getUnderlyingStaticType(valueType)->unify(getUnderlyingStaticType(t),
                                                    nullptr) < 0)
        E(Error::CUSTOM, stmt, "enumeration values must have the same type");
    }
    auto realized = realize(getUnderlyingStaticType(valueType));
    if (!realized)
      E(Error::CUSTOM, stmt, "cannot infer enumeration value type");
    stmt->items.emplace_back("_value_", N<IdExpr>(realized->realizedName()));
    auto indexType = N<IndexExpr>(
        N<IdExpr>(getMangledClass("std.enum", "_ValueIndex")),
        N<TupleExpr>(std::vector<Expr *>{N<IdExpr>(realized->realizedName()), self()}));
    stmt->items.emplace_back("__value_index__",
                             N<IndexExpr>(N<IdExpr>(StdlibTypes::ClassVar), indexType));
    init.insert(
        init.begin(),
        N<AssignStmt>(N<IdExpr>(memberBuffer),
                      N<CallExpr>(N<IndexExpr>(N<IdExpr>(StdlibTypes::Ptr), self()),
                                  N<IntExpr>(members.size()))));
  }
  auto mappingType = N<IndexExpr>(
      N<IdExpr>(getMangledClass("std.internal.types.collections.dict", "OrderedDict")),
      N<TupleExpr>(std::vector<Expr *>{N<IdExpr>(StdlibTypes::String), self()}));
  stmt->items.emplace_back("__members__", N<IndexExpr>(N<IdExpr>(StdlibTypes::ClassVar),
                                                       clone(mappingType)));
  std::vector<Expr *> entries;
  for (size_t i = 0; i < names.size(); ++i)
    entries.push_back(
        N<TupleExpr>(std::vector<Expr *>{N<StringExpr>(names[i]), clone(members[i])}));
  Expr *mapping =
      names.empty()
          ? static_cast<Expr *>(N<CallExpr>(mappingType))
          : N<CallExpr>(mappingType,
                        N<CallExpr>(N<DotExpr>(N<ListExpr>(entries), "__iter__")));
  init.push_back(N<AssignStmt>(N<IdExpr>(fmt::format("{}.__members__", typ->name)),
                               mapping, nullptr, AssignStmt::Update));
  if (!rawValues.empty())
    init.push_back(N<AssignStmt>(
        N<IdExpr>(fmt::format("{}.__value_index__", typ->name)),
        N<CallExpr>(helper("_make_value_index"), self(), clone(rawValues.front())),
        nullptr, AssignStmt::Update));

  stmt->eraseAttribute(Attr::ClassDeduce);
  if (auto magic = stmt->getAttribute<ir::StringListAttribute>(Attr::ClassMagic))
    std::erase_if(magic->values,
                  [](const auto &name) { return name == "init" || name == "new"; });
  return init;
}

/// Parse base classes and their generics.
/// Returns a list of their ASTs. Also updates the class fields.
/// @param args Class fields that are to be updated with base classes' fields.
std::vector<std::shared_ptr<ClassType>> TypecheckVisitor::parseBaseClasses(
    std::vector<Expr *> &baseClasses, std::vector<Param> &args, const Stmt *attr,
    const std::string &canonicalName, types::ClassType *typ) {

  std::vector<std::shared_ptr<ClassType>> asts;
  std::vector<std::vector<TypePtr>> mro{{typ->shared_from_this()}};
  for (auto &cls : baseClasses) {
    std::vector<Expr *> subs;

    // Get the base class and generic replacements (e.g., if there is Bar[T],
    // Bar in Foo(Bar[int]) will have `T = int`)
    auto orig = clone(cls);
    cls = transformType(cls, true);
    if (!cls->getClassType())
      E(Error::CUSTOM, getSrcInfo(), "cannot use '{}' as a base class",
        getUnmangledName(FormatVisitor::apply(orig)));

    auto clsTyp = extractClassType(cls);
    auto cachedCls = getClass(clsTyp);
    if (!cachedCls->ast)
      E(Error::CLASS_NO_INHERIT, getSrcInfo(), "nested", "surrounding");
    // Sanity checks
    if (attr->hasAttribute(Attr::Tuple))
      E(Error::CLASS_NO_INHERIT, getSrcInfo(), "tuple", "other");
    if (!attr->hasAttribute(Attr::Tuple) && cachedCls->ast->hasAttribute(Attr::Tuple))
      E(Error::CLASS_TUPLE_INHERIT, getSrcInfo());
    if (cachedCls->ast->hasAttribute(Attr::Internal))
      E(Error::CLASS_NO_INHERIT, getSrcInfo(), "internal", "other");

    // Mark parent classes as polymorphic as well.
    if (!cachedCls->hasRTTI()) {
      if (ctx->cache->compiler->getOptions()->jit &&
          cachedCls->jitCell != ctx->cache->jitCell)
        E(Error::CUSTOM, cls,
          "cannot inherit from a non-RTTI class defined in previous cell '{}' "
          "in JIT mode",
          getUnmangledName(clsTyp->name));
      auto object = StdlibTypes::Object;
      if (clsTyp->name != object && cachedCls->mro.size() == 1) {
        auto objectType = std::static_pointer_cast<ClassType>(
            getStdLibType(object)->shared_from_this());
        cachedCls->mro.push_back(objectType);
        getClass(objectType.get())->descendants.insert(clsTyp->name);

        // Fix IR stuff [TODO: maybe move this to translate?!]
        realize(objectType.get());
        auto *objectIR = makeIRType(objectType.get());
        for (const auto &[name, realization] : cachedCls->realizations) {
          realization->bases.push_back(objectType);
          if (auto *reference = cast<ir::RefType>(realization->ir)) {
            reference->setPolymorphic();
            if (auto *info = reference->getRuntimeInfo())
              info->mro.push_back(objectIR);
          }
        }
      }
    }

    std::vector<TypePtr> rootMro;
    for (auto &t : cachedCls->mro)
      rootMro.push_back(instantiateType(t.get(), clsTyp));
    mro.push_back(rootMro);
    asts.push_back(std::static_pointer_cast<ClassType>(clsTyp->shared_from_this()));
  }

  auto cls = getClass(canonicalName);
  if (!asts.empty() || typ->name == StdlibTypes::Object) {
    mro.push_back({});
    for (auto &i : asts)
      mro.back().emplace_back(i);
  }
  cls->mro = Cache::mergeC3(mro);
  if (cls->mro.empty()) {
    E(Error::CLASS_BAD_MRO, getSrcInfo());
  }
  asts = cls->mro; // use MRO order
  for (auto &m : cls->mro) {
    getClass(m.get())->descendants.insert(canonicalName);
  }

  // Resolve class names in C3 order so a sibling's override
  // also wins over an earlier base's inherited variable.
  for (const auto &base : asts) {
    if (base->name == canonicalName)
      continue;
    for (const auto &[varName, varCanonicalName] :
         sorted_view(getClass(base.get())->classVars)) {
      if (varCanonicalName != fmt::format("{}.{}", base->name, varName) ||
          in(cls->classVars, varName))
        continue;
      cls->classVars[varName] = varCanonicalName;
    }
  }

  // Add normal fields
  for (auto &clsTyp : asts) {
    if (clsTyp->is(typ->name))
      continue;

    withClassGenerics(clsTyp->getClass(), [&]() {
      int ai = 0;
      auto ast = getClass(clsTyp->getClass())->ast;
      for (auto &a : *ast) {
        auto acls = getClass(ast->name);
        if (a.isValue() && !ClassStmt::isClassVar(a)) {
          if (acls->fields[ai].baseClass == acls->ast->getName()) {
            auto name = a.getName();
            if (auto arg = std::ranges::find(args, name, &Param::name);
                arg != args.end()) {
              auto deduced = std::ranges::find_if(cls->fields, [&](const auto &field) {
                return field.name == name && field.autoDeduced;
              });
              if (!arg->isValue() || deduced == cls->fields.end())
                E(Error::CUSTOM, getSrcInfo(), "field '{}' already defined",
                  getUnmangledName(name));
              // An assignment to an inherited field does not declare a new field.
              args.erase(arg);
              cls->fields.erase(deduced);
            }
            args.emplace_back(name, transformType(clean_clone(a.getType()), true),
                              transform(clean_clone(a.getDefault())));
            auto *type = args.back().getType();
            cls->fields.emplace_back(
                name, type ? extractType(type)->shared_from_this() : nullptr,
                acls->fields[ai].baseClass);
          }
          ai++;
        }
      }
      return true;
    });
  }
  return asts;
}

/// Collect deduced fields and promote the constructor's generics to the class.
/// The field types themselves are inferred when a specialization is realized.
bool TypecheckVisitor::autoDeduceMembers(ClassStmt *stmt, Cache::Class &cls) {
  std::set<std::string> members;
  std::vector<FunctionStmt *> inits;
  for (const auto &sp : getClassMethods(stmt->suite))
    if (auto *f = cast<FunctionStmt>(sp); f && f->name == "__init__") {
      inits.push_back(f);
      if (!f->empty() && f->front().getName() == "self" &&
          !f->hasAttribute(Attr::StaticMethod))
        if (auto *deduced = f->getAttribute<ir::StringListAttribute>(Attr::ClassDeduce))
          members.insert(deduced->values.begin(), deduced->values.end());
    }
  if (members.empty())
    return false;
  if (inits.size() != 1)
    E(Error::CUSTOM, inits[1],
      "class '{}' with deduced fields must have a single __init__", stmt->getName());

  if (auto *magic = stmt->getAttribute<ir::StringListAttribute>(Attr::ClassMagic))
    std::erase(magic->values, "init");

  // Constructor generics can shadow class generics. Rename only their promoted
  // copies so both slots survive, including references in later constraints.
  struct RenameGenerics : public CallbackASTVisitor<void, void> {
    std::unordered_map<std::string, std::string> names;
    void transform(Expr *expr) override {
      if (expr)
        expr->accept(*this);
    }
    void transform(Stmt *) override {}
    void visit(IdExpr *expr) override {
      if (auto *name = in(names, expr->getValue()))
        expr->setValue(*name);
    }
  } rename;
  for (size_t i = 1; i < inits.front()->size(); ++i) {
    const auto &param = (*inits.front())[i];
    auto [stars, name] = param.getNameWithStars();
    if (param.isGeneric() && name != "Self") {
      auto arg = clone(param);
      if (!rename.names.empty()) {
        rename.transform(arg.getType());
        rename.transform(arg.getDefault());
      }
      if (std::ranges::any_of(*stmt, [&](const Param &p) { return p.name == name; })) {
        arg.name = getTemporaryVar("init_type");
        rename.names.emplace(name, arg.name);
      }
      cls.deducedInitGenerics.emplace(name, arg.name);
      stmt->items.push_back(std::move(arg));
    } else if (param.isValue() && (!param.getType() || stars)) {
      auto generic = getTemporaryVar("init_type");
      cls.deducedInitGenerics.emplace(name, generic);
      stmt->items.emplace_back(generic, N<IdExpr>(StdlibTypes::Type), nullptr,
                               Param::Generic);
    }
  }
  for (const auto &member : members)
    stmt->items.emplace_back(member);
  return true;
}

/// Return a list of all statements within a given class suite.
/// Checks each suite recursively, and assumes that each statement is either
/// a function, a class or a docstring.
std::vector<Stmt *> TypecheckVisitor::getClassMethods(Stmt *s) {
  std::vector<Stmt *> v;
  if (!s)
    return v;
  if (auto sp = cast<SuiteStmt>(s)) {
    for (auto *ss : *sp)
      for (auto *u : getClassMethods(ss))
        v.push_back(u);
  } else if (cast<FunctionStmt>(s) || cast<ClassStmt>(s)) {
    v.push_back(s);
  } else if (!match(s, M<ExprStmt>(M<StringExpr>()))) {
    E(Error::CLASS_BAD_ATTR, s);
  }
  return v;
}

/// Extract nested classes and transform them before the main class.
void TypecheckVisitor::transformNestedClasses(const ClassStmt *stmt,
                                              std::vector<Stmt *> &clsStmts,
                                              std::vector<Stmt *> &varStmts,
                                              std::vector<Stmt *> &fnStmts) {
  for (const auto &sp : getClassMethods(stmt->suite))
    if (auto cp = cast<ClassStmt>(sp)) {
      auto origName = cp->getName();
      // If class B is nested within A, it's name is always A.B, never B itself.
      // Ensure that parent class name is appended
      auto parentName = stmt->getName();
      cp->name = fmt::format("{}.{}", parentName, origName);
      auto tsp = transform(cp);
      if (auto tss = cast<SuiteStmt>(tsp)) {
        std::string name;
        for (auto &s : *tss)
          if (auto c = cast<ClassStmt>(s)) {
            clsStmts.push_back(s);
            name = c->getName();
          } else if (cast<AssignStmt>(s)) {
            varStmts.push_back(s);
          } else {
            fnStmts.push_back(s);
          }
        ctx->add(origName, ctx->forceFind(name));
      }
    }
}

/// Generate a magic method `__op__` for each magic `op`
/// described by @param typExpr and its arguments.
/// Currently, generate:
/// @li Constructors: __new__, __init__
/// @li Utilities: __raw__, __hash__, __repr__, __tuplesize__, __add__, __mul__, __len__
/// @li Iteration: __iter__, __getitem__, __len__, __contains__
/// @li Comparisons: __eq__, __ne__, __lt__, __le__, __gt__, __ge__
/// @li Pickling: __pickle__, __unpickle__
/// @li Python: __to_py__, __from_py__
/// @li GPU: __to_gpu__, __from_gpu__, __from_gpu_new__
Stmt *TypecheckVisitor::codegenMagic(const std::string &op, Expr *typExpr,
                                     const std::vector<Param> &allArgs, bool isRecord) {
#define I(s) N<IdExpr>(s)
#define NS(x) N<DotExpr>(N<IdExpr>(StdlibTypes::Magic), (x))
  seqassert(typExpr, "typExpr is null");
  Expr *ret = nullptr;
  std::vector<Param> fargs;
  std::vector<Stmt *> stmts;
  std::vector<int> attrs{Attr::AutoGenerated};

  std::vector<Param> args;
  args.reserve(allArgs.size());
  for (auto &a : allArgs) {
    args.push_back(clone(a));
  }

  if (op == "new") {
    ret = clone(typExpr);
    if (isRecord) {
      // Tuples: def __new__() -> T (internal)
      for (auto &a : args)
        fargs.emplace_back(a.getName(), clone(a.getType()), clone(a.getDefault()));
      attrs.push_back(Attr::Internal);
    } else {
      // Classes: def __new__() -> T
      stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), clone(typExpr))));
    }
  } else if (op == "init") {
    // Classes: def __init__(self: T, a1: T1, ..., aN: TN) -> None:
    //            self.aI = aI ...
    ret = I(StdlibTypes::NoneType);
    fargs.emplace_back("self", clone(typExpr));
    stmts.push_back(N<IfStmt>(
        N<CallExpr>(N<IdExpr>(getMangledFunc("std.internal.static", "has_rtti")),
                    clone(typExpr)),
        N<ExprStmt>(N<CallExpr>(
            N<DotExpr>(N<CallExpr>(N<IdExpr>(StdlibTypes::Super)), "__init__"),
            N<StarExpr>(N<IdExpr>("_args")),
            N<KeywordStarExpr>(N<IdExpr>("_kwargs"))))));
    for (auto &a : args) {
      fargs.emplace_back(a.getName(), clean_clone(a.getType()), clone(a.getDefault()));
      stmts.push_back(
          N<AssignStmt>(N<DotExpr>(I("self"), a.getName()), I(a.getName())));
    }
    fargs.emplace_back("*_args");
    fargs.emplace_back("**_kwargs");
    attrs.push_back(Attr::HasSelf);
  } else if (op == "raw" || op == "dict") {
    // Classes: def __raw__(self: T)
    fargs.emplace_back("self", clone(typExpr));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "tuplesize") {
    // def __tuplesize__() -> int
    ret = I(StdlibTypes::Int64);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op))));
  } else if (op == "getitem") {
    // Tuples: def __getitem__(self: T, index: int)
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("index", I(StdlibTypes::Int64));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("index"))));
  } else if (op == "iter") {
    // Tuples: def __iter__(self: T)
    fargs.emplace_back("self", clone(typExpr));
    stmts.emplace_back(N<YieldFromStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "contains") {
    // Tuples: def __contains__(self: T, what) -> bool
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("what", nullptr);
    ret = I(StdlibTypes::Bool);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("what"))));
  } else if (op == "eq" || op == "ne" || op == "lt" || op == "le" || op == "gt" ||
             op == "ge") {
    // def __op__(self: T, obj: T) -> bool
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("obj", clone(typExpr));
    ret = I(StdlibTypes::Bool);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("obj"))));
  } else if (op == "hash" || op == "len") {
    // def __hash__(self: T) -> int
    fargs.emplace_back("self", clone(typExpr));
    ret = I(StdlibTypes::Int64);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "pickle") {
    // def __pickle__(self: T, dest: Ptr[u8])
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("dest",
                       N<IndexExpr>(I(StdlibTypes::Ptr), I(StdlibTypes::UInt8)));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("dest"))));
  } else if (op == "unpickle" || op == "from_py") {
    // def __unpickle__(src: Ptr[u8]) -> T
    fargs.emplace_back("src", N<IndexExpr>(I(StdlibTypes::Ptr), I(StdlibTypes::UInt8)));
    ret = clone(typExpr);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("src"), clone(typExpr))));
  } else if (op == "to_py") {
    // def __to_py__(self: T) -> Ptr[u8]
    fargs.emplace_back("self", clone(typExpr));
    ret = N<IndexExpr>(I(StdlibTypes::Ptr), I(StdlibTypes::UInt8));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "to_gpu") {
    // def __to_gpu__(self: T, cache) -> T
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("cache");
    ret = clone(typExpr);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("cache"))));
  } else if (op == "from_gpu") {
    // def __from_gpu__(self: T, other: T)
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("other", clone(typExpr));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("other"))));
  } else if (op == "from_gpu_new") {
    // def __from_gpu_new__(other: T) -> T
    fargs.emplace_back("other", clone(typExpr));
    ret = clone(typExpr);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("other"))));
  } else if (op == "repr") {
    // def __repr__(self: T) -> str
    fargs.emplace_back("self", clone(typExpr));
    ret = I(StdlibTypes::String);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "repr_default") {
    // def __repr_default__(self: T) -> str
    fargs.emplace_back("self", clone(typExpr));
    ret = I(StdlibTypes::String);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"))));
  } else if (op == "add") {
    // def __add__(self, obj)
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("obj", nullptr);
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("obj"))));
  } else if (op == "mul") {
    // def __mul__(self, i: Literal[int])
    fargs.emplace_back("self", clone(typExpr));
    fargs.emplace_back("i", I(StdlibTypes::LiteralInt));
    stmts.emplace_back(N<ReturnStmt>(N<CallExpr>(NS(op), I("self"), I("i"))));
  } else {
    seqassert(false, "invalid magic {}", op);
  }
#undef I
#undef NS
  auto t =
      NC<FunctionStmt>(fmt::format("__{}__", op), ret, fargs, NC<SuiteStmt>(stmts));
  for (auto &a : attrs)
    t->setAttribute(a);
  t->setSrcInfo(ctx->cache->generateSrcInfo());
  return t;
}

int TypecheckVisitor::generateKwId(const std::vector<std::string> &names) const {
  std::string key;
  for (const auto &name : names)
    key += fmt::format("{}:{}", name.size(), name);
  if (!names.empty()) {
    // Each set of names generates different tuple (i.e., `KwArgs[foo, bar]` is not the
    // same as `KwArgs[bar, baz]`). Cache the names and use an integer for each name
    // combination.
    if (!in(ctx->cache->generatedKwTuples, key)) {
      ctx->cache->generatedTupleNames.push_back(names);
      ctx->cache->generatedKwTuples[key] =
          static_cast<int>(ctx->cache->generatedKwTuples.size()) + 1;
    }
    return ctx->cache->generatedKwTuples[key];
  } else {
    return 0;
  }
}

types::ClassType *TypecheckVisitor::generateTuple(size_t n, bool generateNew) {
  if (n > MAX_TUPLE)
    E(Error::CUSTOM, getSrcInfo(), "tuple too large ({})", n);

  auto key = fmt::format("{}.{}", StdlibTypes::Tuple, n);
  auto val = getImport(STDLIB_IMPORT)->ctx->find(key);
  if (!val) {
    auto t = std::make_shared<types::ClassType>(ctx->cache, StdlibTypes::Tuple);
    t->isTuple = true;
    auto cls = getClass(t.get());
    seqassert(n <= cls->fields.size(), "tuple too large");
    for (size_t i = 0; i < n; i++) {
      const auto &f = cls->fields[i];
      auto gt = f.getType()->getLink();
      t->generics.emplace_back(cast<IdExpr>(f.typeExpr)->getValue(), f.type, gt->id,
                               LiteralKind::Runtime);
    }
    val = getImport(STDLIB_IMPORT)->ctx->addType(key, key, t);
  }
  auto t = val->getType()->getClass();
  if (generateNew && !in(ctx->cache->generatedTuples, n)) {
    ctx->cache->generatedTuples.insert(n);
    std::vector<Param> newFnArgs;
    std::vector<Expr *> typeArgs;
    for (size_t i = 0; i < n; i++) {
      newFnArgs.emplace_back(fmt::format("item{}", i + 1),
                             N<IdExpr>(fmt::format("T{}", i + 1)));
      typeArgs.emplace_back(N<IdExpr>(fmt::format("T{}", i + 1)));
    }
    for (size_t i = 0; i < n; i++) {
      newFnArgs.emplace_back(fmt::format("T{}", i + 1), N<IdExpr>(StdlibTypes::Type));
    }
    Stmt *fn = N<FunctionStmt>(
        "__new__", N<IndexExpr>(N<IdExpr>(StdlibTypes::Tuple), N<TupleExpr>(typeArgs)),
        newFnArgs, nullptr);
    fn->setAttribute(Attr::Internal);
    Stmt *ext = N<ClassStmt>(StdlibTypes::Tuple, std::vector<Param>{}, fn);
    ext->setAttribute(Attr::Extend);
    ext->setAttribute(Attr::AutoGenerated);
    ext = N<SuiteStmt>(ext);

    llvm::cantFail(ScopingVisitor::apply(ctx->cache, ext));
    auto rctx = getImport(STDLIB_IMPORT)->ctx;
    rctx->prepareCheckpoint();
    auto oldBases = rctx->state.bases;
    rctx->state.bases.clear();
    rctx->state.bases.push_back(oldBases[0]);
    auto oldBlockLevel = 0;
    std::swap(oldBlockLevel, rctx->state.blockLevel);
    ext =
        TypecheckVisitor::apply(rctx, ext, "<internal>", /* sweepForceRealize */ false);
    std::swap(oldBlockLevel, rctx->state.blockLevel);
    rctx->state.bases = oldBases;
    preamble->addStmt(ext);
  }
  return t;
}

} // namespace codon::ast

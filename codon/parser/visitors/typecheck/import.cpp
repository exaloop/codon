// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "codon/cir/llvm/llvm.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/match.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/format/format.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

using namespace codon::error;
using namespace codon::matcher;

namespace codon::ast {

/// Import and parse a new module into its own context.
/// Also handle special imports ( see @c transformSpecialImport ).
/// To simulate Python's dynamic import logic and import stuff only once,
/// each import statement is guarded as follows:
///   if not _import_N_done:
///     _import_N()
///     _import_N_done = True
/// See @c transformNewImport and below for more details.
void TypecheckVisitor::visit(ImportStmt *stmt) {
  seqassert(!ctx->inClass(), "imports within a class");
  const bool typeOnly = ctx->state.typeOnlyImports;
  if ((resultStmt = transformSpecialImport(stmt)))
    return;

  // Fetch the import
  auto components = getImportPath(stmt->getFrom(), stmt->getDots());
  auto path = combine2(components, "/");
  const bool relative = stmt->getDots() > 0;
  const bool bareRelativeFrom = relative && !stmt->getFrom();
  auto file = getImportFile(ctx->cache, path, ctx->getFilename());
  if (!file) {
    if (bareRelativeFrom) {
      auto *relativeImport = N<ImportStmt>(
          stmt->getWhat(), nullptr, std::vector<Param>{}, nullptr,
          stmt->getAs().empty() ? cast<IdExpr>(stmt->getWhat())->getValue()
                                : stmt->getAs(),
          stmt->getDots());
      resultStmt = transform(relativeImport);
      return;
    }
    if (!typeOnly && stmt->getDots() == 0 &&
        (ctx->state.autoPython || ctx->cache->compiler->getOptions()->autopy)) {
      auto newStr = FormatVisitor::apply(stmt->getFrom());
      if (stmt->getWhat())
        newStr += "." + FormatVisitor::apply(stmt->getWhat());
      compilationWarning(fmt::format("importing '{}' from Python", newStr),
                         stmt->getSrcInfo().file, stmt->getSrcInfo().line,
                         stmt->getSrcInfo().col);
      auto exprOrErr = parseExpr(ctx->cache, newStr, stmt->getFrom()->getSrcInfo());
      if (!exprOrErr)
        throw exc::ParserException(exprOrErr.takeError());
      resultStmt = transform(N<ImportStmt>(N<IdExpr>("python"), exprOrErr->first,
                                           stmt->getArgs(), stmt->getReturnType(),
                                           stmt->getAs()));
      return;
    }

    std::string s(stmt->getDots(), '.');
    for (auto &c : components) {
      if (c == "..") {
        continue;
      } else if (!s.empty() && s.back() != '.') {
        s += "." + c;
      } else {
        s += c;
      }
    }
    bool allDot = true;
    for (auto cp : s)
      if (cp != '.') {
        allDot = false;
        break;
      }
    if (allDot && match(stmt->getWhat(), M<IdExpr>()))
      s = cast<IdExpr>(stmt->getWhat())->getValue();
    E(Error::IMPORT_NO_MODULE, stmt, s);
  }

  // If the file has not been seen before, load it into cache
  bool handled = true;
  if (!in(ctx->cache->imports, file->path)) {
    resultStmt = transformNewImport(*file);
    if (!resultStmt)
      handled = false; // we need an import
  }

  const auto &import = getImport(file->path);
  std::string importVar = import->importVar;
  // The main module has no runtime import variable. Check its identity
  // instead, so `from internal import gc` is not mistaken for a main-module import.
  if (import->ctx->getModuleInfo().module == MODULE_MAIN && !ctx->state.isStdlibLoading)
    E(Error::CUSTOM, stmt, "cannot import main module '{}'", file->module);
  if (!import->loadedAtToplevel)
    handled = false;

  // Construct `if _import_done.__invert__(): (_import(); _import_done = True)`.
  // Do not do this during the standard library loading (we assume that standard library
  // imports are "clean" and do not need guards). Note that the importVar is empty if
  // the import has been loaded during the standard library loading.
  if (!handled && !typeOnly) {
    resultStmt = N<ExprStmt>(N<CallExpr>(N<IdExpr>(getMangledFunc(
        "", fmt::format("{}_call", importVar), 0, 0, /* noCore */ true))));
    LOG_TYPECHECK("[import] loading {}", importVar);
  }

  // Import requested identifiers from the import's scope to the current scope
  auto bind = [&](const std::string &name, TypeContext::Item item) {
    if (typeOnly) {
      // Restrict only this alias, not the exporting module's binding.
      item = std::make_shared<TypecheckItem>(*item);
      item->typeOnlyImport = true;
    }
    ctx->add(name, item);
  };
  if (!stmt->getWhat()) {
    // Case: import foo
    auto name = stmt->as.empty() ? path : stmt->getAs();
    auto e = ctx->forceFind(importVar);
    bind(name, e);
  } else if (cast<IdExpr>(stmt->getWhat()) &&
             cast<IdExpr>(stmt->getWhat())->getValue() == "*") {
    // Case: from foo import *
    seqassert(stmt->getAs().empty(), "renamed star-import");
    // Just copy all symbols from import's context here.
    for (auto &[i, ival] : *(import->ctx)) {
      if (!startswith(i, "_") ||
          (ctx->state.isStdlibLoading &&
           (file->module == "internal.core" || startswith(i, "__")))) {
        // Bootstrap also needs core's private helpers; ordinary star imports
        // continue to exclude private names.
        auto c = ival.front();
        if (c->isConditional() && i.find('.') == std::string::npos)
          c = import->ctx->find(i);
        // Imports should ignore noShadow property
        bind(i, c);
      }
    }
  } else {
    // Case 3: from foo import bar
    auto i = cast<IdExpr>(stmt->getWhat());
    seqassert(i, "not a valid import what expression");
    auto c = relative ? import->ctx->findLocal(i->getValue())
                      : import->ctx->find(i->getValue());
    // Make sure that we are importing an existing global symbol
    const auto filename = IFilesystem::path_t(file->path).filename();
    if (!c && relative && (filename == "__init__.codon" || filename == "__init__.py") &&
        getImportFile(ctx->cache,
                      path.empty() ? i->getValue() : path + "/" + i->getValue(),
                      ctx->getFilename())) {
      // If the package does not export the name, import its submodule instead.
      auto *submodule = stmt->getFrom() ? N<DotExpr>(stmt->getFrom(), i->getValue())
                                        : stmt->getWhat();
      auto relativeImport = N<ImportStmt>(
          submodule, nullptr, std::vector<Param>{}, nullptr,
          stmt->getAs().empty() ? i->getValue() : stmt->getAs(), stmt->getDots());
      resultStmt =
          transform(N<SuiteStmt>(std::vector<Stmt *>{resultStmt, relativeImport}));
      return;
    }
    if (!c && relative && !bareRelativeFrom)
      c = import->ctx->find(i->getValue());
    if (!c)
      E(Error::IMPORT_NO_NAME, i, i->getValue(), file->module);
    if (c->isConditional())
      c = import->ctx->find(i->getValue());
    // Imports should ignore noShadow property
    bind(stmt->getAs().empty() ? i->getValue() : stmt->getAs(), c);
  }
  resultStmt = transform(!resultStmt ? N<SuiteStmt>() : resultStmt); // erase it
}

/// Transform special `from C` and `from python` imports.
/// See @c transformCImport, @c transformCDLLImport and @c transformPythonImport
Stmt *TypecheckVisitor::transformSpecialImport(const ImportStmt *stmt) {
  if (auto fi = cast<IdExpr>(stmt->getFrom())) {
    if (fi->getValue() == "C") {
      auto wi = cast<IdExpr>(stmt->getWhat());
      if (wi && !stmt->isCVar()) {
        // C function imports
        return transformCImport(wi->getValue(), stmt->getArgs(), stmt->getReturnType(),
                                stmt->getAs());
      } else if (wi) {
        // C variable imports
        return transformCVarImport(wi->getValue(), stmt->getReturnType(),
                                   stmt->getAs());
      } else if (auto de = cast<DotExpr>(stmt->getWhat())) {
        // dylib C imports
        return transformCDLLImport(de->getExpr(), de->getMember(), stmt->getArgs(),
                                   stmt->getReturnType(), stmt->getAs(),
                                   !stmt->isCVar());
      }
    } else if (fi->getValue() == "python" && stmt->getWhat()) {
      // Python imports
      return transformPythonImport(stmt->getWhat(), stmt->getArgs(),
                                   stmt->getReturnType(), stmt->getAs());
    }
  }
  return nullptr;
}

/// Transform Dot(Dot(a, b), c...) into "{a, b, c, ...}".
/// Useful for getting import paths.
std::vector<std::string> TypecheckVisitor::getImportPath(Expr *from,
                                                         size_t dots) const {
  std::vector<std::string> components; // Path components
  if (from) {
    for (; cast<DotExpr>(from); from = cast<DotExpr>(from)->getExpr())
      components.push_back(cast<DotExpr>(from)->getMember());
    seqassert(cast<IdExpr>(from), "invalid import statement");
    components.push_back(cast<IdExpr>(from)->getValue());
  }

  // Handle dots (i.e., `..` in `from ..m import x`)
  for (size_t i = 1; i < dots; i++)
    components.emplace_back("..");
  std::ranges::reverse(components);
  return components;
}

/// Transform a C function import.
/// @example
///   `from C import foo(int) -> float as f` ->
///   ```@.c
///      def foo(a1: int) -> float:
///        pass
///      f = foo # if altName is provided```
/// No return type implies void return type. *args is treated as C VAR_ARGS.
Stmt *TypecheckVisitor::transformCImport(const std::string &name,
                                         const std::vector<Param> &args, Expr *ret,
                                         const std::string &altName) {
  std::vector<Param> fnArgs;
  bool hasVarArgs = false;
  for (size_t ai = 0; ai < args.size(); ai++) {
    seqassert(args[ai].getName().empty(), "unexpected argument name");
    seqassert(!args[ai].getDefault(), "unexpected default argument");
    seqassert(args[ai].getType(), "missing type");
    if (cast<EllipsisExpr>(args[ai].getType()) && ai + 1 == args.size()) {
      // C VAR_ARGS support
      hasVarArgs = true;
      fnArgs.emplace_back("*args", nullptr, nullptr);
    } else {
      fnArgs.emplace_back(args[ai].getName().empty() ? fmt::format("a{}", ai)
                                                     : args[ai].getName(),
                          clone(args[ai].getType()), nullptr);
    }
  }
  auto _ = ctx->generateCanonicalName(name); // avoid canonicalName == name
  Stmt *f = N<FunctionStmt>(name, ret ? clone(ret) : N<IdExpr>(StdlibTypes::NoneType),
                            fnArgs, nullptr);
  f->setAttribute(Attr::C);
  if (hasVarArgs)
    f->setAttribute(Attr::CVarArg);
  f = transform(f); // Already in the preamble
  if (!altName.empty()) {
    auto v = ctx->find(altName);
    auto val = ctx->forceFind(name);
    ctx->add(altName, val);
    ctx->remove(name);
  }
  return f;
}

/// Transform a C variable import.
/// @example
///   `from C import foo: int as f` ->
///   ```f: int = "foo"```
Stmt *TypecheckVisitor::transformCVarImport(const std::string &name, Expr *type,
                                            const std::string &altName) {
  auto canonical = ctx->generateCanonicalName(name);
  auto typ = transformType(clone(type));
  auto val = ctx->addVar(
      altName.empty() ? name : altName, canonical,
      std::make_shared<types::LinkType>(extractClassType(typ)->shared_from_this()),
      getTime());
  auto s = N<AssignStmt>(N<IdExpr>(canonical), nullptr, typ);
  s->lhs->setAttribute(Attr::ExprExternVar);
  s->lhs->setType(val->type);
  s->lhs->setDone();
  s->setDone();
  return s;
}

/// Transform a dynamic C import.
/// @example
///   `from C import lib.foo(int) -> float as f` ->
///   `f = _dlsym_c(lib, "foo", Fn=Function[[int], float]); f`
/// The callable adapter preserves the platform C ABI for the loaded pointer.
/// No return type implies void return type.
Stmt *TypecheckVisitor::transformCDLLImport(Expr *dylib, const std::string &name,
                                            const std::vector<Param> &args, Expr *ret,
                                            const std::string &altName,
                                            bool isFunction) {
  Expr *type = nullptr;
  if (isFunction) {
    std::vector<Expr *> fnArgs{N<ListExpr>(),
                               ret ? clone(ret) : N<IdExpr>(StdlibTypes::NoneType)};
    for (const auto &a : args) {
      seqassert(a.getName().empty(), "unexpected argument name");
      seqassert(!a.getDefault(), "unexpected default argument");
      seqassert(a.getType(), "missing type");
      cast<ListExpr>(fnArgs[0])->items.emplace_back(clone(a.getType()));
    }
    type = N<IndexExpr>(N<IdExpr>(StdlibTypes::Function), N<TupleExpr>(fnArgs));
  } else {
    type = clone(ret);
  }

  Expr *c = clone(dylib);
  return transform(N<AssignStmt>(
      N<IdExpr>(altName.empty() ? name : altName),
      N<CallExpr>(N<IdExpr>(isFunction ? "_dlsym_c" : "_dlsym"),
                  std::vector<CallArg>{CallArg(c), CallArg(N<StringExpr>(name)),
                                       CallArg{"Fn", type}})));
}

/// Transform a Python module and function imports.
/// @example
///   `from python import module as f` -> `f = pyobj._import("module")`
///   `from python import lib.foo(int) -> float as f` ->
///   ```def f(a0: int) -> float:
///        f = pyobj._import("lib")._getattr("foo")
///        return float.__from_py__(f(a0))```
/// If a return type is nullptr, the function just returns f (raw pyobj).
Stmt *TypecheckVisitor::transformPythonImport(Expr *what,
                                              const std::vector<Param> &args, Expr *ret,
                                              const std::string &altName) {
  // Get a module name (e.g., os.path)
  auto components = getImportPath(what);

  if (!ret && args.empty()) {
    // Simple import: `from python import foo.bar` -> `bar = pyobj._import("foo.bar")`
    return transform(
        N<AssignStmt>(N<IdExpr>(altName.empty() ? components.back() : altName),
                      N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::PyObject), "_import"),
                                  N<StringExpr>(combine2(components, ".")))));
  }

  // Python function import:
  // `from python import foo.bar(int) -> float` ->
  // ```def bar(a1: int) -> float:
  //      f = pyobj._import("foo")._getattr("bar")
  //      return float.__from_py__(f(a1))```

  // f = pyobj._import("foo")._getattr("bar")
  auto call = N<AssignStmt>(
      N<IdExpr>("f"),
      N<CallExpr>(N<DotExpr>(N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::PyObject), "_import"),
                                         N<StringExpr>(combine2(
                                             components, ".", 0,
                                             static_cast<int>(components.size()) - 1))),
                             "_getattr"),
                  N<StringExpr>(components.back())));
  // f(a1, ...)
  std::vector<Param> params;
  std::vector<Expr *> callArgs;
  for (int i = 0; i < args.size(); i++) {
    params.emplace_back(fmt::format("a{}", i), clone(args[i].getType()), nullptr);
    callArgs.emplace_back(N<IdExpr>(fmt::format("a{}", i)));
  }
  // `return ret.__from_py__(f(a1, ...))`
  auto retType =
      (ret && !cast<NoneExpr>(ret)) ? clone(ret) : N<IdExpr>(StdlibTypes::NoneType);
  auto retExpr = N<CallExpr>(N<DotExpr>(clone(retType), "__from_py__"),
                             N<DotExpr>(N<CallExpr>(N<IdExpr>("f"), callArgs), "p"));
  auto retStmt = N<ReturnStmt>(retExpr);
  // Create a function
  return transform(N<FunctionStmt>(altName.empty() ? components.back() : altName,
                                   retType, params, N<SuiteStmt>(call, retStmt)));
}

/// Import a new file into its own context and wrap its top-level statements into a
/// function to support Python-like runtime import loading.
/// @example
///   ```_import_[I]_done = False
///      def _import_[I]():
///        global [imported global variables]...
///        __name__ = [I]
///        [imported top-level statements]```
Stmt *TypecheckVisitor::transformNewImport(const ImportFile &file) {
  llvm::TimeTraceScope trace("Codon Import", file.path);
  // Use a clean context to parse a new file
  const bool typeOnly = ctx->state.typeOnlyImports;
  auto moduleID = file.module;
  std::ranges::replace(moduleID, '.', '_');
  auto ictx = std::make_shared<TypeContext>(ctx->cache, file.path);
  ictx->state.isStdlibLoading = ctx->state.isStdlibLoading && !typeOnly;
  ictx->setModule(file);
  auto &import = ctx->cache->imports[file.path];
  import.update(file.module, ictx);
  import.loadedAtToplevel =
      !typeOnly && getImport(ctx->getModuleInfo().path)->loadedAtToplevel &&
      (ctx->state.isStdlibLoading || (ctx->isGlobal() && ctx->state.blockLevel == 0));
  auto importVar = import.importVar =
      getTemporaryVar(fmt::format("import_{}", moduleID));
  LOG_REALIZE("[import] initializing {} (location: {}, toplevel: {})", importVar,
              file.path, import.loadedAtToplevel);

  // __name__ = [import name]
  Stmt *n = nullptr;
  if (file.module != "internal.core") {
    // str is not defined when loading internal.core; __name__ is not needed anyway
    n = N<SuiteStmt>(N<AssignStmt>(N<IdExpr>("__name__"),
                                   N<StringExpr>(ictx->getModuleInfo().module)),
                     N<AssignStmt>(N<IdExpr>("__file__"),
                                   N<StringExpr>(ictx->getModuleInfo().path)));
    ctx->addBlock();
    preamble->addStmt(transform(
        N<AssignStmt>(N<IdExpr>(importVar),
                      N<CallExpr>(N<IdExpr>(StdlibTypes::Import + ".__new__"), N<BoolExpr>(false),
                                  N<StringExpr>(file.path), N<StringExpr>(file.module)),
                      N<IdExpr>(StdlibTypes::Import))));
    auto val = ctx->forceFind(importVar);
    ctx->popBlock();
    val->blockLevel = 0;
    val->baseName = "";
    val->moduleName = MODULE_MAIN;
    val->time = 0;
    getImport(STDLIB_IMPORT)->ctx->addToplevel(importVar, val);
    registerGlobal(val->getName());
  }
  auto nodeOrErr = parseFile(ctx->cache, file.path);
  if (!nodeOrErr)
    throw exc::ParserException(nodeOrErr.takeError());
  n = N<SuiteStmt>(n, *nodeOrErr);
  auto tv = TypecheckVisitor(ictx, preamble);
  if (auto err = ScopingVisitor::apply(ctx->cache, n, &ictx->state.globalShadows,
                                       !ictx->state.isStdlibLoading))
    throw exc::ParserException(std::move(err));

  if (!ctx->cache->errors.empty())
    throw exc::ParserException(ctx->cache->errors);
  tv.preregisterClasses(n);
  // Add comment to the top of import for easier dump inspection
  auto comment =
      N<CommentStmt>(fmt::format("import: {} at {}", file.module, file.path));
  auto suite = N<SuiteStmt>(comment, n);

  if (ictx->state.isStdlibLoading) {
    // When loading the standard library, imports are not wrapped.
    // We assume that the standard library has no recursive imports and that all
    // statements are executed before the user-provided code.
    return tv.transform(suite);
  } else {
    // Generate import identifier
    auto stmts = N<SuiteStmt>();
    auto ret = N<ReturnStmt>();
    ret->setAttribute(Attr::Internal); // do not trigger toplevel ReturnStmt error
    stmts->addStmt(N<IfStmt>(N<DotExpr>(N<IdExpr>(importVar), "loaded"), ret));
    stmts->addStmt(N<ExprStmt>(
        N<CallExpr>(N<IdExpr>(StdlibTypes::Import + "._set_loaded"),
                    N<CallExpr>(N<IdExpr>(StdlibTypes::PtrOf), N<IdExpr>(importVar)))));
    stmts->addStmt(suite);

    // Wrap all imported top-level statements into a function.
    auto fnName = fmt::format("{}_call", importVar);
    Stmt *fn = N<FunctionStmt>(fnName, N<IdExpr>(StdlibTypes::NoneType),
                               std::vector<Param>{}, stmts);
    fn = tv.transform(fn);
    tv.realize(ictx->forceFind(fnName)->getType());
    preamble->addStmt(fn);
  }
  return nullptr;
}

} // namespace codon::ast

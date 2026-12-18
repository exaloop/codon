// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "cache.h"

#include <algorithm>
#include <chrono>
#include <ranges>
#include <string>
#include <vector>

#include "codon/cir/llvm/llvm.h"
#include "codon/cir/pyextension.h"
#include "codon/cir/util/irtools.h"
#include "codon/compiler/compiler.h"
#include "codon/parser/common.h"
#include "codon/parser/peg/peg.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/translate/translate.h"
#include "codon/parser/visitors/typecheck/ctx.h"
#include "codon/parser/visitors/typecheck/typecheck.h"

namespace codon::ast {

const std::string VAR_ARGV = getMangledVar("", "__argv__");
const std::string VAR_ARGC = getMangledVar("", "__argc__");
const std::string FN_OPTIONAL_UNWRAP =
    getMangledFunc("std.internal.types.optional", "unwrap");

Cache::Cache(std::vector<ASTNodePtr> &nodes, std::string argv0,
             const std::shared_ptr<IFilesystem> &fs,
             std::pmr::memory_resource *nodeStorage)
    : fs(fs), _nodes(&nodes), _nodeStorage(nodeStorage) {
  if (!this->fs) {
    this->fs = std::make_shared<Filesystem>(argv0);
  }
  typeCtx = std::make_shared<TypeContext>(this, ".root");
}

std::string Cache::getTemporaryVar(const std::string &prefix, char sigil) {
  auto n = fmt::format("{}{}_{}", sigil ? fmt::format("{}_", sigil) : "", prefix,
                       ++varCount);
  return n;
}

std::string Cache::rev(const std::string &s) {
  auto i = reverseIdentifierLookup.find(s);
  if (i != reverseIdentifierLookup.end())
    return i->second;
  seqassertn(false, "'{}' has no non-canonical name", s);
  return "";
}

SrcInfo Cache::generateSrcInfo() {
  return {FILE_GENERATED, generatedSrcInfoCount, generatedSrcInfoCount++, 0};
}

std::string Cache::getContent(const SrcInfo &info) {
  auto i = imports.find(info.file);
  if (i == imports.end())
    return "";
  int line = info.line - 1;
  if (line < 0 || line >= i->second.content.size())
    return "";
  auto s = i->second.content[line];
  int col = info.col - 1;
  if (col < 0 || col >= s.size())
    return "";
  int len = info.len;
  return s.substr(col, len);
}

Cache::Class *Cache::getClass(const types::ClassType *type) {
  auto name = type->name;
  return in(classes, name);
}

std::string Cache::getMethod(types::ClassType *typ, const std::string &member) {
  if (auto cls = getClass(typ)) {
    if (auto t = in(cls->methods, member))
      return *t;
  }
  seqassertn(false, "cannot find '{}' in '{}'", member, typ->name);
  return "";
}

types::ClassType *Cache::findClass(const std::string &name) const {
  auto f = typeCtx->find(name);
  if (f && f->isType())
    return f->getType()->getClass()->generics[0].getType()->getClass();
  return nullptr;
}

types::FuncType *Cache::findFunction(const std::string &name) const {
  auto f = typeCtx->find(name);
  if (f && f->type && f->isFunc())
    return f->type->getFunc();
  f = typeCtx->find(name + ":0");
  if (f && f->type && f->isFunc())
    return f->type->getFunc();
  return nullptr;
}

types::FuncType *Cache::findMethod(types::ClassType *typ, const std::string &member,
                                   const std::vector<types::Type *> &args) const {
  auto f = TypecheckVisitor(typeCtx).findBestMethod(typ, member, args);
  return f;
}

ir::Type *Cache::realizeType(types::ClassType *type,
                             const std::vector<types::TypePtr> &generics) {
  auto tv = TypecheckVisitor(typeCtx);
  if (auto rtv = tv.realize(tv.instantiateType(type, castVectorPtr(generics)))) {
    return classes[rtv->getClass()->name]
        .realizations[rtv->getClass()->realizedName()]
        ->ir;
  }
  return nullptr;
}

static void translatePendingRealizations(Cache &cache) {
  if (cache.pendingRealizations.empty())
    return;

  // translateStmts initializes globals, visits its argument, then visits every
  // cached function to translate any remaining specializations. Preserve the
  // first visit without repeating that sweep for each entry it already consumed.
  auto *first = cache.functions.at(cache.pendingRealizations.begin()->first).ast;
  TranslateVisitor(cache.codegenCtx).translateStmts(first);
}

ir::Func *Cache::realizeFunction(types::FuncType *type,
                                 const std::vector<types::TypePtr> &args,
                                 const std::vector<types::TypePtr> &generics,
                                 types::ClassType *parentClass) {
  auto tv = TypecheckVisitor(typeCtx);
  auto t = tv.instantiateType(type, parentClass);
  if (args.size() != t->size() + 1)
    return nullptr;
  types::Type::Unification undo;
  if (t->getRetType()->unify(args[0].get(), &undo) < 0) {
    undo.undo();
    return nullptr;
  }
  for (int gi = 1; gi < args.size(); gi++) {
    undo = types::Type::Unification();
    if ((*t)[gi - 1]->unify(args[gi].get(), &undo) < 0) {
      undo.undo();
      return nullptr;
    }
  }
  if (!generics.empty()) {
    if (generics.size() != t->funcGenerics.size())
      return nullptr;
    for (int gi = 0; gi < generics.size(); gi++) {
      undo = types::Type::Unification();
      if (t->funcGenerics[gi].type->unify(generics[gi].get(), &undo) < 0) {
        undo.undo();
        return nullptr;
      }
    }
  }
  ir::Func *f = nullptr;
  if (auto rtv = tv.realize(t.get())) {
    auto realization =
        functions[rtv->getFunc()->getFuncName()].realizations.at(rtv->realizedName());
    bool checkInitialization =
        tv.getUnmangledName(rtv->getFunc()->getFuncName()) == "__init__";
    realization->checkInitialization |= checkInitialization;
    if (!pendingRealizations.empty() || checkInitialization)
      tv.prepareVTables();
    translatePendingRealizations(*this);
    f = functions[rtv->getFunc()->ast->getName()].realizations[rtv->realizedName()]->ir;
  }
  return f;
}

ir::Type *Cache::makeTuple(const std::vector<types::TypePtr> &types) {
  auto tv = TypecheckVisitor(typeCtx);
  auto t = tv.instantiateType(tv.generateTuple(types.size()), castVectorPtr(types));
  return realizeType(t->getClass(), types);
}

ir::Type *Cache::makeFunction(const std::vector<types::TypePtr> &types) {
  auto tv = TypecheckVisitor(typeCtx);
  seqassertn(!types.empty(), "types must have at least one argument");

  std::vector<types::Type *> tt;
  for (size_t i = 1; i < types.size(); i++)
    tt.emplace_back(types[i].get());
  const auto &ret = types[0];
  auto argType = tv.instantiateType(tv.generateTuple(types.size() - 1), tt);
  auto ft =
      realizeType(tv.getStdLibType(StdlibTypes::Function)->getClass(), {argType, ret});
  return ft;
}

ir::Type *Cache::makeUnion(const std::vector<types::TypePtr> &types) {
  auto tv = TypecheckVisitor(typeCtx);
  auto argType =
      tv.instantiateType(tv.generateTuple(types.size()), castVectorPtr(types));
  return realizeType(tv.getStdLibType(StdlibTypes::Union)->getClass(), {argType});
}

size_t Cache::getRealizationId(types::ClassType *type) {
  auto cv = TypecheckVisitor(typeCtx).getClassRealization(type);
  return cv->id;
}

std::vector<size_t> Cache::getBaseRealizationIds(types::ClassType *type) {
  auto r = TypecheckVisitor(typeCtx).getClassRealization(type);
  std::vector<size_t> baseIds;
  for (const auto &t : r->bases) {
    baseIds.push_back(getRealizationId(t.get()));
  }
  return baseIds;
}

std::vector<size_t> Cache::getChildRealizationIds(types::ClassType *type) {
  auto cv = TypecheckVisitor(typeCtx).getClassRealization(type);
  auto parentId = cv->id;
  std::vector<size_t> childIds;
  for (const auto &[_, c] : classes) {
    for (const auto &[_, r] : c.realizations) {
      for (const auto &t : r->bases) {
        if (getRealizationId(t.get()) == parentId) {
          childIds.push_back(r->id);
          break;
        }
      }
    }
  }
  return childIds;
}

std::vector<ir::SeriesFlow *> Cache::parseCode(const std::string &code) {
  auto nodeOrErr = ast::parseCode(this, "<internal>", code, /*startLine=*/0);
  if (!nodeOrErr)
    throw exc::ParserException(nodeOrErr.takeError());
  auto sctx = imports[MAIN_IMPORT].ctx;
  if (auto err = ast::ScopingVisitor::apply(this, *nodeOrErr, &sctx->globalShadows))
    throw exc::ParserException(std::move(err));
  auto node = ast::TypecheckVisitor::apply(sctx, *nodeOrErr);
  ast::TypecheckVisitor(sctx).prepareVTables();

  // New imports emit module initialization statements, so use empty block.
  auto *block = module->Nr<ir::SeriesFlow>("parsed");
  {
    auto oldSeries = codegenCtx->series;
    auto oldBases = codegenCtx->bases;
    auto restore = llvm::make_scope_exit([&] {
      codegenCtx->series = std::move(oldSeries);
      codegenCtx->bases = std::move(oldBases);
    });
    codegenCtx->series = {block};
    codegenCtx->bases = {codegenCtx->mainFunc};
    ast::TranslateVisitor(codegenCtx).translateStmts(node);
  }

  // Module::parseCode discards the returned block, so attach initialization to
  // main (or the current JIT cell), after the runtime preamble and before users
  // can call the newly parsed helpers. Definitions alone leave main unchanged.
  if (block->begin() != block->end()) {
    auto *body = ir::cast<ir::SeriesFlow>(codegenCtx->mainFunc->getBody());
    auto pos = std::find(body->begin(), body->end(), codegenCtx->mainUserStart);
    body->insert(pos, block);
  }
  return {block};
}

std::vector<std::shared_ptr<types::ClassType>>
Cache::mergeC3(std::vector<std::vector<types::TypePtr>> &seqs) {
  // Reference: https://www.python.org/download/releases/2.3/mro/
  std::vector<std::shared_ptr<types::ClassType>> result;
  for (size_t i = 0;; i++) {
    bool found = false;
    std::shared_ptr<types::ClassType> cand = nullptr;
    for (auto &seq : seqs) {
      if (seq.empty())
        continue;
      found = true;
      bool nothead = false;
      for (auto &s : seqs)
        if (!s.empty()) {
          bool in = false;
          for (size_t j = 1; j < s.size(); j++) {
            if ((in |= (seq[0]->is(s[j]->getClass()->name))))
              break;
          }
          if (in) {
            nothead = true;
            break;
          }
        }
      if (!nothead) {
        cand = std::dynamic_pointer_cast<types::ClassType>(seq[0]);
        break;
      }
    }
    if (!found)
      return result;
    if (!cand)
      return {};
    result.push_back(cand);
    for (auto &s : seqs)
      if (!s.empty() && cand->is(s[0]->getClass()->name)) {
        s.erase(s.begin());
      }
  }
  return result;
}

/**
 * Generate Python bindings for Cython-like access.
 */
void Cache::populatePythonModule() {
  using namespace ast;

  const std::string CYTHON_ITER = "_PyWrap.IterWrap";

  if (!compiler->getOptions()->pyext)
    return;
  if (!pyModule)
    pyModule = std::make_shared<ir::PyModule>();

  LOG_USER("[py] ====== module generation =======");
  auto tv = TypecheckVisitor(typeCtx);
  auto clss = classes; // needs copy as below fns can mutate this
  for (const auto &cn : clss | std::views::keys) {
    auto py = tv.cythonizeClass(cn);
    if (!py.name.empty())
      pyModule->types.push_back(py);
  }

  // Handle __iternext__ wrappers
  for (const auto &cn : classes[CYTHON_ITER].realizations | std::views::keys) {
    auto py = tv.cythonizeIterator(cn);
    pyModule->types.push_back(py);
  }

  auto fns = functions; // needs copy as below fns can mutate this
  for (const auto &fn : fns | std::views::keys) {
    auto py = tv.cythonizeFunction(fn);
    if (!py.name.empty())
      pyModule->functions.push_back(py);
  }

  tv.prepareVTables();
  translatePendingRealizations(*this);
}

namespace StdlibTypes {
const std::string Any = getMangledClass("", "Any");
const std::string Array = getMangledClass("", "Array");
const std::string BaseException =
    getMangledClass("std.internal.types.error", "BaseException");
const std::string Bool = ".bool";
const std::string Callable = ".Callable";
const std::string Capsule = ".Capsule";
const std::string Complex = getMangledClass("std.internal.types.complex", "complex");
const std::string Complex64 =
    getMangledClass("std.internal.types.complex", "complex64");
const std::string Coroutine = ".Coroutine";
const std::string Dict = getMangledVar("", "Dict");
const std::string Float = ".float";
const std::string Float16 = ".float16";
const std::string Float32 = ".float32";
const std::string Float128 = ".float128";
const std::string BFloat16 = ".bfloat16";
const std::string Function = ".Function";
const std::string Generator = ".Generator";
const std::string Int = ".Int";
const std::string Int64 = ".Int[64]";
const std::string List = getMangledClass("std.internal.types.collections.list", "List");
const std::string FixedDict = ".FixedDict";
const std::string LiteralTuple = ".LiteralTuple";
const std::string NDArray = getMangledClass("std.numpy.ndarray", "ndarray");
const std::string NoneType = ".NoneType";
const std::string Object = ".object";
const std::string Optional = ".Optional";
const std::string Ptr = ".Ptr";
const std::string PyError = getMangledClass("std.internal.python", "PyError");
const std::string Range = getMangledClass("std.internal.types.range", "range");
const std::string Set = getMangledClass("std.internal.types.collections.set", "Set");
const std::string Slice = getMangledClass("std.internal.types.slice", "Slice");
const std::string String = ".str";
const std::string ThreadLocal = getMangledClass("std.threading", "ThreadLocal");
const std::string Tuple = ".Tuple";
const std::string Type = ".type";
const std::string TypeWrap = ".TypeWrap";
const std::string UInt = ".UInt";
const std::string UInt8 = ".UInt[8]";
const std::string Union = ".Union";
const std::string UnrealizedType = ".unrealized_type";
const std::string Vec = getMangledClass("std.simd", "Vec");

const std::string AsyncGenerator = ".AsyncGenerator";
const std::string ByRef = ".ByRef";
const std::string Bytes = ".bytes";
const std::string ByVal = ".ByVal";
const std::string CallableTrait = ".CallableTrait";
const std::string ClassVar = ".ClassVar";
const std::string Ellipsis = ".ellipsis";
const std::string HasAttr = ".hasattr";
const std::string HasAttrDynamic = ".hasattr_dynamic";
const std::string GetAttr = "._getattr";
const std::string SetAttr = ".setattr";
const std::string CompileError = ".compile_error";
const std::string Import = ".Import";
const std::string Internal = ".__internal__";
const std::string InternalArray = ".__array__";
const std::string IsInstance = ".isinstance";
const std::string IsSubclass = ".issubclass";
const std::string Literal = ".Literal";
const std::string LiteralBool = ".Literal.bool";
const std::string LiteralInt = ".Literal.Int[64]";
const std::string LiteralStr = ".Literal.str";
const std::string Magic = ".__magic__";
const std::string NTuple = ".__NTuple__";
const std::string Overload = ".overload";
const std::string Partial = ".Partial";
const std::string PtrOf = ".__ptr__";
const std::string PyObject = ".pyobj";
const std::string RTTIType = ".RTTIType";
const std::string Super = ".super";
const std::string SuperF = ".superf";
const std::string SuperType = ".Super";
const std::string TypeInfo = getMangledClass("", "TypeInfo");
const std::string TypeTrait = ".TypeTrait";
}; // namespace StdlibTypes

} // namespace codon::ast

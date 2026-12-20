// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "typecheck.h"

#include <algorithm>
#include <fmt/format.h>
#include <memory>
#include <utility>
#include <vector>

#include "codon/compiler/compiler.h"
#include "codon/parser/ast.h"
#include "codon/parser/common.h"
#include "codon/parser/visitors/scoping/scoping.h"
#include "codon/parser/visitors/typecheck/ctx.h"

using namespace codon::error;

namespace codon::ast {

using namespace types;

void TypecheckVisitor::NarrowingScope::commit(TypeContext::NarrowingMap result,
                                              const Stmt *stmtForEffect) {
  committed = true;
  ctx->state.activeStmtEffect = outerEffect;
  auto eff = diffNarrowings(base, result, /*trackAdded=*/stmtForEffect != nullptr);
  if (outerUndo) {
    // Nested control flow can replace the whole environment at a join.
    for (const auto &[path, fact] : base)
      outerUndo->try_emplace(path, fact);
    for (const auto &[path, fact] : result)
      outerUndo->try_emplace(path, TypeContext::NarrowingFact{});
  }
  ctx->state.narrowings = std::move(result);
  if (!eff.empty()) {
    if (outerEffect)
      outerEffect->mergeFrom(eff);
    else if (stmtForEffect)
      ctx->state.stmtEffects[stmtForEffect].mergeFrom(eff);
  }
}

void TypecheckVisitor::setConditionFacts(const Expr *cond, Expr *subject,
                                         types::Type *onTrue, types::Type *onFalse) {
  // records onTrue/onFalse narrowing facts for a condition expression
  if (!cond || !subject)
    return;
  bool imm = false;
  auto path = extractNarrowingPath(subject, &imm);
  if (!path)
    return;
  TypeContext::ConditionFacts cf;
  if (onTrue && onTrue->canRealize())
    cf.onTrue[*path] = {onTrue->shared_from_this(), false, imm};
  if (onFalse && onFalse->canRealize())
    cf.onFalse[*path] = {onFalse->shared_from_this(), false, imm};
  if (!cf.empty())
    ctx->state.condFacts[cond] = std::move(cf);
}

void TypecheckVisitor::intersectNarrowings(TypeContext::NarrowingMap &acc,
                                           const TypeContext::NarrowingMap &branch) {
  // intersects acc with branch (keeping common paths, propagating stale)
  for (auto it = acc.begin(); it != acc.end();) {
    auto bit = branch.find(it->first);
    if (bit == branch.end() || !it->second.sameTarget(bit->second)) {
      it = acc.erase(it);
    } else {
      it->second.stale |= bit->second.stale;
      it->second.immutablePath &= bit->second.immutablePath;
      ++it;
    }
  }
}

TypeContext::NarrowingMap TypecheckVisitor::mergeBranchNarrowings(
    const TypeContext::NarrowingMap &base, const TypeContext::NarrowingMap &branchA,
    bool exitsA, const TypeContext::NarrowingMap &branchB, bool exitsB) {
  // joins two control-flow branches accounting for early-exiting branches
  // (exitsA/exitsB)
  if (exitsA && !exitsB)
    return branchB;
  if (exitsB && !exitsA)
    return branchA;
  auto merged = base;
  intersectNarrowings(merged, branchA);
  intersectNarrowings(merged, branchB);
  return merged;
}

TypeContext::StmtNarrowingEffect
TypecheckVisitor::diffNarrowings(const TypeContext::NarrowingMap &before,
                                 const TypeContext::NarrowingMap &after,
                                 bool trackAdded) {
  // computes StmtNarrowingEffect (killed, callsOccurred, optional added) between two
  // narrowing maps
  TypeContext::StmtNarrowingEffect eff;
  for (const auto &[path, oldFact] : before) {
    auto it = after.find(path);
    if (it == after.end()) {
      eff.killed.push_back(path);
    } else if (it->second.stale && !oldFact.stale) {
      eff.callsOccurred = true;
    }
  }
  if (trackAdded) {
    for (const auto &[path, newFact] : after) {
      auto it = before.find(path);
      if (it == before.end() || !it->second.sameTarget(newFact)) {
        eff.added[path] = newFact;
      }
    }
  }
  return eff;
}

TypeContext::ConditionFacts TypecheckVisitor::combineLogicalConditionFacts(
    bool isAnd, const TypeContext::ConditionFacts &lf,
    const TypeContext::ConditionFacts &rf, const TypeContext::NarrowingMap &afterRhs) {
  // merges LHS/RHS ConditionFacts for short-circuit && and ||
  auto intersectFacts = [](const TypeContext::NarrowingMap &a,
                           const TypeContext::NarrowingMap &b) {
    TypeContext::NarrowingMap out;
    for (const auto &[path, fa] : a) {
      if (auto bit = b.find(path); bit != b.end()) {
        if (fa.sameTarget(bit->second)) {
          auto merged = fa;
          merged.stale = fa.stale || bit->second.stale;
          merged.immutablePath &= bit->second.immutablePath;
          out[path] = std::move(merged);
        }
      }
    }
    return out;
  };
  auto unionSurviving = [&](const TypeContext::NarrowingMap &lhs,
                            const TypeContext::NarrowingMap &rhs) {
    TypeContext::NarrowingMap out;
    for (const auto &[path, _] : lhs) {
      if (auto aft = afterRhs.find(path); aft != afterRhs.end())
        out[path] = aft->second;
    }
    for (const auto &[path, f] : rhs)
      out[path] = f;
    return out;
  };
  TypeContext::ConditionFacts combined;
  if (isAnd) {
    combined.onTrue = unionSurviving(lf.onTrue, rf.onTrue);
    combined.onFalse = intersectFacts(lf.onFalse, rf.onFalse);
  } else {
    combined.onTrue = intersectFacts(lf.onTrue, rf.onTrue);
    combined.onFalse = unionSurviving(lf.onFalse, rf.onFalse);
  }
  return combined;
}

std::optional<TypeContext::NarrowingPath>
TypecheckVisitor::extractNarrowingPath(Expr *e, bool *immutableOut) const {
  if (!e)
    return std::nullopt;

  auto unwrapExpr = [](Expr *cur) -> Expr * {
    while (cur) {
      if (auto *se = cast<StmtExpr>(cur)) {
        cur = se->getExpr();
        continue;
      }
      if (auto *ce = cast<CallExpr>(cur); ce && !ce->empty()) {
        auto *id = cast<IdExpr>(ce->getExpr());
        if (id && id->getType() && id->getType()->getFunc()) {
          const auto &fn = id->getType()->getFunc()->getFuncName();
          if (isNarrowingExtractor(fn) ||
              startswith(fn, getMangledMethod("", StdlibTypes::Capsule, "_get"))) {
            cur = (*ce)[0].getExpr();
            continue;
          }
        }
      }
      break;
    }
    return cur;
  };

  std::vector<std::string> fields;
  std::vector<Expr *> receivers;
  Expr *cur = unwrapExpr(e); // remove all extractors and StmtExpr wrappers
  while (auto *dot = cast<DotExpr>(cur)) {
    fields.push_back(dot->getMember());
    receivers.push_back(dot->getExpr());
    cur = unwrapExpr(dot->getExpr());
  }
  auto *id = cast<IdExpr>(cur);
  if (!id)
    return std::nullopt; // not needed for anything that's not a simple chain
  auto val = ctx->find(id->getValue(), getTime());
  if (!val)
    val = ctx->find(id->getValue());
  if (!val || !val->isVar())
    return std::nullopt;

  std::ranges::reverse(fields);
  if (immutableOut) {
    bool imm = !val->isGlobal() && !val->getType()->is(StdlibTypes::Capsule);
    for (auto *recv : receivers) {
      if (!imm)
        break;
      auto *cls = recv->getClassType();
      if (!cls || !cls->isRecord())
        imm = false;
    }
    *immutableOut = imm;
  }
  return TypeContext::NarrowingPath{val->canonicalName, std::move(fields)};
}

TypeContext::ConditionFacts TypecheckVisitor::extractConditionFacts(Expr *e) {
  if (!e)
    return {};
  if (auto it = ctx->state.condFacts.find(e); it != ctx->state.condFacts.end())
    return it->second;
  if (auto *head = getHeadExpr(e); head != e) {
    if (auto it = ctx->state.condFacts.find(head); it != ctx->state.condFacts.end())
      return it->second;
  }
  // Optional truthiness: `if x:` / `if (x := expr):` guarantees `x is not None`.
  auto *head = getHeadExpr(e);
  auto *cls = head ? head->getClassType() : nullptr;
  if (cls && cls->is(StdlibTypes::Optional) && cls->canRealize()) {
    auto *inner = extractClassGeneric(cls)->getClass();
    if (inner && !inner->is(StdlibTypes::NoneType) && inner->canRealize()) {
      bool imm = false;
      if (auto path = extractNarrowingPath(e, &imm)) {
        TypeContext::ConditionFacts facts;
        facts.onTrue[*path] = {inner->shared_from_this(), false, imm};
        // If inner type has no custom __bool__, bool(opt) is strictly equivalent to
        // `opt is not None`, so `not opt` implies `opt is None`.
        if (findMethod(inner, "__bool__").empty()) {
          facts.onFalse[*path] = {
              getStdLibType(StdlibTypes::NoneType)->shared_from_this(), false, imm};
        }
        return facts;
      }
    }
  }
  // Direct bound calls to Any._isinstance / Optional._isinstance / RTTIType._isinstance
  if (auto *ce = cast<CallExpr>(head); ce && !ce->empty()) {
    if (auto *fn =
            ce->getExpr()->getType() ? ce->getExpr()->getType()->getFunc() : nullptr) {
      const auto &fnName = fn->getFuncName();
      static const auto anyIsInst =
          getMangledMethod("", StdlibTypes::Any, "_isinstance");
      static const auto optIsInst =
          getMangledMethod("", StdlibTypes::Optional, "_isinstance");
      static const auto rttiIsInst =
          getMangledMethod("", StdlibTypes::RTTIType, "_isinstance");
      if (startswith(fnName, anyIsInst) || startswith(fnName, optIsInst) ||
          startswith(fnName, rttiIsInst)) {
        auto *objExpr = (*ce)[0].getExpr();
        auto *objCls = objExpr ? extractClassType(objExpr) : nullptr;
        Type *targetType = nullptr;
        if (ce->size() >= 2 && (*ce)[1].getExpr() && isTypeExpr((*ce)[1].getExpr())) {
          targetType = extractType((*ce)[1].getExpr());
        } else if (!fn->funcGenerics.empty()) {
          // Reordered _isinstance calls retain only the receiver at runtime.
          targetType = fn->funcGenerics.front().getType();
        }
        if (objCls && objCls->canRealize() && targetType && targetType->canRealize()) {
          bool imm = false;
          if (auto path = extractNarrowingPath(objExpr, &imm)) {
            TypeContext::ConditionFacts facts;
            facts.onTrue[*path] = {targetType->shared_from_this(), false, imm};
            if (objCls->is(StdlibTypes::Optional) &&
                targetType->is(StdlibTypes::NoneType)) {
              if (auto *inner = extractClassGeneric(objCls)->getClass();
                  inner && !inner->is(StdlibTypes::NoneType) && inner->canRealize()) {
                facts.onFalse[*path] = {inner->shared_from_this(), false, imm};
              }
            }
            return facts;
          }
        }
      }
    }
  }
  return {};
}

Expr *TypecheckVisitor::applyNarrowingRead(Expr *e,
                                           const TypeContext::NarrowingPath &path) {
  if (!e || ctx->state.suppressNarrowing || e->hasAttribute(Attr::ExprNoNarrow))
    return nullptr;
  auto it = ctx->state.narrowings.find(path);
  if (it == ctx->state.narrowings.end())
    return nullptr;
  const auto &fact = it->second;
  if (!fact.targetType || !fact.targetType->canRealize() ||
      fact.targetType->is(StdlibTypes::NoneType))
    return nullptr;

  auto *curCls = extractClassType(e);
  if (!curCls || !curCls->canRealize())
    return nullptr;
  // Already done!
  if (curCls->realizedName() == fact.targetType->realizedName())
    return nullptr;

  e->setAttribute(Attr::ExprNoNarrow);
  if (auto *head = getHeadExpr(e); head != e)
    head->setAttribute(Attr::ExprNoNarrow);

  auto *targetId = N<IdExpr>(fact.targetType->realizedName());
  const bool checked = fact.stale || ctx->cache->compiler->getOptions()->debug;
  Expr *wrapped = nullptr;
  if (curCls->is(StdlibTypes::Optional)) {
    auto *inner = extractClassGeneric(curCls)->getClass();
    bool sameAsInner =
        inner && inner->realizedName() == fact.targetType->realizedName();
    if (!checked) {
      if (sameAsInner) {
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__val__")), e);
      } else {
        // e.g., Optional[Base] -> Derived or Optional[Any] -> int
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "_getinstance")), e,
            targetId);
      }
    } else {
      if (sameAsInner) {
        wrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__unwrap__")), e);
      } else {
        Expr *unwrapped = N<CallExpr>(
            N<IdExpr>(getMangledMethod("", StdlibTypes::Optional, "__unwrap__")), e);
        if (inner && inner->is(StdlibTypes::Any)) {
          wrapped =
              N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "__cast__")),
                          unwrapped, targetId);
        } else if (inner && inner->getUnion()) {
          wrapped = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get"),
                                unwrapped, targetId);
        } else {
          wrapped = N<CallExpr>(
              N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_cast")),
              unwrapped, targetId);
        }
      }
    }
  } else if (curCls->is(StdlibTypes::Any)) {
    if (!checked) {
      wrapped =
          N<CallExpr>(N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "_getinstance")),
                      e, targetId);
    } else {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::Any, "__cast__")), e, targetId);
    }
  } else if (curCls->getUnion()) {
    bool directMember = false; // false if we have subclasses or Anys there
    for (auto *m : curCls->getUnion()->getRealizationTypes()) {
      if (m->realizedName() == fact.targetType->realizedName()) {
        directMember = true;
        break;
      }
    }
    if (!checked && directMember) {
      wrapped = N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get_data"), e,
                            targetId);
    } else {
      wrapped =
          N<CallExpr>(N<DotExpr>(N<IdExpr>(StdlibTypes::Union), "_get"), e, targetId);
    }
  } else if (getClass(curCls)->hasRTTI() && fact.targetType->getClass() &&
             getClass(fact.targetType->getClass())->hasRTTI()) {
    if (!checked) {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_getinstance")), e,
          targetId);
    } else {
      wrapped = N<CallExpr>(
          N<IdExpr>(getMangledMethod("", StdlibTypes::RTTIType, "_cast")), e, targetId);
    }
  } else {
    return nullptr;
  }

  wrapped->setSrcInfo(e->getSrcInfo());
  auto *res = transform(wrapped);
  if (res)
    res->setAttribute(Attr::AutoGenerated);
  return res;
}

void TypecheckVisitor::applyNarrowingFacts(const TypeContext::NarrowingMap &facts) {
  for (const auto &[path, fact] : facts) {
    ctx->state.rememberPath(path);
    ctx->state.narrowings[path] = fact;
  }
}

void TypecheckVisitor::killNarrowingPath(const TypeContext::NarrowingPath &path) {
  auto &facts = ctx->state.narrowings;
  for (auto it = facts.lower_bound(path); it != facts.end() && path.isPrefixOf(it->first);) {
    ctx->state.rememberPath(it->first);
    it = facts.erase(it);
  }
  if (ctx->state.activeStmtEffect)
    ctx->state.activeStmtEffect->killed.push_back(path);
}

void TypecheckVisitor::killNarrowingField(const std::string &field) {
  for (auto &[path, fact] : ctx->state.narrowings) {
    if (!fact.immutablePath && !fact.stale && path.hasField(field)) {
      ctx->state.rememberPath(path);
      fact.stale = true;
    }
  }
  if (ctx->state.activeStmtEffect)
    ctx->state.activeStmtEffect->killedFields.push_back(field);
}

void TypecheckVisitor::downgradeNarrowingsOnCall() {
  for (auto &[path, fact] : ctx->state.narrowings) {
    if (!fact.immutablePath && !fact.stale) {
      ctx->state.rememberPath(path);
      fact.stale = true;
    }
  }
  if (ctx->state.activeStmtEffect)
    ctx->state.activeStmtEffect->callsOccurred = true;
}

void TypecheckVisitor::applyStmtEffect(const TypeContext::StmtNarrowingEffect &eff) {
  for (const auto &p : eff.killed)
    killNarrowingPath(p);
  for (const auto &f : eff.killedFields)
    killNarrowingField(f);
  if (eff.callsOccurred)
    downgradeNarrowingsOnCall();
  applyNarrowingFacts(eff.added);
  if (ctx->state.activeStmtEffect) {
    for (const auto &[p, f] : eff.added)
      ctx->state.activeStmtEffect->added[p] = f;
  }
}

Expr *TypecheckVisitor::peelNarrowingRead(Expr *e) {
  auto *ce = cast<CallExpr>(e);
  if (!ce || !ce->hasAttribute(Attr::AutoGenerated) || ce->empty())
    return nullptr;
  Expr *cur = (*ce)[0].getExpr();
  while (cur && !cur->hasAttribute(Attr::ExprNoNarrow)) {
    auto *inner = cast<CallExpr>(cur);
    if (!inner || inner->empty())
      return nullptr;
    cur = (*inner)[0].getExpr();
  }
  return (cur && cur->hasAttribute(Attr::ExprNoNarrow)) ? cur : nullptr;
}

bool TypecheckVisitor::isNarrowingExtractor(const std::string &fnName,
                                            bool includeRTTI) {
  static const std::string kOptVal =
      getMangledMethod("", StdlibTypes::Optional, "__val__");
  static const std::string kOptUnwrap =
      getMangledMethod("", StdlibTypes::Optional, "__unwrap__");
  static const std::string kOptGetInst =
      getMangledMethod("", StdlibTypes::Optional, "_getinstance");
  static const std::string kAnyUnwrap =
      getMangledMethod("", StdlibTypes::Any, "__unwrap__");
  static const std::string kAnyCast =
      getMangledMethod("", StdlibTypes::Any, "__cast__");
  static const std::string kAnyGetInst =
      getMangledMethod("", StdlibTypes::Any, "_getinstance");
  static const std::string kUnionGetData =
      getMangledMethod("", StdlibTypes::Union, "_get_data");
  static const std::string kUnionGet =
      getMangledMethod("", StdlibTypes::Union, "_get");
  if (startswith(fnName, kOptVal) || startswith(fnName, kOptUnwrap) ||
      startswith(fnName, kOptGetInst) || startswith(fnName, kAnyUnwrap) ||
      startswith(fnName, kAnyCast) || startswith(fnName, kAnyGetInst) ||
      startswith(fnName, kUnionGetData) || startswith(fnName, kUnionGet))
    return true;
  if (includeRTTI) {
    static const std::string kRttiGetInst =
        getMangledMethod("", StdlibTypes::RTTIType, "_getinstance");
    static const std::string kRttiCast =
        getMangledMethod("", StdlibTypes::RTTIType, "_cast");
    if (startswith(fnName, kRttiGetInst) || startswith(fnName, kRttiCast))
      return true;
  }
  return false;
}

bool TypecheckVisitor::isNarrowingCheck(const std::string &fnName, bool includeRTTI) {
  static const std::string kOptHas =
      getMangledMethod("", StdlibTypes::Optional, "__has__");
  static const std::string kOptIsInst =
      getMangledMethod("", StdlibTypes::Optional, "_isinstance");
  static const std::string kAnyIsInst =
      getMangledMethod("", StdlibTypes::Any, "_isinstance");
  static const std::string kUnionGetTag =
      getMangledMethod("", StdlibTypes::Union, "_get_tag");
  static const std::string kUnionIsInst =
      getMangledMethod("", StdlibTypes::Union, "_isinstance");
  if (startswith(fnName, kOptHas) || startswith(fnName, kOptIsInst) ||
      startswith(fnName, kAnyIsInst) || startswith(fnName, kUnionGetTag) ||
      startswith(fnName, kUnionIsInst))
    return true;
  if (includeRTTI) {
    static const std::string kRttiIsInst =
        getMangledMethod("", StdlibTypes::RTTIType, "_isinstance");
    if (startswith(fnName, kRttiIsInst))
      return true;
  }
  return false;
}

bool TypecheckVisitor::isPureNarrowingCall(const types::FuncType *fn) {
  if (!fn || !fn->ast)
    return false;
  if (fn->ast->hasAttribute(Attr::Internal))
    return true;
  if (auto *fa =
          fn->ast->getAttribute<ir::KeyValueAttribute>(Attr::FunctionAttributes)) {
    static const std::string kPure = getMangledFunc("", "pure");
    static const std::string kNoSide =
        getMangledFunc("std.internal.attributes", "no_side_effect");
    static const std::string kMemNone =
        getMangledFunc("std.internal.attributes", "llvm_memory_none");
    if (in(fa->attributes, kPure) || in(fa->attributes, kNoSide) ||
        in(fa->attributes, kMemNone))
      return true;
  }
  static const std::string kBoolBool =
      getMangledMethod("", StdlibTypes::Bool, "__bool__");
  static const std::string kBoolInvert =
      getMangledMethod("", StdlibTypes::Bool, "__invert__");
  static const std::string kTypeIs =
      getMangledMethod("", StdlibTypes::Type, "_is");
  static const std::string kCapsuleGet =
      getMangledMethod("", StdlibTypes::Capsule, "_get");
  static const std::string kInternalUndef =
      getMangledMethod("", StdlibTypes::Internal, "undef");
  const auto &name = fn->getFuncName();
  return isNarrowingExtractor(name) || isNarrowingCheck(name) ||
         startswith(name, kBoolBool) || startswith(name, kBoolInvert) ||
         startswith(name, kTypeIs) || startswith(name, kCapsuleGet) ||
         startswith(name, kInternalUndef);
}

bool TypecheckVisitor::stmtAlwaysExits(const Stmt *s) {
  if (!s)
    return false;
  if (cast<ReturnStmt>(s) || cast<ThrowStmt>(s) || cast<BreakStmt>(s) ||
      cast<ContinueStmt>(s))
    return true;
  if (auto *suite = cast<SuiteStmt>(s)) {
    for (auto *item : *suite)
      if (stmtAlwaysExits(item))
        return true;
    return false;
  }
  if (auto *ifs = cast<IfStmt>(s)) {
    return ifs->getIf() && ifs->getElse() && stmtAlwaysExits(ifs->getIf()) &&
           stmtAlwaysExits(ifs->getElse());
  }
  return false;
}

void TypecheckVisitor::killLoopMutations(const Stmt *loop) {
  if (!loop || ctx->state.narrowings.empty())
    return;
  auto *muts = loop->getAttribute<LoopMutationsAttribute>(Attr::LoopMutations);
  if (!muts)
    return;

  for (auto it = ctx->state.narrowings.begin(); it != ctx->state.narrowings.end();) {
    const auto &root = it->first.root;
    bool killed = in(muts->vars, root) || in(muts->vars, getUnmangledName(root));
    if (!killed && !it->second.immutablePath) {
      for (const auto &f : it->first.fields) {
        if (in(muts->fields, f)) {
          killed = true;
          break;
        }
      }
    }
    if (killed) {
      auto killedPath = it->first;
      ctx->state.rememberPath(killedPath);
      it = ctx->state.narrowings.erase(it);
      if (ctx->state.activeStmtEffect)
        ctx->state.activeStmtEffect->killed.push_back(killedPath);
    } else {
      if (muts->hasCalls && !it->second.immutablePath) {
        ctx->state.rememberPath(it->first);
        it->second.stale = true;
        if (ctx->state.activeStmtEffect)
          ctx->state.activeStmtEffect->callsOccurred = true;
      }
      ++it;
    }
  }
}

} // namespace codon::ast

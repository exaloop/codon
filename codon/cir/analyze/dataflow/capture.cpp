// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "capture.h"

#include <algorithm>
#include <iterator>
#include <tuple>
#include <utility>

#include "codon/cir/analyze/dataflow/reaching.h"
#include "codon/cir/llvm/llvm.h"
#include "codon/cir/util/irtools.h"
#include "codon/cir/util/side_effect.h"

namespace codon {
namespace ir {
namespace analyze {
namespace dataflow {
namespace {

template <typename S, typename T> bool contains(const S &x, T i) {
  for (auto a : x) {
    if (a == i)
      return true;
  }
  return false;
}

template <typename T> bool shouldTrack(const T *x) {
  // We only care about things with pointers,
  // since you can't capture primitive types
  // like int, float, etc.
  return x && !x->getType()->isAtomic();
}

template <> bool shouldTrack(const Type *x) { return x && !x->isAtomic(); }

struct CaptureContext;

bool extractVars(CaptureContext &cc, const Value *v, std::vector<const Var *> &result);

// Cache ordering only for the immutable CFG used by one CaptureTracker.
// This is conditional ordering, not dominance: in "(if _: B); A", B must
// precede A when encountered, even though B does not dominate A. Back edges
// can reverse encounter order even within a block or under dominance, so
// ordering also requires the absence of a nonempty path back to 'before'.
struct OrderCache {
  CFGraph *cfg;
  std::unordered_map<id_t, std::unordered_map<id_t, size_t>> positions;
  std::unordered_map<id_t, std::unordered_map<id_t, bool>> blockOrder;
  llvm::DenseSet<CFBlock *> seen;
  llvm::SmallVector<CFBlock *, 16> pending;

  explicit OrderCache(CFGraph *cfg) : cfg(cfg) {}

  bool happensBefore(const Value *before, const Value *after) {
    auto *beforeBlock = cfg->getBlock(before);
    auto *afterBlock = cfg->getBlock(after);
    if (!beforeBlock || !afterBlock)
      return false;

    if (beforeBlock == afterBlock) {
      auto [entry, inserted] = positions.try_emplace(beforeBlock->getId());
      auto &indices = entry->second;
      if (inserted) {
        size_t index = 0;
        for (auto *value : *beforeBlock)
          indices.emplace(value->getId(), index++);
      }
      auto beforeIndex = indices.find(before->getId());
      auto afterIndex = indices.find(after->getId());
      seqassertn(beforeIndex != indices.end() || afterIndex != indices.end(),
                 "could not find values in CFG block");
      if (beforeIndex == indices.end() ||
          (afterIndex != indices.end() && beforeIndex->second > afterIndex->second))
        return false;
    }

    auto &answers = blockOrder[beforeBlock->getId()];
    auto found = answers.find(afterBlock->getId());
    if (found != answers.end())
      return found->second;
    bool answer = true;
    // Reuse traversal storage across queries, but start at the successors:
    // reaching the starting block itself requires a nonempty cycle.
    seen.clear();
    pending.assign(afterBlock->successors_begin(), afterBlock->successors_end());
    while (!pending.empty()) {
      auto *block = pending.back();
      pending.pop_back();
      if (block == beforeBlock) {
        answer = false;
        break;
      }
      if (!seen.insert(block).second)
        continue;
      pending.append(block->successors_begin(), block->successors_end());
    }
    answers.emplace(afterBlock->getId(), answer);
    return answer;
  }
};

struct RDManager {
  struct IDPairHash {
    template <class T1, class T2>
    std::size_t operator()(const std::pair<T1, T2> &pair) const {
      return (std::hash<T1>()(pair.first) << 32) ^ std::hash<T2>()(pair.second);
    }
  };

  RDInspector *rd;
  std::unordered_map<std::pair<id_t, id_t>, std::unordered_set<id_t>, IDPairHash> cache;

  explicit RDManager(RDInspector *rd) : rd(rd), cache() {}

  const std::unordered_set<id_t> &getReachingDefinitions(const Var *var,
                                                         const Value *loc) {
    auto key = std::make_pair(var->getId(), loc->getId());
    auto it = cache.find(key);
    if (it == cache.end()) {
      auto defs = rd->getReachingDefinitions(var, loc);
      std::unordered_set<id_t> dset;
      for (auto &def : defs) {
        dset.insert(def.assignment->getId());
      }
      return cache.emplace(key, std::move(dset)).first->second;
    } else {
      return it->second;
    }
  }

  bool isInvalid(const Var *v) { return rd->isInvalid(v); }
};

struct DerivedSet {
  const Func *func;
  const Var *root;
  std::vector<id_t> args;
  std::unordered_set<id_t> derivedVals;
  using Causes = llvm::SetVector<const Value *, llvm::SmallVector<const Value *, 1>,
                                 llvm::DenseSet<const Value *>, 4>;
  std::unordered_map<id_t, Causes> derivedVars;
  // (Link site, target variable, source variable) -> first unexamined cause.
  // Ordering and reaching definitions are fixed for the lifetime of this solve.
  llvm::DenseMap<std::tuple<id_t, id_t, id_t>, size_t> backwardProgress;
  CaptureInfo result;

  void setReturnCaptured() {
    if (shouldTrack(util::getReturnType(func)))
      result.returnCaptures = true;
  }

  void setExternCaptured() {
    setReturnCaptured();
    result.externCaptures = true;
  }

  bool isDerived(const Var *v, const Value *loc, RDManager &rd) const {
    auto it = derivedVars.find(v->getId());
    if (it == derivedVars.end())
      return false;

    // We assume global references are always derived
    // if the var is derived, since they can change
    // at any point as far as we know. Same goes for
    // vars untracked by the reaching-def analysis.
    if (v->isGlobal() || rd.isInvalid(v))
      return true;

    // Make sure the var at this point is reached by
    // at least one definition that has led to a
    // derived value.
    const auto &mySet = rd.getReachingDefinitions(v, loc);
    for (auto *cause : it->second) {
      const auto &otherSet = rd.getReachingDefinitions(v, cause);
      for (auto &elem : mySet) {
        if (otherSet.count(elem))
          return true;
      }
    }

    return false;
  }

  bool isDerived(const Value *v) const {
    return derivedVals.find(v->getId()) != derivedVals.end();
  }

  void setDerived(const Var *v, const Value *cause, bool shouldArgCapture = true) {
    if (!shouldTrack(v))
      return;

    if (v->isGlobal())
      setExternCaptured();

    auto id = v->getId();
    if (shouldArgCapture && root && id != root->getId()) {
      for (unsigned i = 0; i < args.size(); i++) {
        if (args[i] == id && !contains(result.argCaptures, i))
          result.argCaptures.push_back(i);
      }
    }

    derivedVars[id].insert(cause->getActual()); // canonical identity, as in getId()
  }

  void setDerived(const Value *v) {
    if (!shouldTrack(v))
      return;

    derivedVals.insert(v->getId());
  }

  unsigned size() const {
    unsigned total = derivedVals.size();
    for (auto &e : derivedVars) {
      total += e.second.size();
    }
    return total;
  }

  explicit DerivedSet(const Func *func, const Var *root = nullptr)
      : func(func), root(root), args(), derivedVals(), derivedVars(), result() {}

  // Set for function argument
  DerivedSet(const Func *func, const Var *root, const Value *cause)
      : DerivedSet(func, root) {
    // extract arguments
    for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
      args.push_back((*it)->getId());
    }

    setDerived(root, cause);
  }

  // Set for function argument
  DerivedSet(const Func *func, const Value *value, CaptureContext &cc)
      : DerivedSet(func) {
    std::vector<const Var *> vars;
    bool escapes = extractVars(cc, value, vars);
    if (escapes)
      setExternCaptured();

    setDerived(value);
    for (auto *var : vars) {
      setDerived(var, value);
    }
  }
};

bool noCaptureByAnnotation(const Func *func) {
  return util::hasAttribute(func, util::PURE_ATTR) ||
         util::hasAttribute(func, util::NO_SIDE_EFFECT_ATTR) ||
         util::hasAttribute(func, util::NO_CAPTURE_ATTR);
}

std::vector<CaptureInfo> makeAllCaptureInfo(const Func *func) {
  std::vector<CaptureInfo> result;
  for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
    result.push_back(CaptureInfo::unknown(func, (*it)->getType()));
  }
  return result;
}

std::vector<CaptureInfo> makeNoCaptureInfo(const Func *func, bool derives) {
  std::vector<CaptureInfo> result;
  for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
    auto info = CaptureInfo::nothing();
    if (derives && shouldTrack(*it))
      info.returnCaptures = true;
    result.push_back(info);
  }
  return result;
}

struct CaptureContext {
  using SummaryMap = std::unordered_map<id_t, std::vector<CaptureInfo>>;
  RDResult *reaching;
  SummaryMap results;
  const SummaryMap *knownResults;

  explicit CaptureContext(RDResult *reaching, const SummaryMap *knownResults = nullptr)
      : reaching(reaching), knownResults(knownResults) {}

  const std::vector<CaptureInfo> &get(const Func *func);

  CFGraph *getCFGraph(const Func *func) {
    auto it = reaching->cfgResult->graphs.find(func->getId());
    seqassertn(it != reaching->cfgResult->graphs.end(),
               "could not find function in CFG results");
    return it->second.get();
  }

  RDInspector *getRDInspector(const Func *func) {
    auto it = reaching->results.find(func->getId());
    seqassertn(it != reaching->results.end(),
               "could not find function in reaching-definitions results");
    return it->second.get();
  }
};

// This visitor answers the questions of what vars are
// relevant to track in a capturing expression. For
// example, in "a[i] = x", the expression "a[i]" captures
// "x"; in this case we need to track "a" but the variable
// "i" (typically) we would not care about.
struct ExtractVars : public util::ConstVisitor {
  CaptureContext &cc;
  std::unordered_set<const Var *> vars;
  bool escapes;

  explicit ExtractVars(CaptureContext &cc)
      : util::ConstVisitor(), cc(cc), vars(), escapes(false) {}

  template <typename Node> void process(const Node *v) { v->accept(*this); }

  void add(const Var *v) {
    // Not every variable is in the module's ID map (e.g. argv and CFG temporaries).
    if (shouldTrack(v))
      vars.insert(v->getActual());
  }

  void defaultVisit(const Node *) override {}

  void visit(const VarValue *v) override { add(v->getVar()); }

  void visit(const PointerValue *v) override { add(v->getVar()); }

  void visit(const CallInstr *v) override {
    if (auto *func = util::getFunc(v->getCallee())) {
      const auto &capInfo = cc.get(func);
      unsigned i = 0;
      for (auto *arg : *v) {
        // note possibly capInfo.size() != v->numArgs() if calling vararg C function
        if (shouldTrack(arg) &&
            (i < capInfo.size() ? capInfo[i].returnCaptures
                                : shouldTrack(util::getReturnType(func))))
          process(arg);
        ++i;
      }
    } else {
      for (auto *arg : *v) {
        if (shouldTrack(arg))
          process(arg);
      }
    }
  }

  void visit(const YieldInInstr *v) override {
    // We have no idea what the yield-in
    // value could be, so just assume we
    // escape in this case.
    escapes = true;
  }

  void visit(const TernaryInstr *v) override {
    process(v->getTrueValue());
    process(v->getFalseValue());
  }

  void visit(const ExtractInstr *v) override { process(v->getVal()); }

  void visit(const FlowInstr *v) override { process(v->getValue()); }

  void visit(const dsl::CustomInstr *v) override {
    // TODO
  }
};

bool extractVars(CaptureContext &cc, const Value *v, std::vector<const Var *> &result) {
  ExtractVars ev(cc);
  v->accept(ev);
  result.insert(result.end(), ev.vars.begin(), ev.vars.end());
  return ev.escapes;
}

struct CaptureTracker : public util::Visitor {
  CaptureContext &cc;
  CFGraph *cfg;
  RDManager rd;
  OrderCache order;
  std::vector<DerivedSet> dsets;
  size_t remainingCursors = 0;
  struct Vars {
    std::vector<const Var *> vars;
    bool escapes = false;
  };
  std::unordered_map<id_t, Vars> extractedVars;

  const Vars &varsOf(const Value *v) {
    // Per tracker: a recursive caller's provisional summary must not be cached
    // beyond this solve.
    auto [it, inserted] = extractedVars.try_emplace(v->getId());
    if (inserted)
      it->second.escapes = extractVars(cc, v, it->second.vars);
    return it->second;
  }

  CaptureTracker(CaptureContext &cc, const Func *func, bool isArg)
      : cc(cc), cfg(cc.getCFGraph(func)), rd(cc.getRDInspector(func)), order(cfg),
        dsets() {}

  CaptureTracker(CaptureContext &cc, const BodiedFunc *func)
      : CaptureTracker(cc, func, /*isArg=*/true) {
    // find synthetic assignments in CFG for argument vars
    auto *entry = cfg->getEntryBlock();
    std::unordered_map<id_t, const SyntheticAssignInstr *> synthAssigns;

    for (auto *v : *entry) {
      if (auto *synth = cast<SyntheticAssignInstr>(v)) {
        if (shouldTrack(synth->getLhs()))
          synthAssigns[synth->getLhs()->getId()] = synth;
      }
    }

    // make a derived set for each function argument
    for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
      if (!shouldTrack(*it))
        continue;

      auto it2 = synthAssigns.find((*it)->getId());
      seqassertn(it2 != synthAssigns.end(),
                 "could not find synthetic assignment for arg var");
      dsets.push_back(DerivedSet(func, *it, it2->second));
    }
  }

  CaptureTracker(CaptureContext &cc, const BodiedFunc *func, const Value *value)
      : CaptureTracker(cc, (const Func *)func, /*isArg=*/false) {
    dsets.push_back(DerivedSet(func, value, cc));
  }

  unsigned size() const {
    unsigned total = 0;
    for (auto &dset : dsets) {
      total += dset.size();
    }
    return total;
  }

  template <typename F> void forEachDSetOf(Value *v, F func) {
    if (!v)
      return;

    for (auto &dset : dsets) {
      if (dset.isDerived(v))
        func(dset);
    }
  }

  template <typename F> void forEachDSetOf(Var *v, Value *loc, F func) {
    if (!v)
      return;

    for (auto &dset : dsets) {
      if (dset.isDerived(v, loc, rd))
        func(dset);
    }
  }

  void forwardLink(Value *from, Value *cause, const std::vector<const Var *> &toVars,
                   bool toEscapes, bool shouldArgCapture) {
    forEachDSetOf(from, [&](DerivedSet &dset) {
      if (toEscapes)
        dset.setExternCaptured();

      for (auto *toVar : toVars) {
        dset.setDerived(toVar, cause, shouldArgCapture);
      }
    });
  }

  void backwardLinkFunc(DerivedSet &dset, Value *cause,
                        const std::vector<const Var *> &toVars,
                        const std::vector<const Var *> &fromVars, bool fromEscapes) {
    if (fromEscapes)
      dset.setExternCaptured();

    for (auto *toVar : toVars) {
      auto it = dset.derivedVars.find(toVar->getId());
      if (it == dset.derivedVars.end())
        continue;
      const auto &toCauses = it->second;
      for (auto *fromVar : fromVars) {
        size_t next = 0;
        if (toCauses.size() > 4) {
          auto key = std::make_tuple(cause->getId(), toVar->getId(), fromVar->getId());
          auto &progress = dset.backwardProgress;
          auto cursor = progress.find(key);
          if (cursor != progress.end()) {
            next = std::exchange(cursor->second, toCauses.size());
          } else if (remainingCursors) {
            progress.try_emplace(key, toCauses.size());
            --remainingCursors;
          }
        }
        for (; next < toCauses.size(); ++next) {
          auto *toCause = toCauses[next];
          if (isA<AssignInstr>(toCause) || isA<SyntheticAssignInstr>(toCause) ||
              order.happensBefore(toCause, cause))
            continue;
          if (toVar->isGlobal() || rd.isInvalid(toVar)) {
            dset.setDerived(fromVar, toCause);
          } else {
            const auto &mySet = rd.getReachingDefinitions(toVar, cause);
            const auto &otherSet = rd.getReachingDefinitions(toVar, toCause);
            if (llvm::any_of(mySet, [&](id_t elem) { return otherSet.count(elem); }))
              dset.setDerived(fromVar, toCause);
          }
        }
      }
    }
  }

  void link(Value *from, Value *to, Value *cause) {
    const auto &source = varsOf(from);
    const auto &target = varsOf(to);

    forwardLink(from, cause, target.vars, target.escapes, /*shouldArgCapture=*/true);
    forEachDSetOf(to, [&](DerivedSet &dset) {
      backwardLinkFunc(dset, cause, target.vars, source.vars, source.escapes);
    });
  }

  void link(Value *from, Var *to, Value *cause) {
    if (!shouldTrack(to))
      return;

    forEachDSetOf(from, [&](DerivedSet &dset) {
      dset.setDerived(to, cause, /*shouldArgCapture=*/false);
    });
    forEachDSetOf(to, cause, [&](DerivedSet &dset) {
      const auto &source = varsOf(from);
      backwardLinkFunc(dset, cause, {to}, source.vars, source.escapes);
    });
  }

  void defaultVisit(Node *) override {}

  void visit(VarValue *v) override {
    forEachDSetOf(v->getVar(), v, [&](DerivedSet &dset) { dset.setDerived(v); });
  }

  void visit(PointerValue *v) override {
    forEachDSetOf(v->getVar(), v, [&](DerivedSet &dset) { dset.setDerived(v); });
  }

  void visit(AssignInstr *v) override { link(v->getRhs(), v->getLhs(), v); }

  void visit(ExtractInstr *v) override {
    if (!shouldTrack(v))
      return;

    forEachDSetOf(v->getVal(), [&](DerivedSet &dset) { dset.setDerived(v); });
  }

  void visit(InsertInstr *v) override {
    link(v->getRhs(), v->getLhs(), v);
    forEachDSetOf(v->getLhs(), [&](DerivedSet &dset) { dset.result.modified = true; });
  }

  void visit(CallInstr *v) override {
    auto *func = util::getFunc(v->getCallee());
    const auto *capInfo = func ? &cc.get(func) : nullptr;
    CaptureInfo indirect;
    if (!func) {
      unsigned i = 0;
      for (auto *arg : *v) {
        if (shouldTrack(arg))
          indirect.argCaptures.push_back(i);
        ++i;
      }
      indirect.returnCaptures = shouldTrack(v);
      indirect.externCaptures = indirect.modified = true;
    }

    unsigned i = 0;
    for (auto *arg : *v) {
      auto index = i++;
      if (!shouldTrack(arg))
        continue;
      CaptureInfo vararg;
      if (capInfo && index >= capInfo->size())
        vararg = CaptureInfo::unknown(func, arg->getType());
      const auto &info = !capInfo                  ? indirect
                         : index < capInfo->size() ? (*capInfo)[index]
                                                   : vararg;
      for (auto argno : info.argCaptures) {
        Value *other = *(v->begin() + argno);
        link(arg, other, v);
      }

      forEachDSetOf(arg, [&](DerivedSet &dset) {
        // Check if the return value captures.
        if (info.returnCaptures)
          dset.setDerived(v);

        // Check if we're externally captured.
        if (info.externCaptures)
          dset.setExternCaptured();

        if (info.modified)
          dset.result.modified = true;
      });
    }
  }

  void visit(ForFlow *v) override {
    auto *var = v->getVar();
    if (!shouldTrack(var))
      return;

    forEachDSetOf(v->getIter(), [&](DerivedSet &dset) {
      bool found = false;
      for (auto it = cfg->synth_begin(); it != cfg->synth_end(); ++it) {
        if (auto *synth = cast<SyntheticAssignInstr>(*it)) {
          if (synth->getKind() == SyntheticAssignInstr::Kind::NEXT_VALUE &&
              synth->getLhs()->getId() == var->getId()) {
            seqassertn(!found, "found multiple synthetic assignments for loop var");
            dset.setDerived(var, synth);
            found = true;
          }
        }
      }
    });
  }

  void visit(TernaryInstr *v) override {
    forEachDSetOf(v->getTrueValue(), [&](DerivedSet &dset) { dset.setDerived(v); });
    forEachDSetOf(v->getFalseValue(), [&](DerivedSet &dset) { dset.setDerived(v); });
  }

  void visit(FlowInstr *v) override {
    forEachDSetOf(v->getValue(), [&](DerivedSet &dset) { dset.setDerived(v); });
  }

  // Actual capture points:

  void visit(ReturnInstr *v) override {
    forEachDSetOf(v->getValue(),
                  [&](DerivedSet &dset) { dset.result.returnCaptures = true; });
  }

  void visit(YieldInstr *v) override {
    forEachDSetOf(v->getValue(),
                  [&](DerivedSet &dset) { dset.result.returnCaptures = true; });
  }

  void visit(AwaitInstr *v) override {
    forEachDSetOf(v->getValue(),
                  [&](DerivedSet &dset) { dset.result.returnCaptures = true; });
  }

  void visit(ThrowInstr *v) override {
    forEachDSetOf(v->getValue(), [&](DerivedSet &dset) { dset.setExternCaptured(); });
  }

  // Helper to run to completion

  void runToCompletion(const Func *func) {
    // The IR does not change while solving. Replaying the same visit order
    // avoids rebuilding child lists and the traversal's seen set each round.
    struct Order : util::Operator {
      std::vector<Node *> nodes;
      void preHook(Node *v) override { nodes.push_back(v); }
    } order;
    order.process(const_cast<Func *>(func));
    // Bound the cache across all argument roots, not per source/target pair.
    // Uncached links rescan the causes; the transfer itself is unchanged.
    remainingCursors = order.nodes.size();
    unsigned oldSize = 0;
    do {
      oldSize = size();
      for (auto *node : order.nodes)
        node->accept(*this);
    } while (size() != oldSize);
  }
};

const std::vector<CaptureInfo> &CaptureContext::get(const Func *func) {
  auto id = func->getId();
  if (knownResults) {
    auto it = knownResults->find(id);
    if (it != knownResults->end())
      return it->second;
  }
  auto old = results.find(id);
  if (old != results.end())
    return old->second;
  auto &answer = results[id];
  // Don't know anything about external/LLVM funcs so use annotations.
  if (isA<ExternalFunc>(func) || isA<LLVMFunc>(func)) {
    bool derives = util::hasAttribute(func, util::DERIVES_ATTR);

    if (util::hasAttribute(func, util::SELF_CAPTURES_ATTR)) {
      auto ans = makeNoCaptureInfo(func, derives);
      if (!ans.empty())
        ans[0].modified = true;

      std::vector<Var *> argVars(func->arg_begin(), func->arg_end());
      for (unsigned i = 1; i < ans.size(); i++) {
        if (shouldTrack(argVars[i]))
          ans[i].argCaptures.push_back(0);
      }
      answer = std::move(ans);
      return answer;
    }

    answer = noCaptureByAnnotation(func) ? makeNoCaptureInfo(func, derives)
                                         : makeAllCaptureInfo(func);
    return answer;
  }

  // Aggregate fields and promise pointers retain their input dependencies.
  if (auto *internal = cast<InternalFunc>(func)) {
    answer = makeNoCaptureInfo(func, internal->intrinsicDerivesFromArguments());
    return answer;
  }

  // Bodied function
  if (isA<BodiedFunc>(func)) {
    if (std::none_of(func->arg_begin(), func->arg_end(),
                     [](const Var *arg) { return shouldTrack(arg); })) {
      answer.resize(std::distance(func->arg_begin(), func->arg_end()));
      return answer;
    }
    // Install a conservative summary before descending through recursive calls.
    answer = makeAllCaptureInfo(func);

    CaptureTracker ct(*this, cast<BodiedFunc>(func));
    ct.runToCompletion(func);

    answer.clear();
    unsigned i = 0;
    for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
      if (shouldTrack(*it)) {
        answer.push_back(ct.dsets[i++].result);
      } else {
        answer.push_back(CaptureInfo::nothing());
      }
    }

    return answer;
  }

  seqassertn(false, "unknown function type");
  return answer;
}

} // namespace

CaptureInfo CaptureInfo::unknown(const Func *func, Type *type) {
  if (!shouldTrack(type))
    return CaptureInfo::nothing();

  CaptureInfo c;
  unsigned i = 0;
  for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
    if (shouldTrack(*it))
      c.argCaptures.push_back(i);
    ++i;
  }
  c.returnCaptures = shouldTrack(util::getReturnType(func));
  c.externCaptures = true;
  c.modified = true;
  return c;
}

const std::string CaptureAnalysis::KEY = "core-analyses-capture";

std::unique_ptr<Result> CaptureAnalysis::run(const Module *m) {
  auto res = std::make_unique<CaptureResult>();
  auto *rdResult = getAnalysisResult<RDResult>(rdAnalysisKey);
  res->rdResult = rdResult;
  res->domResult = getAnalysisResult<DominatorResult>(domAnalysisKey);
  CaptureContext cc(rdResult);

  if (const auto *main = cast<BodiedFunc>(m->getMainFunc())) {
    cc.get(main);
  }

  for (const auto *var : *m) {
    if (const auto *f = cast<Func>(var)) {
      cc.get(f);
    }
  }

  res->results = std::move(cc.results);
  return res;
}

CaptureInfo escapes(const BodiedFunc *func, const Value *value, CaptureResult *cr) {
  if (!shouldTrack(value))
    return CaptureInfo::nothing();

  CaptureContext cc(cr->rdResult, &cr->results);
  CaptureTracker ct(cc, cast<BodiedFunc>(func), value);
  ct.runToCompletion(func);
  seqassertn(ct.dsets.size() == 1, "unexpected dsets size");
  return ct.dsets[0].result;
}

} // namespace dataflow
} // namespace analyze
} // namespace ir
} // namespace codon

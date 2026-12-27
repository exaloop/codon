// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "optimize.h"

#include <algorithm>
#include <deque>

#include "codon/cir/llvm/gpu.h"
#include "codon/cir/llvm/llvisitor.h"
#include "codon/cir/llvm/native/native.h"
#include "codon/util/common.h"
#include "codon/util/compile_profile.h"

static llvm::codegen::RegisterCodeGenFlags CFG;

namespace codon {
namespace ir {
namespace {
std::string getFeaturesStr(const std::vector<std::string> &mattrs) {
  llvm::SubtargetFeatures features;
  for (const auto &mattr : mattrs)
    features.AddFeature(mattr);
  return features.getString();
}
} // namespace

std::unique_ptr<llvm::TargetMachine>
getTargetMachine(llvm::Triple triple, llvm::StringRef cpuStr,
                 llvm::StringRef featuresStr, const llvm::TargetOptions &targetOptions,
                 llvm::StringRef march, bool pic, llvm::CodeGenOptLevel optLevel) {
  std::string err;
  const llvm::Target *target = llvm::TargetRegistry::lookupTarget(march, triple, err);

  if (!target)
    return nullptr;

  auto *tm = target->createTargetMachine(
      triple.getTriple(), cpuStr, featuresStr, targetOptions,
      pic ? llvm::Reloc::Model::PIC_ : llvm::codegen::getExplicitRelocModel(),
      llvm::codegen::getExplicitCodeModel(), optLevel);
  if (!tm)
    compilationError("could not create LLVM target machine");
  return std::unique_ptr<llvm::TargetMachine>(tm);
}

std::unique_ptr<llvm::TargetMachine> getTargetMachine(llvm::Module *module,
                                                      Options *options,
                                                      bool setFunctionAttributes,
                                                      bool pic) {
  llvm::Triple moduleTriple(module->getTargetTriple());
  std::string cpuStr, featuresStr;
  const llvm::TargetOptions targetOptions =
      llvm::codegen::InitTargetOptionsFromCodeGenFlags(moduleTriple);
  llvm::TargetLibraryInfoImpl tlii(moduleTriple);

  if (moduleTriple.getArch()) {
    cpuStr = options->mcpu;
    featuresStr = getFeaturesStr(options->mattrs);
    auto optLevel = options->debug ? llvm::CodeGenOptLevel::None
                                   : llvm::CodeGenOptLevel::Aggressive;
    auto machine = getTargetMachine(moduleTriple, cpuStr, featuresStr, targetOptions,
                                    options->march, pic, optLevel);
    if (setFunctionAttributes)
      llvm::codegen::setFunctionAttributes(cpuStr, featuresStr, *module);
    return machine;
  }
  return {};
}

namespace {
void applyDebugTransformations(llvm::Module *module, const Options &options) {
  if (options.debug) {
    auto ctor = LLVMVisitor::getGlobalCtorName();
    // remove tail calls and fix linkage for stack traces
    for (auto &f : *module) {
      // needed for debug symbols
      if (!options.jit && f.getName() != ctor)
        f.setLinkage(llvm::GlobalValue::ExternalLinkage);
      if (!f.hasFnAttribute(llvm::Attribute::AttrKind::AlwaysInline))
        f.addFnAttr(llvm::Attribute::AttrKind::NoInline);
      f.setUWTableKind(llvm::UWTableKind::Default);
      f.addFnAttr("no-frame-pointer-elim", "true");
      f.addFnAttr("no-frame-pointer-elim-non-leaf");
      f.addFnAttr("no-jump-tables", "false");

      for (auto &block : f) {
        for (auto &inst : block) {
          if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
            call->setTailCall(false);
          }
        }
      }
    }
  } else if (!options.emitDebugInfo()) {
    llvm::StripDebugInfo(*module);
  }
}

void applyFastMathTransformations(llvm::Module *module) {
  for (auto &f : *module) {
    for (auto &block : f) {
      for (auto &inst : block) {
        if (auto *binop = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
          if (binop->getType()->isFloatingPointTy())
            binop->setFast(true);
        }

        if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&inst)) {
          if (intrinsic->getType()->isFloatingPointTy())
            intrinsic->setFast(true);
        }
      }
    }
  }
}

struct AllocInfo {
  std::vector<std::string> allocators;
  std::string realloc;
  std::string free;

  AllocInfo(std::vector<std::string> allocators, const std::string &realloc,
            const std::string &free)
      : allocators(std::move(allocators)), realloc(realloc), free(free) {}

  static bool getFixedArg(llvm::CallBase &cb, uint64_t &size, unsigned idx = 0) {
    if (cb.arg_empty())
      return false;

    if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(cb.getArgOperand(idx))) {
      size = ci->getZExtValue();
      return true;
    }

    return false;
  }

  bool isAlloc(const llvm::Value *value) {
    if (auto *func = getCalledFunction(value)) {
      return func->arg_size() == 1 && std::find(allocators.begin(), allocators.end(),
                                                func->getName()) != allocators.end();
    }
    return false;
  }

  bool isRealloc(const llvm::Value *value) {
    if (auto *func = getCalledFunction(value)) {
      // Note: 3 args are (ptr, new_size, old_size)
      return func->arg_size() == 3 && func->getName() == realloc;
    }
    return false;
  }

  bool isFree(const llvm::Value *value) {
    if (auto *func = getCalledFunction(value)) {
      return func->arg_size() == 1 && func->getName() == free;
    }
    return false;
  }

  static const llvm::Function *getCalledFunction(const llvm::Value *value) {
    // Don't care about intrinsics in this case.
    if (llvm::isa<llvm::IntrinsicInst>(value))
      return nullptr;

    const auto *cb = llvm::dyn_cast<llvm::CallBase>(value);
    if (!cb)
      return nullptr;

    if (const llvm::Function *callee = cb->getCalledFunction())
      return callee;
    return nullptr;
  }

  bool isNeverEqualToUnescapedAlloc(llvm::Value *value, llvm::Instruction *ai) {
    using namespace llvm;

    if (isa<ConstantPointerNull>(value))
      return true;
    if (auto *li = dyn_cast<LoadInst>(value))
      return isa<GlobalVariable>(li->getPointerOperand());
    // Two distinct allocations will never be equal.
    return isAlloc(value) && value != ai;
  }

  bool isAllocSiteRemovable(llvm::Instruction *ai,
                            llvm::SmallVectorImpl<llvm::WeakTrackingVH> &users) {
    using namespace llvm;

    // Should never be an invoke, so just check right away.
    if (isa<InvokeInst>(ai))
      return false;

    SmallVector<Instruction *, 4> worklist;
    worklist.push_back(ai);

    do {
      Instruction *pi = worklist.pop_back_val();
      for (User *u : pi->users()) {
        Instruction *instr = cast<Instruction>(u);
        switch (instr->getOpcode()) {
        default:
          // Give up the moment we see something we can't handle.
          return false;

        case Instruction::AddrSpaceCast:
        case Instruction::BitCast:
        case Instruction::GetElementPtr:
          users.emplace_back(instr);
          worklist.push_back(instr);
          continue;

        case Instruction::ICmp: {
          ICmpInst *cmp = cast<ICmpInst>(instr);
          // We can fold eq/ne comparisons with null to false/true, respectively.
          // We also fold comparisons in some conditions provided the alloc has
          // not escaped (see isNeverEqualToUnescapedAlloc).
          if (!cmp->isEquality())
            return false;
          unsigned otherIndex = (cmp->getOperand(0) == pi) ? 1 : 0;
          if (!isNeverEqualToUnescapedAlloc(cmp->getOperand(otherIndex), ai))
            return false;
          users.emplace_back(instr);
          continue;
        }

        case Instruction::Call:
          // Ignore no-op and store intrinsics.
          if (IntrinsicInst *intrinsic = dyn_cast<IntrinsicInst>(instr)) {
            switch (intrinsic->getIntrinsicID()) {
            default:
              return false;

            case Intrinsic::memmove:
            case Intrinsic::memcpy:
            case Intrinsic::memset: {
              MemIntrinsic *MI = cast<MemIntrinsic>(intrinsic);
              if (MI->isVolatile() || MI->getRawDest() != pi)
                return false;
              LLVM_FALLTHROUGH;
            }
            case Intrinsic::assume:
            case Intrinsic::invariant_start:
            case Intrinsic::invariant_end:
            case Intrinsic::lifetime_start:
            case Intrinsic::lifetime_end:
              users.emplace_back(instr);
              continue;
            case Intrinsic::launder_invariant_group:
            case Intrinsic::strip_invariant_group:
              users.emplace_back(instr);
              worklist.push_back(instr);
              continue;
            }
          }

          if (isFree(instr)) {
            users.emplace_back(instr);
            continue;
          }

          if (isRealloc(instr)) {
            users.emplace_back(instr);
            worklist.push_back(instr);
            continue;
          }

          return false;

        case Instruction::Store: {
          StoreInst *si = cast<StoreInst>(instr);
          if (si->isVolatile() || si->getPointerOperand() != pi)
            return false;
          users.emplace_back(instr);
          continue;
        }
        }
        seqassertn(false, "missing a return?");
      }
    } while (!worklist.empty());
    return true;
  }

  bool isAllocSiteDemotable(llvm::Instruction *ai, uint64_t &size,
                            llvm::SmallVectorImpl<llvm::WeakTrackingVH> &users,
                            llvm::Align &stackAlignment, uint64_t maxSize = 1024) {
    using namespace llvm;

    // Should never be an invoke, so just check right away.
    if (isa<InvokeInst>(ai))
      return false;

    if (!(getFixedArg(*dyn_cast<CallBase>(&*ai), size) && 0 < size && size <= maxSize))
      return false;

    if (ai->getType()->getPointerAddressSpace() != 0)
      return false;
    const auto &layout = ai->getModule()->getDataLayout();
    auto returnAlignment = [](CallBase *call) {
      auto alignment = call->getRetAlign().valueOrOne();
      auto *callee = call->getCalledFunction();
      if (callee)
        alignment =
            std::max(alignment, callee->getAttributes().getRetAlignment().valueOrOne());
      return alignment;
    };
    auto allocator = getCalledFunction(ai)->getName();
    bool atomic = allocator == "seq_alloc_atomic" ||
                  allocator == "seq_alloc_atomic_uncollectable";
    auto explicitAlignment = returnAlignment(cast<CallBase>(ai));
    auto heapAlignment = getHeapAlignment(layout);
    stackAlignment = std::max(atomic ? Align(1) : layout.getPointerABIAlignment(0),
                              explicitAlignment);
    auto requireAlignment = [&](MaybeAlign required, Align available) {
      if (!required)
        return true;
      if (*required > available)
        return false;
      stackAlignment = std::max(stackAlignment, *required);
      return true;
    };
    APInt zeroOffset(layout.getIndexSizeInBits(0), 0);
    struct PointerInfo {
      Instruction *instruction;
      APInt offset;
      Align allocationAlignment;
      bool constantOffset;
    };
    SmallVector<PointerInfo, 4> worklist;
    SmallPtrSet<Instruction *, 16> visited;
    worklist.push_back(
        {ai, zeroOffset, std::max(heapAlignment, explicitAlignment), true});

    do {
      auto pointer = worklist.pop_back_val();
      auto *pi = pointer.instruction;
      if (!visited.insert(pi).second)
        continue;
      for (User *u : pi->users()) {
        Instruction *instr = cast<Instruction>(u);
        switch (instr->getOpcode()) {
        default:
          // Give up the moment we see something we can't handle.
          return false;

        case Instruction::AddrSpaceCast:
          return false;
        case Instruction::BitCast:
          worklist.push_back({instr, pointer.offset, pointer.allocationAlignment,
                              pointer.constantOffset});
          continue;
        case Instruction::GetElementPtr: {
          auto derived = pointer;
          derived.instruction = instr;
          auto *gep = cast<GEPOperator>(instr);
          APInt displacement(pointer.offset.getBitWidth(), 0);
          if (pointer.constantOffset &&
              gep->accumulateConstantOffset(layout, displacement)) {
            derived.offset += displacement;
          } else {
            derived.constantOffset = false;
          }
          worklist.push_back(derived);
          continue;
        }

        case Instruction::ICmp: {
          ICmpInst *cmp = cast<ICmpInst>(instr);
          // We can fold eq/ne comparisons with null to false/true, respectively.
          // We also fold comparisons in some conditions provided the alloc has
          // not escaped (see isNeverEqualToUnescapedAlloc).
          if (!cmp->isEquality())
            return false;
          unsigned otherIndex = (cmp->getOperand(0) == pi) ? 1 : 0;
          if (!isNeverEqualToUnescapedAlloc(cmp->getOperand(otherIndex), ai))
            return false;
          continue;
        }

        case Instruction::Call: {
          auto *call = cast<CallBase>(instr);
          if (call->hasOperandBundles())
            return false;
          auto *callee = call->getCalledFunction();
          for (unsigned index = 0; index < call->arg_size(); ++index) {
            if (call->getArgOperand(index) != pi)
              continue;
            if (!requireAlignment(call->getParamAlign(index),
                                  pointer.allocationAlignment) ||
                (callee &&
                 !requireAlignment(callee->getAttributes().getParamAlignment(index),
                                   pointer.allocationAlignment)))
              return false;
          }
          // Ignore no-op and store intrinsics.
          if (IntrinsicInst *intrinsic = dyn_cast<IntrinsicInst>(instr)) {
            switch (intrinsic->getIntrinsicID()) {
            default:
              return false;

            case Intrinsic::memmove:
            case Intrinsic::memcpy:
            case Intrinsic::memset: {
              MemIntrinsic *MI = cast<MemIntrinsic>(intrinsic);
              if (MI->isVolatile())
                return false;
              LLVM_FALLTHROUGH;
            }
            case Intrinsic::assume:
            case Intrinsic::invariant_start:
            case Intrinsic::invariant_end:
            case Intrinsic::lifetime_start:
            case Intrinsic::lifetime_end:
              users.emplace_back(instr);
              continue;
            case Intrinsic::launder_invariant_group:
            case Intrinsic::strip_invariant_group:
              if (!requireAlignment(returnAlignment(call), pointer.allocationAlignment))
                return false;
              users.emplace_back(instr);
              worklist.push_back({instr, pointer.offset, pointer.allocationAlignment,
                                  pointer.constantOffset});
              continue;
            }
          }

          if (isFree(instr)) {
            users.emplace_back(instr);
            continue;
          }

          if (isRealloc(instr)) {
            if (call->getArgOperand(0) != pi || !pointer.constantOffset ||
                !pointer.offset.isZero())
              return false;
            // If the realloc also has constant small size,
            // then we can just update the assumed size to be
            // max of original alloc's and this realloc's.
            uint64_t newSize = 0;
            if (getFixedArg(*dyn_cast<CallBase>(instr), newSize, 1) &&
                (0 < newSize && newSize <= maxSize)) {
              size = std::max(size, newSize);
            } else {
              return false;
            }

            users.emplace_back(instr);
            auto reallocAlignment = returnAlignment(call);
            stackAlignment = std::max(stackAlignment, reallocAlignment);
            worklist.push_back(
                {instr, zeroOffset, std::max(heapAlignment, reallocAlignment), true});
            continue;
          }

          if (!callee || call->isMustTailCall() || call->getType()->isPointerTy())
            return false;
          for (unsigned index = 0; index < call->arg_size(); ++index) {
            if (call->getArgOperand(index) != pi)
              continue;
            bool noFree = call->hasFnAttr(llvm::Attribute::NoFree) ||
                          call->paramHasAttr(index, llvm::Attribute::NoFree);
            if (!call->paramHasAttr(index, llvm::Attribute::NoCapture) || !noFree)
              return false;
          }
          stackAlignment = std::max(stackAlignment, pointer.allocationAlignment);
          users.emplace_back(instr);
          continue;
        }

        case Instruction::Store: {
          StoreInst *si = cast<StoreInst>(instr);
          if (si->isVolatile() || si->getPointerOperand() != pi ||
              !requireAlignment(si->getAlign(), pointer.allocationAlignment))
            return false;
          continue;
        }

        case Instruction::Load: {
          LoadInst *li = cast<LoadInst>(instr);
          if (li->isVolatile() ||
              !requireAlignment(li->getAlign(), pointer.allocationAlignment))
            return false;
          continue;
        }
        }
        seqassertn(false, "missing a return?");
      }
    } while (!worklist.empty());
    return true;
  }

  bool isAggregateFieldUnused(llvm::Argument *argument,
                              llvm::ArrayRef<unsigned> indices, unsigned &budget,
                              llvm::SmallPtrSetImpl<llvm::Function *> &active) {
    using namespace llvm;
    using IndexPath = SmallVector<unsigned, 2>;
    using IndexPaths = SmallVector<IndexPath, 2>;
    auto *function = argument->getParent();
    if (!function->hasExactDefinition() || active.contains(function) ||
        active.size() >= 8)
      return false;
    active.insert(function);
    auto cleanup = make_scope_exit([&] { active.erase(function); });

    SmallVector<std::pair<llvm::Value *, IndexPath>, 16> worklist;
    SmallDenseMap<llvm::Value *, IndexPaths> visited;
    auto enqueue = [&](llvm::Value *value, ArrayRef<unsigned> path) {
      auto &paths = visited[value];
      if (llvm::is_contained(paths, path))
        return;
      paths.emplace_back(path.begin(), path.end());
      worklist.emplace_back(value, paths.back());
    };
    auto startsWith = [](ArrayRef<unsigned> path, ArrayRef<unsigned> prefix) {
      return path.size() >= prefix.size() &&
             std::equal(prefix.begin(), prefix.end(), path.begin());
    };
    enqueue(argument, indices);
    while (!worklist.empty()) {
      auto [value, path] = worklist.pop_back_val();
      for (auto *user : value->users()) {
        if (!budget)
          return false;
        --budget;
        auto *instruction = dyn_cast<Instruction>(user);
        if (!instruction)
          return false;
        switch (instruction->getOpcode()) {
        case Instruction::PHI:
        case Instruction::Freeze:
          enqueue(instruction, path);
          break;
        case Instruction::Select:
          if (cast<SelectInst>(instruction)->getCondition() == value)
            return false;
          enqueue(instruction, path);
          break;
        case Instruction::InsertValue: {
          auto *insert = cast<InsertValueInst>(instruction);
          if (insert->getAggregateOperand() == value &&
              !startsWith(path, insert->getIndices()))
            enqueue(insert, path);
          if (insert->getInsertedValueOperand() == value) {
            IndexPath nested(insert->getIndices());
            nested.append(path.begin(), path.end());
            enqueue(insert, nested);
          }
          break;
        }
        case Instruction::ExtractValue: {
          auto *extract = cast<ExtractValueInst>(instruction);
          if (startsWith(path, extract->getIndices()))
            enqueue(extract,
                    ArrayRef<unsigned>(path).drop_front(extract->getIndices().size()));
          break;
        }
        case Instruction::Call:
        case Instruction::Invoke: {
          auto *call = cast<CallBase>(instruction);
          auto *callee = call->getCalledFunction();
          if (path.empty() || !callee || call->hasOperandBundles())
            return false;
          for (unsigned index = 0; index < call->arg_size(); ++index) {
            if (call->getArgOperand(index) == value &&
                (index >= callee->arg_size() ||
                 !isAggregateFieldUnused(callee->getArg(index), path, budget, active)))
              return false;
          }
          break;
        }
        default:
          return false;
        }
      }
    }
    return true;
  }

  bool isAllocSiteHoistable(llvm::Instruction *ai, llvm::Loop &loop,
                            llvm::CycleInfo &cycles,
                            llvm::SmallVectorImpl<llvm::CallInst *> &releases) {
    using namespace llvm;

    auto inIrreducibleCycle = [&](Instruction *ins) {
      auto *cycle = cycles.getCycle(ins->getParent());
      while (cycle) {
        if (!cycle->isReducible())
          return true;
        cycle = cycle->getParentCycle();
      }
      return false;
    };

    auto anySubLoopContains = [&](Instruction *ins) {
      for (auto *sub : loop.getSubLoops()) {
        if (sub->contains(ins))
          return true;
      }
      return false;
    };

    // Some preliminary checks
    auto *parent = ai->getParent();
    if (isa<InvokeInst>(ai) || !loop.hasLoopInvariantOperands(ai) ||
        anySubLoopContains(ai) || inIrreducibleCycle(ai))
      return false;

    // Track the aggregate field paths that can contain the allocation. An empty path
    // means that the value itself is derived from the allocation.
    using IndexPath = SmallVector<unsigned, 2>;
    using IndexPaths = SmallVector<IndexPath, 2>;
    SmallDenseMap<Instruction *, IndexPaths> provenance;

    std::deque<Instruction *> worklist;
    SmallSet<Instruction *, 20> pending;
    auto addProvenance = [&](Instruction *instr, ArrayRef<unsigned> path) {
      auto &paths = provenance[instr];
      if (llvm::find(paths, path) != paths.end())
        return;
      paths.emplace_back(path.begin(), path.end());
      if (!pending.contains(instr)) {
        pending.insert(instr);
        worklist.push_front(instr);
      }
    };
    auto propagate = [&](Instruction *dest, Instruction *source) {
      for (const auto &path : provenance[source])
        addProvenance(dest, path);
    };
    auto startsWith = [](ArrayRef<unsigned> path, ArrayRef<unsigned> prefix) {
      return path.size() >= prefix.size() &&
             std::equal(prefix.begin(), prefix.end(), path.begin());
    };
    addProvenance(ai, {});

    do {
      Instruction *pi = worklist.back();
      worklist.pop_back();
      pending.erase(pi);

      for (User *u : pi->users()) {
        Instruction *instr = cast<Instruction>(u);
        if (!loop.contains(instr))
          return false;

        switch (instr->getOpcode()) {
        default:
          // Give up the moment we see something we can't handle.
          return false;

        case Instruction::PHI:
          if (instr->getParent() == loop.getHeader())
            return false;
          propagate(instr, pi);
          continue;

        case Instruction::Select:
        case Instruction::Freeze:
          propagate(instr, pi);
          continue;

        case Instruction::PtrToInt:
        case Instruction::IntToPtr:
        case Instruction::Add:
        case Instruction::Sub:
        case Instruction::AddrSpaceCast:
        case Instruction::BitCast:
        case Instruction::GetElementPtr: {
          for (const auto &path : provenance[pi]) {
            if (!path.empty())
              return false;
          }
          addProvenance(instr, {});
          continue;
        }

        case Instruction::InsertValue: {
          auto *insert = cast<InsertValueInst>(instr);
          auto indices = insert->getIndices();
          if (insert->getAggregateOperand() == pi) {
            for (const auto &path : provenance[pi]) {
              if (!startsWith(path, indices))
                addProvenance(instr, path);
            }
          }
          if (insert->getInsertedValueOperand() == pi) {
            for (const auto &path : provenance[pi]) {
              IndexPath result(indices.begin(), indices.end());
              result.append(path);
              addProvenance(instr, result);
            }
          }
          continue;
        }

        case Instruction::ExtractValue: {
          auto indices = cast<ExtractValueInst>(instr)->getIndices();
          for (const auto &path : provenance[pi]) {
            if (startsWith(path, indices))
              addProvenance(instr, ArrayRef<unsigned>(path).drop_front(indices.size()));
          }
          continue;
        }

        case Instruction::ICmp:
          continue;

        case Instruction::Call:
        case Instruction::Invoke:
          // Ignore no-op and store intrinsics.
          if (IntrinsicInst *intrinsic = dyn_cast<IntrinsicInst>(instr)) {
            switch (intrinsic->getIntrinsicID()) {
            default:
              return false;

            case Intrinsic::memmove:
            case Intrinsic::memcpy:
            case Intrinsic::memset: {
              MemIntrinsic *MI = cast<MemIntrinsic>(intrinsic);
              if (MI->isVolatile())
                return false;
              LLVM_FALLTHROUGH;
            }
            case Intrinsic::assume:
            case Intrinsic::invariant_start:
            case Intrinsic::invariant_end:
            case Intrinsic::lifetime_start:
            case Intrinsic::lifetime_end:
              continue;
            case Intrinsic::launder_invariant_group:
            case Intrinsic::strip_invariant_group:
              addProvenance(instr, {});
              continue;
            }
          }
          {
            auto *call = cast<CallBase>(instr);

            if (isFree(call)) {
              auto *release = dyn_cast<CallInst>(call);
              // May-alias provenance is enough for reads, but removing a free
              // requires the exact owner, not a select/PHI of unrelated buffers.
              if (!release || release->isMustTailCall() ||
                  release->hasOperandBundles() || release->arg_size() != 1 ||
                  !release->use_empty() ||
                  release->getArgOperand(0)->stripPointerCasts() != ai)
                return false;
              if (!llvm::is_contained(releases, release))
                releases.push_back(release);
              continue;
            }

            for (unsigned i = 0; i < call->arg_size(); i++) {
              if (call->getArgOperand(i) != pi)
                continue;

              // Metadata helpers may ignore the pointer field even though their
              // aggregate ABI cannot express LLVM's pointer capture attributes.
              bool aggregate = false;
              unsigned budget = 256;
              SmallPtrSet<Function *, 8> active;
              for (const auto &path : provenance[pi]) {
                if (path.empty())
                  continue;
                auto *callee = call->getCalledFunction();
                if (!callee || i >= callee->arg_size() || call->hasOperandBundles() ||
                    !isAggregateFieldUnused(callee->getArg(i), path, budget, active))
                  return false;
                aggregate = true;
              }
              if (aggregate)
                continue;

              // byval is okay because callee sees a copy.
              if (call->paramHasAttr(i, llvm::Attribute::ByVal))
                continue;

              // Conservative: do not handle calls that may return this pointer.
              if (call->getType()->isPointerTy())
                return false;

              // Reusing the allocation is safe only if the call can neither
              // retain nor free it. Read-only does not imply either property.
              bool noFree = call->hasFnAttr(llvm::Attribute::NoFree) ||
                            call->paramHasAttr(i, llvm::Attribute::NoFree);
              if (!call->paramHasAttr(i, llvm::Attribute::NoCapture) || !noFree)
                return false;
            }
          }
          continue;

        case Instruction::Store: {
          StoreInst *si = cast<StoreInst>(instr);
          if (si->isVolatile() || si->getPointerOperand() != pi)
            return false;
          continue;
        }

        case Instruction::Load: {
          LoadInst *li = cast<LoadInst>(instr);
          if (li->isVolatile())
            return false;
          continue;
        }
        }
        seqassertn(false, "missing a return?");
      }
    } while (!worklist.empty());
    return true;
  }
};

/// Lowers allocations of known, small size to alloca when possible.
/// Also removes unused allocations.
struct AllocationRemover : public llvm::PassInfoMixin<AllocationRemover> {
  AllocInfo info;

  explicit AllocationRemover(
      std::vector<std::string> allocators = {"seq_alloc", "seq_alloc_atomic",
                                             "seq_alloc_uncollectable",
                                             "seq_alloc_atomic_uncollectable"},
      const std::string &realloc = "seq_realloc", const std::string &free = "seq_free")
      : info(std::move(allocators), realloc, free) {}

  void getErasesAndReplacementsForAlloc(
      llvm::Instruction &mi, llvm::SmallPtrSetImpl<llvm::Instruction *> &erase,
      llvm::SmallVectorImpl<std::pair<llvm::Instruction *, llvm::Value *>> &replace,
      llvm::SmallVectorImpl<llvm::AllocaInst *> &alloca,
      llvm::SmallVectorImpl<llvm::CallInst *> &untail) {
    using namespace llvm;

    uint64_t size = 0;
    SmallVector<WeakTrackingVH, 64> users;

    if (info.isAllocSiteRemovable(&mi, users)) {
      for (unsigned i = 0, e = users.size(); i != e; ++i) {
        if (!users[i])
          continue;

        Instruction *instr = cast<Instruction>(&*users[i]);
        if (ICmpInst *cmp = dyn_cast<ICmpInst>(instr)) {
          replace.emplace_back(
              cmp, ConstantInt::get(llvm::Type::getInt1Ty(cmp->getContext()),
                                    cmp->isFalseWhenEqual()));
        } else if (!isa<StoreInst>(instr)) {
          // Casts, GEP, or anything else: we're about to delete this instruction,
          // so it can not have any valid uses.
          replace.emplace_back(instr, PoisonValue::get(instr->getType()));
        }
        erase.insert(instr);
      }
      erase.insert(&mi);
      return;
    } else {
      users.clear();
    }

    Align stackAlignment;
    if (info.isAllocSiteDemotable(&mi, size, users, stackAlignment)) {
      auto *replacement = new AllocaInst(
          llvm::Type::getInt8Ty(mi.getContext()), 0,
          ConstantInt::get(llvm::Type::getInt64Ty(mi.getContext()), size),
          stackAlignment);
      alloca.push_back(replacement);
      replace.emplace_back(&mi, replacement);
      erase.insert(&mi);

      for (unsigned i = 0, e = users.size(); i != e; ++i) {
        if (!users[i])
          continue;

        Instruction *instr = cast<Instruction>(&*users[i]);
        if (info.isFree(instr)) {
          erase.insert(instr);
        } else if (info.isRealloc(instr)) {
          replace.emplace_back(instr, replacement);
          erase.insert(instr);
        } else if (auto *ci = dyn_cast<CallInst>(&*instr)) {
          if (ci->isTailCall() || ci->isMustTailCall())
            untail.push_back(ci);
        }
      }
    }
  }

  llvm::PreservedAnalyses run(llvm::Function &func, llvm::FunctionAnalysisManager &am) {
    using namespace llvm;

    SmallSet<Instruction *, 32> erase;
    SmallVector<std::pair<Instruction *, llvm::Value *>, 32> replace;
    SmallVector<AllocaInst *, 32> alloca;
    SmallVector<CallInst *, 32> untail;

    for (inst_iterator instr = inst_begin(func), end = inst_end(func); instr != end;
         ++instr) {
      auto *cb = dyn_cast<CallBase>(&*instr);
      if (!cb || !info.isAlloc(cb))
        continue;

      getErasesAndReplacementsForAlloc(*cb, erase, replace, alloca, untail);
    }

    for (auto *A : alloca) {
      A->insertBefore(func.getEntryBlock().getFirstNonPHI());
    }

    for (auto *C : untail) {
      C->setTailCall(false);
    }

    for (auto &P : replace) {
      P.first->replaceAllUsesWith(P.second);
    }

    for (auto *I : erase) {
      I->dropAllReferences();
    }

    for (auto *I : erase) {
      I->eraseFromParent();
    }

    if (!erase.empty() || !replace.empty() || !alloca.empty() || !untail.empty())
      return PreservedAnalyses::none();
    else
      return PreservedAnalyses::all();
  }
};

/// Hoists allocations that are inside a loop out of the loop.
struct AllocationHoister : public llvm::PassInfoMixin<AllocationHoister> {
  AllocInfo info;

  explicit AllocationHoister(std::vector<std::string> allocators = {"seq_alloc",
                                                                    "seq_alloc_atomic"},
                             const std::string &realloc = "seq_realloc",
                             const std::string &free = "seq_free")
      : info(std::move(allocators), realloc, free) {}

  bool processLoop(llvm::Loop &loop, llvm::LoopInfo &loops, llvm::CycleInfo &cycles,
                   llvm::PostDominatorTree &postdom) {
    auto *preheader = loop.getLoopPreheader();
    if (!preheader)
      return false;

    llvm::SmallVector<llvm::BasicBlock *, 4> exits;
    loop.getUniqueExitBlocks(exits);
    bool canRelease =
        loop.hasDedicatedExits() && !exits.empty() &&
        llvm::none_of(exits, [](llvm::BasicBlock *block) { return block->isEHPad(); });
    struct Candidate {
      llvm::CallBase *allocation;
      llvm::SmallVector<llvm::CallInst *, 4> releases;
    };
    llvm::SmallVector<Candidate, 8> hoist;
    for (auto *block : loop.blocks()) {
      for (auto &ins : *block) {
        if (!info.isAlloc(&ins))
          continue;
        Candidate candidate{llvm::cast<llvm::CallBase>(&ins), {}};
        if (info.isAllocSiteHoistable(&ins, loop, cycles, candidate.releases) &&
            (candidate.releases.empty() || canRelease))
          hoist.push_back(std::move(candidate));
      }
    }

    if (hoist.empty())
      return false;

    auto *terminator = preheader->getTerminator();
    auto *parent = preheader->getParent();
    auto *M = preheader->getModule();
    auto &C = preheader->getContext();

    llvm::IRBuilder<> B(C);
    auto *ptr = B.getPtrTy();
    llvm::DomTreeUpdater dtu(postdom, llvm::DomTreeUpdater::UpdateStrategy::Lazy);
    bool changed = false;

    for (auto &candidate : hoist) {
      auto *ins = candidate.allocation;
      llvm::AllocaInst *cache = nullptr;
      if (postdom.dominates(ins, preheader->getTerminator())) {
        // Simple case - loop must execute allocation, so
        // just hoist it directly.
        ins->removeFromParent();
        ins->insertBefore(preheader->getTerminator());
      } else {
        // Complex case - loop might not execute allocation,
        // so have to keep it where it is but cache it.
        // Transformation is as follows:
        //   Before:
        //     p = alloc(n)
        //   After:
        //     if cache is null:
        //       p = alloc(n)
        //       cache = p
        //     else:
        //       p = cache

        // Don't process small allocations this way since it can introduce
        // more complexity/branches.
        if (auto *ci = llvm::dyn_cast<llvm::ConstantInt>(ins->getArgOperand(0))) {
          if (ci->getZExtValue() <= 1024)
            continue;
        }

        B.SetInsertPointPastAllocas(parent);
        cache = B.CreateAlloca(ptr);
        cache->setName("alloc_hoist.cache");
        B.SetInsertPoint(terminator);
        B.CreateStore(llvm::ConstantPointerNull::get(ptr), cache);
        B.SetInsertPoint(ins);
        auto *cachedAlloc = B.CreateLoad(ptr, cache);

        // Split the block at the call site
        llvm::BasicBlock *allocYes = nullptr;
        llvm::BasicBlock *allocNo = nullptr;
        llvm::SplitBlockAndInsertIfThenElse(B.CreateIsNull(cachedAlloc), ins, &allocYes,
                                            &allocNo,
                                            /*UnreachableThen=*/false,
                                            /*UnreachableElse=*/false,
                                            /*BranchWeights=*/nullptr, &dtu, &loops);

        B.SetInsertPoint(&allocYes->getSingleSuccessor()->front());
        llvm::PHINode *phi = B.CreatePHI(ptr, 2);
        ins->replaceAllUsesWith(phi);

        ins->removeFromParent();
        ins->insertBefore(allocYes->getTerminator());
        B.SetInsertPoint(allocYes->getTerminator());
        B.CreateStore(ins, cache);

        phi->addIncoming(ins, allocYes);
        phi->addIncoming(cachedAlloc, allocNo);
      }
      if (!candidate.releases.empty()) {
        auto *release = candidate.releases.front();
        // The cache is reset per loop entry; seq_free(NULL) also handles exits
        // on which lazy allocation never ran. Do not copy nonnull call-site attrs.
        for (auto *exit : exits) {
          B.SetInsertPoint(exit, exit->getFirstInsertionPt());
          llvm::Value *owner = ins;
          if (cache)
            owner = B.CreateLoad(ptr, cache);
          auto *cleanup = B.CreateCall(release->getCalledFunction(), {owner});
          cleanup->setCallingConv(release->getCallingConv());
        }
        for (auto *release : candidate.releases)
          release->eraseFromParent();
      }
      changed = true;
    }

    dtu.flush();
    return changed;
  }

  llvm::PreservedAnalyses run(llvm::Function &F, llvm::FunctionAnalysisManager &am) {
    auto &loops = am.getResult<llvm::LoopAnalysis>(F);
    auto &cycles = am.getResult<llvm::CycleAnalysis>(F);
    auto &postdom = am.getResult<llvm::PostDominatorTreeAnalysis>(F);
    bool changed = false;
    llvm::SmallPriorityWorklist<llvm::Loop *, 4> worklist;
    llvm::appendLoopsToWorklist(loops, worklist);

    while (!worklist.empty())
      changed |= processLoop(*worklist.pop_back_val(), loops, cycles, postdom);

    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
  }
};

struct AllocationAutoFree : public llvm::PassInfoMixin<AllocationAutoFree> {
  AllocInfo info;

  explicit AllocationAutoFree(
      std::vector<std::string> allocators = {"seq_alloc", "seq_alloc_atomic",
                                             "seq_alloc_uncollectable",
                                             "seq_alloc_atomic_uncollectable"},
      const std::string &realloc = "seq_realloc", const std::string &free = "seq_free")
      : info(std::move(allocators), realloc, free) {}

  llvm::PreservedAnalyses run(llvm::Function &F, llvm::FunctionAnalysisManager &FAM) {
    // Get the necessary analysis results.
    auto &MSSA = FAM.getResult<llvm::MemorySSAAnalysis>(F);
    auto &TLI = FAM.getResult<llvm::TargetLibraryAnalysis>(F);
    auto &AA = FAM.getResult<llvm::AAManager>(F);
    auto &DT = FAM.getResult<llvm::DominatorTreeAnalysis>(F);
    auto &PDT = FAM.getResult<llvm::PostDominatorTreeAnalysis>(F);
    auto &LI = FAM.getResult<llvm::LoopAnalysis>(F);
    auto &CI = FAM.getResult<llvm::CycleAnalysis>(F);
    bool Changed = false;

    // Traverse the function to find allocs and insert corresponding frees.
    for (auto &BB : F) {
      for (auto &I : BB) {
        if (auto *Alloc = llvm::dyn_cast<llvm::CallInst>(&I)) {
          auto *Callee = Alloc->getCalledFunction();
          if (!Callee || !Callee->isDeclaration())
            continue;

          if (info.isAlloc(Alloc)) {
            if (llvm::PointerMayBeCaptured(Alloc, /*ReturnCaptures=*/true,
                                           /*StoreCaptures=*/true))
              continue;

            Changed |= insertFree(Alloc, F, DT, PDT, LI, CI);
          }
        }
      }
    }

    return (Changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all());
  }

  bool insertFree(llvm::Instruction *Alloc, llvm::Function &F, llvm::DominatorTree &DT,
                  llvm::PostDominatorTree &PDT, llvm::LoopInfo &LI,
                  llvm::CycleInfo &CI) {
    llvm::SmallVector<llvm::Value *, 8> Worklist;
    llvm::SmallPtrSet<llvm::Value *, 8> Visited;
    llvm::SmallVector<llvm::BasicBlock *, 8> UseBlocks;

    // We need to find a basic block that:
    //   1. Post-dominates the allocation block (so we always free it)
    //   2. Is dominated by the allocation block (so the use is valid)
    //   3. Post-dominates all uses

    // Start with the original pointer.
    Worklist.push_back(Alloc);
    UseBlocks.push_back(Alloc->getParent());

    // Track all blocks where the pointer or its derived values are used.
    while (!Worklist.empty()) {
      auto *CurrentPtr = Worklist.pop_back_val();
      if (!Visited.insert(CurrentPtr).second)
        continue;

      // Traverse all users of the current pointer.
      for (auto *U : CurrentPtr->users()) {
        if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(U)) {
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(Inst))
            if (call->getCalledFunction() && info.isFree(call->getCalledFunction()))
              return false;

          if (llvm::isa<llvm::GetElementPtrInst>(Inst) ||
              llvm::isa<llvm::BitCastInst>(Inst) || llvm::isa<llvm::PHINode>(Inst) ||
              llvm::isa<llvm::SelectInst>(Inst)) {
            Worklist.push_back(Inst);
          } else {
            // If this is a real use, record the block.
            UseBlocks.push_back(Inst->getParent());
          }
        }
      }
    }

    // Find the closest post-dominating block of all the use blocks.
    llvm::BasicBlock *PostDomBlock = nullptr;
    for (auto *BB : UseBlocks) {
      if (!PostDomBlock) {
        PostDomBlock = BB;
      } else {
        PostDomBlock = PDT.findNearestCommonDominator(PostDomBlock, BB);
        if (!PostDomBlock) {
          return false;
        }
      }
    }

    auto *allocLoop = LI.getLoopFor(Alloc->getParent());
    auto *freeLoop = LI.getLoopFor(PostDomBlock);

    while (allocLoop != freeLoop) {
      if (!freeLoop)
        return false;
      PostDomBlock = freeLoop->getExitBlock();
      if (!PostDomBlock)
        return false;
      freeLoop = LI.getLoopFor(PostDomBlock);
    }

    if (!DT.dominates(Alloc->getParent(), PostDomBlock)) {
      return false;
    }

    llvm::IRBuilder<> B(PostDomBlock->getTerminator());
    auto *FreeFunc = F.getParent()->getFunction(info.free);
    if (!FreeFunc) {
      FreeFunc = llvm::Function::Create(
          llvm::FunctionType::get(B.getVoidTy(), {B.getPtrTy()}, false),
          llvm::Function::ExternalLinkage, info.free, F.getParent());
      FreeFunc->setWillReturn();
      FreeFunc->setDoesNotThrow();
    }

    // Add free
    B.CreateCall(FreeFunc, Alloc);

    return true;
  }
};

/// Sometimes coroutine lowering produces hard-to-analyze loops involving
/// function pointer comparisons. This pass puts them into a somewhat
/// easier-to-analyze form.
struct CoroBranchSimplifier : public llvm::PassInfoMixin<CoroBranchSimplifier> {
  static bool mergeGuardedState(llvm::Loop &loop) {
    llvm::SmallVector<llvm::PHINode *, 8> states;
    for (auto &phi : loop.getHeader()->phis())
      if (phi.getType()->isPointerTy())
        states.push_back(&phi);
    if (states.size() > 8)
      return false;
    for (unsigned first = 0; first < states.size(); ++first) {
      for (unsigned second = first + 1; second < states.size(); ++second) {
        auto *leftRoot = states[first];
        auto *rightRoot = states[second];
        llvm::SmallVector<std::pair<llvm::Value *, llvm::Value *>, 16> visited;
        std::function<bool(llvm::Value *, llvm::Value *, llvm::BasicBlock *,
                           llvm::BasicBlock *)>
            equivalent = [&](llvm::Value *left, llvm::Value *right,
                             llvm::BasicBlock *predecessor,
                             llvm::BasicBlock *successor) {
              if (left == right)
                return true;
              if (predecessor) {
                auto *branch =
                    llvm::dyn_cast<llvm::BranchInst>(predecessor->getTerminator());
                auto *compare =
                    branch && branch->isConditional()
                        ? llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition())
                        : nullptr;
                if (compare && compare->isEquality()) {
                  auto *tested =
                      getNonNullOperand(compare->getOperand(0), compare->getOperand(1));
                  auto *other = getNonNullOperand(left, right);
                  bool same =
                      tested && other &&
                      (tested == other || (tested == leftRoot && other == rightRoot) ||
                       (tested == rightRoot && other == leftRoot));
                  unsigned nullEdge =
                      compare->getPredicate() == llvm::CmpInst::ICMP_EQ ? 0 : 1;
                  if (same && branch->getSuccessor(nullEdge) == successor &&
                      branch->getSuccessor(1 - nullEdge) != successor)
                    return true;
                }
              }
              auto *leftPhi = llvm::dyn_cast<llvm::PHINode>(left);
              auto *rightPhi = llvm::dyn_cast<llvm::PHINode>(right);
              if (!leftPhi || !rightPhi ||
                  leftPhi->getParent() != rightPhi->getParent())
                return false;
              auto pair = std::make_pair(left, right);
              if (llvm::is_contained(visited, pair))
                return true;
              if (visited.size() == 16)
                return false;
              visited.push_back(pair);
              for (unsigned index = 0; index < leftPhi->getNumIncomingValues();
                   ++index) {
                auto *block = leftPhi->getIncomingBlock(index);
                if (!equivalent(leftPhi->getIncomingValue(index),
                                rightPhi->getIncomingValueForBlock(block), block,
                                leftPhi->getParent()))
                  return false;
              }
              return true;
            };
        if (equivalent(leftRoot, rightRoot, nullptr, nullptr)) {
          rightRoot->replaceAllUsesWith(leftRoot);
          rightRoot->eraseFromParent();
          return true;
        }
      }
    }
    return false;
  }

  static llvm::Value *getNonNullOperand(llvm::Value *op1, llvm::Value *op2) {
    auto *ptr = llvm::dyn_cast<llvm::PointerType>(op1->getType());
    if (!ptr)
      return nullptr;

    auto *c1 = llvm::dyn_cast<llvm::Constant>(op1);
    auto *c2 = llvm::dyn_cast<llvm::Constant>(op2);
    const bool isNull1 = (c1 && c1->isNullValue());
    const bool isNull2 = (c2 && c2->isNullValue());
    if (!(isNull1 ^ isNull2))
      return nullptr;
    return isNull1 ? op2 : op1;
  }

  llvm::PreservedAnalyses run(llvm::Loop &loop, llvm::LoopAnalysisManager &am,
                              llvm::LoopStandardAnalysisResults &ar,
                              llvm::LPMUpdater &u) {
    bool changed = mergeGuardedState(loop);
    for (auto *block : loop.blocks()) {
      for (auto &instruction : llvm::make_early_inc_range(*block)) {
        auto *compare = llvm::dyn_cast<llvm::ICmpInst>(&instruction);
        if (!compare || !compare->isEquality())
          continue;
        auto *phi = llvm::dyn_cast_or_null<llvm::PHINode>(
            getNonNullOperand(compare->getOperand(0), compare->getOperand(1)));
        if (!phi || phi->getNumIncomingValues() > 8)
          continue;
        llvm::SmallVector<llvm::Constant *, 8> values;
        for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
          auto *value = phi->getIncomingValue(index);
          bool isNull = llvm::isa<llvm::ConstantPointerNull>(value);
          auto *predecessor = phi->getIncomingBlock(index);
          llvm::SimplifyQuery query(phi->getModule()->getDataLayout(), &ar.DT, &ar.AC,
                                    predecessor->getTerminator());
          if (!isNull && !llvm::isKnownNonZero(value, query))
            break;
          values.push_back(llvm::ConstantInt::get(
              compare->getType(),
              isNull == (compare->getPredicate() == llvm::CmpInst::ICMP_EQ)));
        }
        if (values.size() != phi->getNumIncomingValues())
          continue;
        auto *condition = llvm::PHINode::Create(compare->getType(), values.size(),
                                                "coro.done", phi->getIterator());
        for (unsigned index = 0; index < values.size(); ++index)
          condition->addIncoming(values[index], phi->getIncomingBlock(index));
        compare->replaceAllUsesWith(condition);
        compare->eraseFromParent();
        changed = true;
      }
    }
    if (changed)
      return llvm::PreservedAnalyses::none();
    if (auto *exit = loop.getExitingBlock()) {
      if (auto *br = llvm::dyn_cast<llvm::BranchInst>(exit->getTerminator())) {
        if (!br->isConditional() || br->getNumSuccessors() != 2 ||
            loop.contains(br->getSuccessor(0)) || !loop.contains(br->getSuccessor(1)))
          return llvm::PreservedAnalyses::all();

        auto *cond = br->getCondition();
        if (auto *cmp = llvm::dyn_cast<llvm::CmpInst>(cond)) {
          if (cmp->getPredicate() != llvm::CmpInst::Predicate::ICMP_EQ)
            return llvm::PreservedAnalyses::all();

          if (auto *f = getNonNullOperand(cmp->getOperand(0), cmp->getOperand(1))) {
            if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(f)) {
              if (auto *g =
                      getNonNullOperand(sel->getTrueValue(), sel->getFalseValue())) {
                // If we can deduce that g is not null, we can replace the condition.
                if (auto *phi = llvm::dyn_cast<llvm::PHINode>(g)) {
                  bool ok = true;
                  for (unsigned i = 0; i < phi->getNumIncomingValues(); i++) {
                    auto *phiBlock = phi->getIncomingBlock(i);
                    auto *phiValue = phi->getIncomingValue(i);

                    if (auto *c = llvm::dyn_cast<llvm::Constant>(phiValue)) {
                      if (c->isNullValue()) {
                        ok = false;
                        break;
                      }
                    } else {
                      // There is no way for the value to be null if the incoming phi
                      // value is predicated on this exit condition, which checks for a
                      // non-null function pointer.

                      if (phiBlock != exit || phiValue != f) {
                        ok = false;
                        break;
                      }
                    }
                  }
                  if (!ok)
                    return llvm::PreservedAnalyses::all();

                  br->setCondition(sel->getCondition());
                  return llvm::PreservedAnalyses::none();
                }
              }
            }
          }
        }
      }
    }
    return llvm::PreservedAnalyses::all();
  }
};

// Unrolling before coroutine lowering duplicates suspension states, which can leave
// a dispatch switch that prevents otherwise constant generator reductions from
// folding. Delay unrolling until those suspension points have been lowered away.
struct CoroUnrollControl : public llvm::PassInfoMixin<CoroUnrollControl> {
  static bool hasSuspension(llvm::BasicBlock &block) {
    for (auto &instruction : block)
      if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&instruction))
        if (intrinsic->getIntrinsicID() == llvm::Intrinsic::coro_suspend)
          return true;
    return false;
  }

  static llvm::MDNode *updateMetadata(llvm::LLVMContext &context,
                                      llvm::MDNode *identifier, bool suspends) {
    auto nameOf = [](llvm::Metadata *metadata) -> llvm::StringRef {
      auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(metadata);
      auto *name = node && node->getNumOperands()
                       ? llvm::dyn_cast_or_null<llvm::MDString>(node->getOperand(0))
                       : nullptr;
      return name ? name->getString() : llvm::StringRef();
    };
    bool protectedLoop = false;
    bool disabled = false;
    if (identifier)
      for (unsigned index = 1; index < identifier->getNumOperands(); ++index) {
        auto name = nameOf(identifier->getOperand(index));
        protectedLoop |= name == "codon.coro.unroll";
        disabled |= name == "llvm.loop.unroll.disable";
      }
    // Do not claim an existing disable hint: only our ownership marker authorizes
    // removing it later. Repeated visits to an already protected loop are a no-op.
    if ((suspends && disabled) || (!suspends && !protectedLoop))
      return identifier;

    // Preserve unrelated hints. Operand zero must refer to the new loop ID itself,
    // so reserve it here and fill it after constructing the distinct metadata node.
    llvm::SmallVector<llvm::Metadata *, 8> metadata{nullptr};
    if (identifier)
      for (unsigned index = 1; index < identifier->getNumOperands(); ++index) {
        auto name = nameOf(identifier->getOperand(index));
        if (name != "codon.coro.unroll" && name != "llvm.loop.unroll.disable")
          metadata.push_back(identifier->getOperand(index));
      }
    if (suspends)
      for (auto name : {"codon.coro.unroll", "llvm.loop.unroll.disable"})
        metadata.push_back(
            llvm::MDNode::get(context, llvm::MDString::get(context, name)));
    auto *replacement =
        metadata.size() > 1 ? llvm::MDNode::getDistinct(context, metadata) : nullptr;
    if (replacement)
      replacement->replaceOperandWith(0, replacement);
    return replacement;
  }

  llvm::PreservedAnalyses run(llvm::Loop &loop, llvm::LoopAnalysisManager &,
                              llvm::LoopStandardAnalysisResults &, llvm::LPMUpdater &) {
    // Check this loop, not the whole function: non-suspending inner loops in a
    // generator should retain ordinary unrolling even while its outer loop yields.
    bool suspends = false;
    for (auto *block : loop.blocks())
      suspends |= hasSuspension(*block);
    loop.setLoopID(
        updateMetadata(loop.getHeader()->getContext(), loop.getLoopID(), suspends));
    return llvm::PreservedAnalyses::all();
  }

  static void cleanup(llvm::Module &module) {
    for (auto &function : module) {
      if (llvm::any_of(function, hasSuspension))
        continue;
      // Lowering can leave loop metadata on branches that are no longer latches.
      // Once the function has no suspends, scan attachments directly so these
      // stale guards cannot survive merely because LoopInfo no longer sees them.
      for (auto &block : function)
        for (auto &instruction : block)
          if (auto *identifier = instruction.getMetadata(llvm::LLVMContext::MD_loop))
            instruction.setMetadata(
                llvm::LLVMContext::MD_loop,
                updateMetadata(module.getContext(), identifier, false));
    }
  }
};

// ElidesRepeatedGeneratorPulls: LLVM's cost-based inliner stops partway through
// repeated next() calls, leaving a heap frame and resume calls. Inline bounded
// resume bodies for local, nonescaping frames before the next O3 pipeline so
// scalar replacement can eliminate the generator protocol. Escaping frames and
// explicit noinline functions retain their ordinary coroutine implementation.
struct CoroResumeInliner : public llvm::PassInfoMixin<CoroResumeInliner> {
  llvm::PreservedAnalyses run(llvm::Module &module, llvm::ModuleAnalysisManager &) {
    bool changed = false;
    for (auto &function : module) {
      llvm::SmallVector<llvm::CallBase *, 16> calls;
      for (auto &block : function)
        for (auto &instruction : block) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
          auto *callee = call ? call->getCalledFunction() : nullptr;
          if (callee && callee != &function && callee->hasLocalLinkage() &&
              callee->hasFnAttribute("codon.generator") &&
              callee->getName().ends_with(".resume") && call->arg_size() == 1 &&
              !call->hasFnAttr(llvm::Attribute::NoInline) &&
              callee->getInstructionCount() <= 128)
            calls.push_back(call);
        }
      for (auto *call : calls) {
        if (function.getInstructionCount() +
                call->getCalledFunction()->getInstructionCount() >
            8192)
          break;
        auto *frame = llvm::getUnderlyingObject(call->getArgOperand(0));
        auto *allocation = llvm::dyn_cast<llvm::CallBase>(frame);
        auto *allocator = allocation ? allocation->getCalledFunction() : nullptr;
        if (!llvm::isa<llvm::AllocaInst>(frame) &&
            (!allocator || allocator->getName() != "seq_alloc"))
          continue;
        // ElidesRepeatedGeneratorPulls has up to 64 references to one frame;
        // the default capture-analysis budget gives up before proving it local.
        if (llvm::PointerMayBeCaptured(frame, /*ReturnCaptures=*/true,
                                       /*StoreCaptures=*/true,
                                       /*MaxUsesToExplore=*/8192))
          continue;
        llvm::InlineFunctionInfo info;
        changed |= llvm::InlineFunction(*call, info).isSuccess();
      }
    }
    return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
  }
};

struct OpenMPThreadIdOptimizer : public llvm::PassInfoMixin<OpenMPThreadIdOptimizer> {
  llvm::PreservedAnalyses run(llvm::Function &function,
                              llvm::FunctionAnalysisManager &) {
    if (!function.hasLocalLinkage() || function.use_empty() || function.arg_size() < 2)
      return llvm::PreservedAnalyses::all();

    bool forkCallback = function.getArg(0)->getType()->isPointerTy() &&
                        function.getArg(1)->getType()->isPointerTy();
    bool taskCallback = function.getArg(0)->getType()->isIntegerTy(32) &&
                        function.getArg(1)->getType()->isPointerTy();
    if (!forkCallback && !taskCallback)
      return llvm::PreservedAnalyses::all();

    for (auto &use : function.uses()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
      auto *callee = call ? call->getCalledFunction() : nullptr;
      if (!callee || !call->isArgOperand(&use))
        return llvm::PreservedAnalyses::all();
      if (forkCallback) {
        if (callee->getName() != "__kmpc_fork_call" || call->getArgOperandNo(&use) != 2)
          return llvm::PreservedAnalyses::all();
      } else {
        if (callee->getName() != "__kmpc_omp_task_alloc" ||
            call->getArgOperandNo(&use) != 5)
          return llvm::PreservedAnalyses::all();
        auto *flags = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
        if (!flags || !(flags->getZExtValue() & 1))
          return llvm::PreservedAnalyses::all();
      }
    }

    llvm::SmallVector<llvm::CallInst *, 8> globalQueries, teamQueries;
    for (auto &block : function) {
      for (auto &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
        auto *callee = call ? call->getCalledFunction() : nullptr;
        if (!callee || !call->getType()->isIntegerTy(32))
          continue;
        if (callee->getName() == "__kmpc_global_thread_num" && call->arg_size() == 1)
          globalQueries.push_back(call);
        else if (forkCallback && callee->getName() == "omp_get_thread_num" &&
                 call->arg_empty())
          teamQueries.push_back(call);
      }
    }
    if (globalQueries.empty() && teamQueries.empty())
      return llvm::PreservedAnalyses::all();

    llvm::IRBuilder<> builder(&*function.getEntryBlock().getFirstInsertionPt());
    auto replaceQueries = [&](auto &queries, unsigned argument, const char *name) {
      if (queries.empty())
        return;
      llvm::Value *threadId = function.getArg(argument);
      if (forkCallback)
        threadId = builder.CreateLoad(builder.getInt32Ty(), threadId, name);
      for (auto *query : queries) {
        query->replaceAllUsesWith(threadId);
        query->eraseFromParent();
      }
    };
    replaceQueries(globalQueries, 0, "omp.gtid");
    replaceQueries(teamQueries, 1, "omp.btid");
    return llvm::PreservedAnalyses::none();
  }
};

void registerCodonLLVMOptimizationPasses(llvm::PassBuilder &pb, PluginManager *plugins,
                                         Options *options) {
  pb.registerPipelineEarlySimplificationEPCallback([](llvm::ModulePassManager &pm,
                                                      llvm::OptimizationLevel opt,
                                                      llvm::ThinOrFullLTOPhase) {
    if (opt.isOptimizingForSpeed())
      pm.addPass(CoroResumeInliner());
  });

  // This extension point runs before LLVM's full-unroll pass.
  pb.registerLateLoopOptimizationsEPCallback(
      [](llvm::LoopPassManager &pm, llvm::OptimizationLevel opt) {
        if (opt.isOptimizingForSpeed()) {
          pm.addPass(CoroUnrollControl());
          pm.addPass(CoroBranchSimplifier());
        }
      });

  pb.registerPeepholeEPCallback(
      [=](llvm::FunctionPassManager &pm, llvm::OptimizationLevel opt) {
        if (opt.isOptimizingForSpeed()) {
          pm.addPass(OpenMPThreadIdOptimizer());
          pm.addPass(AllocationRemover());
          pm.addPass(llvm::LoopSimplifyPass());
          pm.addPass(llvm::LCSSAPass());
          pm.addPass(AllocationHoister());
          if (options->autofree)
            pm.addPass(AllocationAutoFree());
        }
      });

  if (options->native)
    addNativeLLVMPasses(&pb);

  if (plugins) {
    for (auto *plugin : *plugins) {
      plugin->dsl->addLLVMPasses(&pb, options->debug);
    }
  }
}

void runLLVMOptimizationPasses(llvm::Module *module, PluginManager *plugins,
                               Options *options) {
  applyDebugTransformations(module, *options);
  if (options->fastmath)
    applyFastMathTransformations(module);

  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;
  auto machine = options->native
                     ? getTargetMachine(module, options, /*setFunctionAttributes=*/true)
                     : std::unique_ptr<llvm::TargetMachine>();
  llvm::PassInstrumentationCallbacks callbacks;
  llvm::TimeProfilingPassesHandler passTracing;
  bool tracing = llvm::timeTraceProfilerEnabled();
  bool profiling = CompileProfiler::get().enabled();
  if (tracing)
    passTracing.registerCallbacks(callbacks);

  struct OptPassFrame {
    std::string passName;
    std::string funcName;
    CompileProfiler::Clock::time_point start;
    CompileProfiler::Clock::duration children{};
  };
  std::vector<OptPassFrame> optPassStack;
  if (profiling) {
    callbacks.registerBeforeNonSkippedPassCallback(
        [&](llvm::StringRef passID, llvm::Any IR) {
          std::string fn;
          if (auto *fp = llvm::any_cast<const llvm::Function *>(&IR)) {
            if (*fp)
              fn = (*fp)->getName().str();
          } else if (auto *lp = llvm::any_cast<const llvm::Loop *>(&IR)) {
            if (*lp)
              if (auto *h = (*lp)->getHeader())
                if (auto *f = h->getParent())
                  fn = f->getName().str();
          }
          optPassStack.push_back(
              {passID.str(), std::move(fn), CompileProfiler::Clock::now()});
        });
    // An invalidated IR unit gets the invalidated callback instead of after-pass.
    auto finishPass = [&](llvm::StringRef passID) {
      seqassertn(!optPassStack.empty() && optPassStack.back().passName == passID,
                 "unbalanced LLVM pass profiling stack");
      auto frame = std::move(optPassStack.back());
      optPassStack.pop_back();
      auto elapsed = CompileProfiler::Clock::now() - frame.start;
      if (!optPassStack.empty())
        optPassStack.back().children += elapsed;
      using Milliseconds = std::chrono::duration<double, std::milli>;
      double ms = Milliseconds(elapsed).count();
      double selfMs = Milliseconds(elapsed - frame.children).count();
      CompileProfiler::get().recordLLVMOptPass(frame.passName, ms, selfMs);
      if (!frame.funcName.empty())
        CompileProfiler::get().recordLLVMOptFunc(frame.funcName, ms, selfMs);
    };
    callbacks.registerAfterPassCallback(
        [finishPass](llvm::StringRef id, llvm::Any, const llvm::PreservedAnalyses &) {
          finishPass(id);
        });
    callbacks.registerAfterPassInvalidatedCallback(
        [finishPass](llvm::StringRef id, const llvm::PreservedAnalyses &) {
          finishPass(id);
        });
  }
  llvm::PassBuilder pb(machine.get(), {}, std::nullopt,
                       (tracing || profiling) ? &callbacks : nullptr);

  llvm::Triple moduleTriple(module->getTargetTriple());
  llvm::TargetLibraryInfoImpl tlii(moduleTriple);
  fam.registerPass([&] { return llvm::TargetLibraryAnalysis(tlii); });

  registerCodonLLVMOptimizationPasses(pb, plugins, options);

  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);

  if (options->debug) {
    llvm::ModulePassManager mpm =
        pb.buildO0DefaultPipeline(llvm::OptimizationLevel::O0);
    mpm.run(*module, mam);
  } else {
    llvm::ModulePassManager mpm = pb.buildPerModuleDefaultPipeline(
        options->quick ? llvm::OptimizationLevel::O2 : llvm::OptimizationLevel::O3);
    mpm.run(*module, mam);
  }

  // Release owned guards between the existing O3 runs, allowing the next pipeline
  // to optimize ordinary loops exposed by coroutine lowering in this one.
  CoroUnrollControl::cleanup(*module);
  applyDebugTransformations(module, *options);
}

void verify(llvm::Module *module) {
  const bool broken = llvm::verifyModule(*module, &llvm::errs());
  if (broken) {
    auto fo = fopen("_dump.ll", "w");
    llvm::raw_fd_ostream fout(fileno(fo), true);
    fout << *module;
    fout.close();
  }
  seqassertn(!broken, "Generated LLVM IR is invalid and has been dumped to '_dump.ll'. "
                      "Please submit a bug report at https://github.com/exaloop/codon "
                      "including the code and generated LLVM IR.");
}

} // namespace

void optimize(llvm::Module *module, Options *options, PluginManager *plugins) {
  bool debug = options->debug;
  bool jit = options->jit;

  auto recordModuleStats = [&](const std::string &prefix) {
    if (!CompileProfiler::get().enabled())
      return;
    uint64_t funcs = 0, defs = 0, bbs = 0, insts = 0, globals = 0;
    for (const auto &g : module->globals()) {
      (void)g;
      globals++;
    }
    for (const auto &f : *module) {
      funcs++;
      if (!f.isDeclaration()) {
        defs++;
        for (const auto &bb : f) {
          bbs++;
          insts += bb.size();
        }
      }
    }
    CompileProfiler::get().setCounter(prefix + "_funcs", funcs);
    CompileProfiler::get().setCounter(prefix + "_defs", defs);
    CompileProfiler::get().setCounter(prefix + "_bbs", bbs);
    CompileProfiler::get().setCounter(prefix + "_insts", insts);
    CompileProfiler::get().setCounter(prefix + "_globals", globals);
  };

  recordModuleStats("llvm_pre_opt");
  {
    CompileProfiler::StageScope verifyPreScope("llvm_verify_pre");
    verify(module);
  }
  std::unique_ptr<llvm::Module> GPUmodule;
  {
    CompileProfiler::StageScope gpuPrepScope("llvm_prepare_gpu");
    TIME("preparing/gpu");
    GPUmodule = prepareGPUmodule(module, options);
  }
  {
    CompileProfiler::StageScope opt1Scope("llvm_opt1");
    TIME("llvm/opt1");
    llvm::TimeTraceScope trace("Codon LLVM", "host round 1");
    runLLVMOptimizationPasses(module, plugins, options);
  }
  if (!debug && !options->quick) {
    CompileProfiler::StageScope opt2Scope("llvm_opt2");
    TIME("llvm/opt2");
    llvm::TimeTraceScope trace("Codon LLVM", "host round 2");
    runLLVMOptimizationPasses(module, plugins, options);
  }
  if (GPUmodule) {
    auto gpuOptions = *options;
    gpuOptions.native = false;
    gpuOptions.quick = false;
    {
      TIME("llvm/gpuopt1");
      llvm::TimeTraceScope trace("Codon LLVM", "GPU round 1");
      runLLVMOptimizationPasses(GPUmodule.get(), /*plugins=*/nullptr, &gpuOptions);
    }
    {
      TIME("llvm/gpuopt2");
      llvm::TimeTraceScope trace("Codon LLVM", "GPU round 2");
      runLLVMOptimizationPasses(GPUmodule.get(), /*plugins=*/nullptr, &gpuOptions);
    }
    {
      TIME("llvm/gpu");
      applyGPUTransformations(module, std::move(GPUmodule), options);
    }
  }
  {
    CompileProfiler::StageScope verifyPostScope("llvm_verify_post");
    verify(module);
  }
  recordModuleStats("llvm_post_opt");
}

} // namespace ir
} // namespace codon

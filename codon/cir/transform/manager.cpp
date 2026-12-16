// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "manager.h"

#include <unordered_set>

#include "codon/cir/analyze/analysis.h"
#include "codon/cir/analyze/dataflow/capture.h"
#include "codon/cir/analyze/dataflow/cfg.h"
#include "codon/cir/analyze/dataflow/dominator.h"
#include "codon/cir/analyze/dataflow/reaching.h"
#include "codon/cir/analyze/module/global_vars.h"
#include "codon/cir/analyze/module/side_effect.h"
#include "codon/cir/transform/cleanup/devirtualize.h"
#include "codon/cir/transform/folding/folding.h"
#include "codon/cir/transform/lowering/async_for.h"
#include "codon/cir/transform/lowering/await.h"
#include "codon/cir/transform/lowering/imperative.h"
#include "codon/cir/transform/lowering/pipeline.h"
#include "codon/cir/transform/lowering/return.h"
#include "codon/cir/transform/lowering/throw.h"
#include "codon/cir/transform/manager.h"
#include "codon/cir/transform/numpy/indexing.h"
#include "codon/cir/transform/numpy/numpy.h"
#include "codon/cir/transform/parallel/openmp.h"
#include "codon/cir/transform/pass.h"
#include "codon/cir/transform/pythonic/dict.h"
#include "codon/cir/transform/pythonic/enumerate.h"
#include "codon/cir/transform/pythonic/format.h"
#include "codon/cir/transform/pythonic/generator.h"
#include "codon/cir/transform/pythonic/io.h"
#include "codon/cir/transform/pythonic/list.h"
#include "codon/cir/transform/pythonic/str.h"
#include "codon/util/common.h"
#include "codon/util/compile_profile.h"

namespace codon {
namespace ir {
namespace transform {

std::string PassManager::KeyManager::getUniqueKey(const std::string &key) {
  // make sure we can't ever produce duplicate "unique'd" keys
  seqassertn(key.find(':') == std::string::npos,
             "pass key '{}' contains invalid character ':'", key);
  auto it = keys.find(key);
  if (it == keys.end()) {
    keys.emplace(key, 1);
    return key;
  } else {
    auto id = ++(it->second);
    return key + ":" + std::to_string(id);
  }
}

std::string PassManager::registerPass(std::unique_ptr<Pass> pass,
                                      const std::string &insertBefore,
                                      std::vector<std::string> reqs,
                                      std::vector<std::string> invalidates) {
  std::string key = pass->getKey();
  if (isDisabled(key))
    return "";
  key = km.getUniqueKey(key);

  for (const auto &req : reqs) {
    seqassertn(deps.find(req) != deps.end(), "required key '{}' not found", req);
    deps[req].push_back(key);
  }

  passes.insert(std::make_pair(
      key, PassMetadata(std::move(pass), std::move(reqs), std::move(invalidates))));
  passes[key].pass->setManager(this);
  if (insertBefore.empty()) {
    executionOrder.push_back(key);
  } else {
    auto it = std::find(executionOrder.begin(), executionOrder.end(), insertBefore);
    seqassertn(it != executionOrder.end(), "pass with key '{}' not found in manager",
               insertBefore);
    executionOrder.insert(it, key);
  }
  return key;
}

std::string PassManager::registerAnalysis(std::unique_ptr<analyze::Analysis> analysis,
                                          std::vector<std::string> reqs) {

  std::string key = analysis->getKey();
  if (isDisabled(key))
    return "";
  key = km.getUniqueKey(key);

  for (const auto &req : reqs) {
    seqassertn(deps.find(req) != deps.end(), "required key '{}' not found", req);
    deps[req].push_back(key);
  }

  analyses.insert(
      std::make_pair(key, AnalysisMetadata(std::move(analysis), std::move(reqs))));
  analyses[key].analysis->setManager(this);
  deps[key] = {};
  return key;
}

void PassManager::run(Module *module) {
  for (auto &p : executionOrder) {
    runPass(module, p);
  }
}

void PassManager::runPass(Module *module, const std::string &name) {
  auto &meta = passes[name];

  auto run = true;
  auto it = 0;

  while (run) {
    if (!meta.pass->shouldRun(module))
      break;
    for (auto &dep : meta.reqs) {
      runAnalysis(module, dep);
    }

    Timer timer("  ir pass    : " + meta.pass->getKey());
    auto pStart = CompileProfiler::Clock::now();
    meta.pass->run(module);
    if (CompileProfiler::get().enabled()) {
      double ms = std::chrono::duration<double, std::milli>(
                      CompileProfiler::Clock::now() - pStart)
                      .count();
      CompileProfiler::get().recordCIRPass(meta.pass->getKey(), "pass", ms);
    }
    timer.log();

    if (!meta.changed || meta.changed())
      for (auto &inv : meta.invalidates)
        invalidate(inv);

    run = meta.pass->shouldRepeat(++it);
  }
}

void PassManager::runAnalysis(Module *module, const std::string &name) {
  if (results.find(name) != results.end())
    return;

  auto &meta = analyses[name];
  for (auto &dep : meta.reqs) {
    runAnalysis(module, dep);
  }

  Timer timer("  ir analysis: " + meta.analysis->getKey());
  auto aStart = CompileProfiler::Clock::now();
  results[name] = meta.analysis->run(module);
  if (CompileProfiler::get().enabled()) {
    double ms = std::chrono::duration<double, std::milli>(
                    CompileProfiler::Clock::now() - aStart)
                    .count();
    CompileProfiler::get().recordCIRPass(meta.analysis->getKey(), "analysis", ms);
  }
  timer.log();
}

void PassManager::invalidate(const std::string &key) {
  std::unordered_set<std::string> open = {key};

  while (!open.empty()) {
    std::unordered_set<std::string> newOpen;
    for (const auto &k : open) {
      if (results.find(k) != results.end()) {
        results.erase(k);
        newOpen.insert(deps[k].begin(), deps[k].end());
      }
    }
    open = std::move(newOpen);
  }
}

void PassManager::registerStandardPasses() {
  if (options->pmempty) {
    /* do nothing */
  } else if (options->debug && !options->test) {
    registerPass(std::make_unique<lowering::PipelineLowering>());
    registerPass(std::make_unique<lowering::ImperativeForFlowLowering>());
    registerPass(std::make_unique<lowering::MissingReturnLowering>());
    registerPass(std::make_unique<lowering::ThrowLowering>());
    registerPass(std::make_unique<lowering::AsyncForLowering>());
    registerPass(std::make_unique<lowering::AwaitLowering>());
    registerPass(std::make_unique<parallel::OpenMPPass>());
    registerPass(std::make_unique<pythonic::FormattingOptimization>());
  } else {
    // Pythonic
    registerPass(std::make_unique<pythonic::DictArithmeticOptimization>());
    registerPass(std::make_unique<pythonic::ListAdditionOptimization>());
    registerPass(std::make_unique<pythonic::GeneratorArgumentOptimization>());
    registerPass(std::make_unique<pythonic::EnumerateOptimization>());
    registerPass(std::make_unique<pythonic::FormattingOptimization>());
    registerPass(std::make_unique<numpy::NumPyArrayLiteralPass>());

    // lowering
    registerPass(std::make_unique<lowering::PipelineLowering>());
    registerPass(std::make_unique<lowering::ImperativeForFlowLowering>());
    registerPass(std::make_unique<lowering::MissingReturnLowering>());
    registerPass(std::make_unique<lowering::ThrowLowering>());

    // folding
    auto cfgKey = registerAnalysis(std::make_unique<analyze::dataflow::CFAnalysis>());
    auto rdKey = registerAnalysis(
        std::make_unique<analyze::dataflow::RDAnalysis>(cfgKey), {cfgKey});
    auto domKey = registerAnalysis(
        std::make_unique<analyze::dataflow::DominatorAnalysis>(cfgKey), {cfgKey});
    auto capKey = registerAnalysis(
        std::make_unique<analyze::dataflow::CaptureAnalysis>(rdKey, domKey),
        {rdKey, domKey});
    auto globalKey =
        registerAnalysis(std::make_unique<analyze::module::GlobalVarsAnalyses>());
    auto seKey1 =
        registerAnalysis(std::make_unique<analyze::module::SideEffectAnalysis>(
                             capKey,
                             /*globalAssignmentHasSideEffects=*/true),
                         {capKey});
    auto seKey2 =
        registerAnalysis(std::make_unique<analyze::module::SideEffectAnalysis>(
                             capKey,
                             /*globalAssignmentHasSideEffects=*/false),
                         {capKey});
    auto numpyKey = registerAnalysis(
        std::make_unique<numpy::NumPyExpressionAnalysis>(rdKey, seKey2),
        {rdKey, seKey2});
    registerPass(std::make_unique<numpy::NumPyInlinePass>(numpyKey),
                 /*insertBefore=*/"", {numpyKey},
                 {seKey1, seKey2, rdKey, cfgKey, globalKey, capKey});
    auto addFolding = [&](const std::string &sideEffects, bool demote) {
      auto group = std::make_unique<folding::FoldingPassGroup>(
          sideEffects, rdKey, globalKey, options->quick ? 1 : 5, demote);
      auto *fold = group.get();
      auto key = registerPass(std::move(group), "", {sideEffects, rdKey, globalKey},
                              {sideEffects, rdKey, cfgKey, globalKey});
      if (!key.empty())
        passes.at(key).changed = [fold] { return fold->changed(); };
    };
    addFolding(seKey1, false);
    registerPass(std::make_unique<pythonic::StrAppendOptimization>(rdKey, domKey), "",
                 {rdKey, domKey}, {seKey1, seKey2, rdKey, cfgKey, globalKey, capKey});
    registerPass(std::make_unique<pythonic::StrAdditionOptimization>(), "", {},
                 {cfgKey, globalKey});
    registerPass(std::make_unique<pythonic::IOCatOptimization>(), "", {},
                 {cfgKey, globalKey});
    registerPass(std::make_unique<numpy::NumPyFusionPass>(numpyKey, seKey2),
                 /*insertBefore=*/"", {numpyKey, seKey2},
                 {seKey1, rdKey, cfgKey, globalKey, capKey});
    registerPass(std::make_unique<pythonic::GeneratorLoopFusion>(),
                 /*insertBefore=*/"", {},
                 {seKey1, seKey2, rdKey, cfgKey, globalKey, capKey});
    registerPass(std::make_unique<numpy::NumPyLifetimePass>(rdKey),
                 /*insertBefore=*/"", {rdKey},
                 {seKey1, seKey2, rdKey, cfgKey, globalKey, capKey});
    registerPass(std::make_unique<lowering::ImperativeForFlowLowering>());
    registerPass(std::make_unique<numpy::NumPyBoundsCheckElisionPass>(rdKey),
                 /*insertBefore=*/"", {rdKey},
                 {seKey1, rdKey, cfgKey, globalKey, capKey});

    // async & parallel
    registerPass(std::make_unique<lowering::AsyncForLowering>());
    registerPass(std::make_unique<lowering::AwaitLowering>());
    registerPass(std::make_unique<parallel::OpenMPPass>(), /*insertBefore=*/"", {},
                 {cfgKey, globalKey});

    if (!options->jit) {
      // Don't demote globals in JIT mode, since they might be used later
      // by another user input.
      addFolding(seKey2, true);
    }
    registerPass(std::make_unique<cleanup::DevirtualizationPass>(rdKey),
                 /*insertBefore=*/"", {rdKey}, {cfgKey, rdKey, globalKey});
  }
}

} // namespace transform
} // namespace ir
} // namespace codon

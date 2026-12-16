// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#pragma once

#include <memory>

#include "codon/cir/llvm/llvm.h"
#include "codon/compiler/options.h"
#include "codon/dsl/plugins.h"

namespace codon {
namespace ir {

// BDWGC allocates in granules of two pointer-sized words. Do not promise
// the (potentially much stronger) natural alignment of an LLVM vector.
inline llvm::Align getHeapAlignment(const llvm::DataLayout &layout) {
  return llvm::Align(2 * layout.getPointerSize(0));
}

std::unique_ptr<llvm::TargetMachine>
getTargetMachine(llvm::Triple triple, llvm::StringRef cpuStr,
                 llvm::StringRef featuresStr, const llvm::TargetOptions &targetOptions,
                 llvm::StringRef march, bool pic = false,
                 llvm::CodeGenOptLevel optLevel = llvm::CodeGenOptLevel::Aggressive);

std::unique_ptr<llvm::TargetMachine>
getTargetMachine(llvm::Module *module, Options *options,
                 bool setFunctionAttributes = false, bool pic = false);

void optimize(llvm::Module *module, Options *options, PluginManager *plugins = nullptr);

} // namespace ir
} // namespace codon

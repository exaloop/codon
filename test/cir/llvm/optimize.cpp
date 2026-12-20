#include "test.h"

#include "codon/cir/analyze/dataflow/cfg.h"
#include "codon/cir/analyze/dataflow/reaching.h"
#include "codon/cir/llvm/llvisitor.h"
#include "codon/cir/llvm/llvm.h"
#include "codon/cir/llvm/native/native.h"
#include "codon/cir/llvm/optimize.h"
#include "codon/cir/transform/cleanup/devirtualize.h"
#include "codon/cir/transform/manager.h"
#include "codon/cir/transform/numpy/numpy.h"
#include "codon/cir/util/cloning.h"
#include "codon/cir/util/irtools.h"
#include "codon/compiler/compiler.h"
#include "codon/compiler/jit.h"
#include "codon/compiler/options.h"
#include "codon/runtime/rtti.h"

#include <cstdlib>

#include <llvm/AsmParser/Parser.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/CommandLine.h>
#include <llvm/Support/FileUtilities.h>
#include <llvm/Support/SourceMgr.h>

using namespace codon;

namespace {
int countFixedAllocations(llvm::Module *module, uint64_t size,
                          bool inLoopOnly = false) {
  int count = 0;
  for (auto &function : *module) {
    if (function.isDeclaration())
      continue;
    llvm::DominatorTree dominators(function);
    llvm::LoopInfo loops(dominators);
    for (auto &block : function) {
      if (inLoopOnly && !loops.getLoopFor(&block))
        continue;
      for (auto &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (!call || call->arg_empty())
          continue;
        auto *callee = call->getCalledFunction();
        if (!callee || callee->getName() != "seq_alloc_atomic")
          continue;
        auto *allocationSize =
            llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
        if (allocationSize && allocationSize->getZExtValue() == size)
          ++count;
      }
    }
  }
  return count;
}

int countLazyFixedAllocationCaches(llvm::Module *module, uint64_t size) {
  int count = 0;
  for (auto &function : *module) {
    if (function.isDeclaration())
      continue;
    llvm::DominatorTree dominators(function);
    llvm::LoopInfo loops(dominators);
    for (auto &block : function) {
      auto *allocationLoop = loops.getLoopFor(&block);
      if (!allocationLoop)
        continue;
      for (auto &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (!call || call->arg_empty())
          continue;
        auto *callee = call->getCalledFunction();
        auto *allocationSize =
            llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
        if (!callee || callee->getName() != "seq_alloc_atomic" || !allocationSize ||
            allocationSize->getZExtValue() != size)
          continue;

        for (auto *user : call->users()) {
          auto *merge = llvm::dyn_cast<llvm::PHINode>(user);
          if (!merge)
            continue;
          for (auto &incoming : merge->incoming_values()) {
            auto *cache = llvm::dyn_cast<llvm::PHINode>(incoming.get());
            if (!cache || loops.getLoopFor(cache->getParent()) != allocationLoop)
              continue;
            bool startsNull = false;
            for (auto &cachedIncoming : cache->incoming_values())
              startsNull |= llvm::isa<llvm::ConstantPointerNull>(cachedIncoming.get());
            if (startsNull) {
              ++count;
              break;
            }
          }
        }
      }
    }
  }
  return count;
}

std::unique_ptr<Compiler>
compileAndOptimize(const std::string &code,
                   const std::vector<std::string> &disabled = {}) {
  auto options = Options::getDefault("build/codon_test");
  options->debug = false;
  options->standalone = true;
  options->disabled.insert(options->disabled.end(), disabled.begin(), disabled.end());
  auto compiler = std::make_unique<Compiler>(*options);
  llvm::cantFail(compiler->parseCode("allocation_phi_test.codon", code));
  llvm::cantFail(compiler->compile());
  ir::optimize(compiler->getLLVMVisitor()->getModule(), options.get());
  return compiler;
}

struct OptimizedModule {
  std::unique_ptr<llvm::LLVMContext> context;
  std::unique_ptr<llvm::Module> module;
};

std::string makeAllocationLoopIR(llvm::StringRef declaration,
                                 llvm::StringRef allocationUse) {
  std::string code = "declare noalias ptr @seq_alloc_atomic(i64)\n";
  code += declaration;
  code += R"(
define i64 @test(i64 %count) {
entry:
  br label %header

header:
  %index = phi i64 [ 0, %entry ], [ %next, %body ]
  %total = phi i64 [ 0, %entry ], [ %updated, %body ]
  %done = icmp eq i64 %index, %count
  br i1 %done, label %exit, label %body

body:
  %allocation = call ptr @seq_alloc_atomic(i64 65536)
)";
  code += allocationUse;
  code += R"(
  %extended = zext i8 %value to i64
  %updated = add i64 %total, %extended
  %next = add i64 %index, 1
  br label %header

exit:
  ret i64 %total
}
)";
  return code;
}

OptimizedModule compileAndOptimizeIR(const std::string &code) {
  OptimizedModule result{std::make_unique<llvm::LLVMContext>(), nullptr};
  llvm::SMDiagnostic diagnostic;
  result.module = llvm::parseAssemblyString(code, diagnostic, *result.context);
  if (!result.module) {
    std::string message;
    llvm::raw_string_ostream output(message);
    diagnostic.print("allocation_hoister_test", output);
    ADD_FAILURE() << output.str();
    return result;
  }

  auto options = Options::getDefault("build/codon_test");
  options->debug = false;
  options->native = false;
  options->standalone = true;
  ir::optimize(result.module.get(), options.get());
  EXPECT_FALSE(llvm::verifyModule(*result.module, &llvm::errs()));
  return result;
}

class GPUCodegenTest : public testing::Test {
  llvm::SmallString<128> libdevicePath;
  llvm::FileRemover libdeviceRemover;

protected:
  void SetUp() override {
    {
      auto probeOptions = Options::getDefault("build/codon_test");
      ir::LLVMVisitor probe(probeOptions.get());
    }
    std::string lookupError;
    llvm::Triple nvptxTriple(llvm::Triple::normalize("nvptx64-nvidia-cuda"));
    if (!llvm::TargetRegistry::lookupTarget("nvptx64", nvptxTriple, lookupError))
      GTEST_SKIP() << "LLVM was built without the NVPTX target";
    // These tests only emit PTX and need neither CUDA nor a GPU. Supply an empty
    // libdevice module rather than depending on a system CUDA installation.
    int fd;
    auto error =
        llvm::sys::fs::createTemporaryFile("codon-gpu-test", "ll", fd, libdevicePath);
    ASSERT_FALSE(error) << error.message();
    libdeviceRemover.setFile(libdevicePath);
    llvm::raw_fd_ostream output(fd, /*shouldClose=*/true);
    output << "; Empty libdevice for compile-only GPU tests.\n";
  }

  std::string compileToPTX(const std::string &code) {
    auto options = Options::getDefault("build/codon_test");
    options->debug = false;
    options->standalone = true;
    options->libdevice = libdevicePath.str().str();
    Compiler compiler(*options);
    llvm::cantFail(compiler.parseCode("gpu_codegen_test.codon", code));
    llvm::cantFail(compiler.compile());
    auto *module = compiler.getLLVMVisitor()->getModule();
    ir::optimize(module, options.get());
    auto *ptx = module->getNamedGlobal(".ptx");
    if (!ptx || !ptx->hasInitializer()) {
      ADD_FAILURE() << "No embedded PTX generated";
      return {};
    }
    return llvm::cast<llvm::ConstantDataArray>(ptx->getInitializer())
        ->getAsCString()
        .str();
  }
};
} // namespace

TEST(LLVMOptimizationTest, InlineAttributes) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          auto options = Options::getDefault("build/codon_test");
          options->debug = debug;
          options->standalone = true;
          Compiler compiler(*options);
          llvm::cantFail(
              compiler.parseCode("inline_attributes.codon",
                                 "@export\n"
                                 "def inline_plain(value: int): return value\n"
                                 "@export\n@inline\n"
                                 "def inline_enabled(value: int): return value\n"
                                 "@export\n@noinline\n"
                                 "def inline_disabled(value: int): return value\n"));
          llvm::cantFail(compiler.compile());
          size_t checked = 0;
          for (auto *variable : *compiler.getModule()) {
            auto *function = ir::cast<ir::Func>(variable);
            if (!function)
              continue;
            const auto &name = function->getUnmangledName();
            if (name != "inline_plain" && name != "inline_enabled" &&
                name != "inline_disabled")
              continue;
            EXPECT_EQ(ir::util::isInline(function), name == "inline_enabled");
            EXPECT_EQ(ir::util::isNoInline(function), name == "inline_disabled");
            ++checked;
          }
          EXPECT_EQ(checked, 3u);
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          for (const auto *name :
               {"inline_plain", "inline_enabled", "inline_disabled"}) {
            auto *function = module->getFunction(name);
            ASSERT_NE(function, nullptr);
            EXPECT_EQ(function->hasFnAttribute(llvm::Attribute::AlwaysInline),
                      std::string(name) == "inline_enabled");
            EXPECT_EQ(function->hasFnAttribute(llvm::Attribute::NoInline),
                      std::string(name) == "inline_disabled");
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

#ifdef _WIN32
TEST(LLVMOptimizationTest, StabilizesNativeCCallAdapters) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          auto options = Options::getDefault("build/codon_test");
          options->debug = debug;
          options->standalone = true;
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("native_callback.codon", R"(
from internal.dlopen import _call_c

@export
def invoke_native(callback: Function[[int], int], value: int):
    return _call_c(callback, (value,))
)"));
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          const auto &functions = compiler.getLLVMVisitor()->getFuncs();
          size_t adapters = 0;
          for (auto *variable : *compiler.getModule()) {
            auto *function = ir::cast<ir::LLVMFunc>(variable);
            if (!function ||
                !ir::util::hasAttribute(
                    function,
                    ast::getMangledFunc("std.internal.attributes", "llvm_c_call")))
              continue;
            auto *adapter = functions.at(function->getId());
            ASSERT_NE(adapter, nullptr);
            EXPECT_EQ(adapter->getName(), function->getName() + ".0");
            size_t definitions = 0;
            for (auto &candidate : *module)
              if (candidate.getName().starts_with(function->getName() + "."))
                ++definitions;
            EXPECT_EQ(definitions, 1u);
            ++adapters;
          }
          EXPECT_GT(adapters, 0u);
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}
#endif

TEST(IntrinsicCodegenTest, TypeQueriesAreConstantsBeforeOptimization) {
  ASSERT_EXIT(
      {
        for (auto architecture : {"", "x86"}) {
          for (bool debug : {false, true}) {
            auto options = Options::getDefault("build/codon_test");
            options->debug = debug;
            options->standalone = true;
            options->march = architecture;
            options->mcpu = "generic";
            Compiler compiler(*options);
            llvm::cantFail(compiler.parseCode(
                "intrinsic_queries.codon",
                "class Payload:\n    left: int\n    right: int\n"
                "@export\ndef query_size(): return Payload.__elemsize__\n"
                "@export\ndef query_atomic(): return int.__atomic__\n"
                "@export\ndef query_contents(): return Payload.__contents_atomic__\n"));
            llvm::cantFail(compiler.compile());
            auto *module = compiler.getLLVMVisitor()->getModule();
            EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
            if (std::string(architecture) == "x86")
              EXPECT_EQ(module->getDataLayout().getPointerSize(), 4u);
            for (auto &function : *module) {
              EXPECT_FALSE(function.getName().contains("intrinsic.sizeof"));
              EXPECT_FALSE(function.getName().contains("intrinsic.is_atomic"));
              EXPECT_FALSE(function.getName().contains("intrinsic.is_content_atomic"));
            }
            for (auto name : {"query_size", "query_atomic", "query_contents"}) {
              auto *function = module->getFunction(name);
              EXPECT_NE(function, nullptr);
              if (!function)
                continue;
              bool found = false;
              uint64_t expected = std::string(name) == "query_size"
                                      ? module->getDataLayout().getPointerSize()
                                      : 1;
              for (auto &block : *function) {
                for (auto &instruction : block) {
                  EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
                  if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction)) {
                    auto *constant =
                        llvm::dyn_cast<llvm::ConstantInt>(ret->getReturnValue());
                    found |= constant && constant->getZExtValue() == expected;
                  }
                }
              }
              EXPECT_TRUE(found) << name;
            }
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, FoldsSpecialFloatStringLiterals) {
  auto compiler = compileAndOptimize(R"(
@export
def literal_inf() -> float:
    return float("+Infinity")
@export
def literal_nan() -> float:
    return float("-NaN")
@export
def dynamic_float(s: str) -> float:
    return float(s)
)");
  auto *module = compiler->getLLVMVisitor()->getModule();
  for (auto name : {"literal_inf", "literal_nan"}) {
    auto *function = module->getFunction(name);
    ASSERT_NE(function, nullptr);
    auto *ret =
        llvm::dyn_cast<llvm::ReturnInst>(function->getEntryBlock().getTerminator());
    ASSERT_NE(ret, nullptr);
    auto *constant = llvm::dyn_cast<llvm::ConstantFP>(ret->getReturnValue());
    ASSERT_NE(constant, nullptr) << name;
    if (llvm::StringRef(name) == "literal_inf")
      EXPECT_TRUE(constant->isInfinity() && !constant->isNegative());
    else
      EXPECT_TRUE(constant->isNaN() && constant->isNegative());
    EXPECT_EQ(function->getEntryBlock().size(), 1u) << name;
  }

  auto *dynamic = module->getFunction("dynamic_float");
  auto *parser = module->getFunction("seq_float_from_str");
  ASSERT_NE(dynamic, nullptr);
  ASSERT_NE(parser, nullptr);
  EXPECT_TRUE(llvm::any_of(llvm::instructions(dynamic), [&](llvm::Instruction &inst) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    return call && call->getCalledFunction() == parser;
  }));
}

TEST(SIMDCodegenTest, PreservesUnalignedVectorMemoryAccess) {
  ASSERT_EXIT(
      {
        for (auto architecture : {"", "x86"}) {
          auto options = Options::getDefault("build/codon_test");
          options->debug = false;
          options->standalone = true;
          options->march = architecture;
          options->mcpu = "generic";
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("simd_alignment.codon", R"(
from simd import Vec

@export
def simd_load(data: Ptr[u8]) -> Vec[u8, 16]:
    return Vec[u8, 16](data + 1)

@export
def simd_pointer_load(data: Ptr[u8]) -> Vec[u8, 16]:
    return Ptr[Vec[u8, 16]](data + 1)[0]

@export
def simd_store(data: Ptr[u8], value: Vec[u8, 16]):
    Ptr[Vec[u8, 16]](data + 1)[0] = value

@export
def simd_list_load(data: List[int], offset: int) -> Vec[int, 4]:
    return Vec[int, 4](data, offset)

@export
def scalar_pointer_load(data: Ptr[int]) -> int:
    return data[0]

@export
def scalar_pointer_store(data: Ptr[int], value: int):
    data[0] = value

@llvm
def scalar_load_control(data: Ptr[int]) -> int:
  %result = load i64, ptr %data
  ret i64 %result

@export
def scalar_alignment_control(data: Ptr[int]) -> int:
  return scalar_load_control(data)
)"));
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          ir::optimize(module, options.get());
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          llvm::Align scalarAlignment(1);
          auto *control = module->getFunction("scalar_alignment_control");
          EXPECT_NE(control, nullptr);
          if (control)
            for (auto &block : *control)
              for (auto &instruction : block)
                if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
                  scalarAlignment = load->getAlign();
          EXPECT_GT(scalarAlignment.value(), 1u);
          for (auto name :
               {"simd_load", "simd_pointer_load", "simd_list_load", "simd_store",
                "scalar_pointer_load", "scalar_pointer_store"}) {
            auto *function = module->getFunction(name);
            EXPECT_NE(function, nullptr);
            if (!function)
              continue;
            const bool vectorAccess = llvm::StringRef(name).starts_with("simd_");
            unsigned accesses = 0;
            for (auto &block : *function) {
              for (auto &instruction : block) {
                if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
                  if (load->getType()->isVectorTy() != vectorAccess)
                    continue;
                  auto expected = vectorAccess ? llvm::Align(1) : scalarAlignment;
                  EXPECT_EQ(load->getAlign(), expected) << name;
                  if (load->getAlign() != expected)
                    llvm::errs()
                        << name << " load alignment " << load->getAlign().value()
                        << ", expected " << expected.value() << '\n';
                  ++accesses;
                } else if (auto *store =
                               llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
                  auto *type = store->getValueOperand()->getType();
                  if (type->isVectorTy() != vectorAccess)
                    continue;
                  auto expected = vectorAccess ? llvm::Align(1) : scalarAlignment;
                  EXPECT_EQ(store->getAlign(), expected) << name;
                  if (store->getAlign() != expected)
                    llvm::errs()
                        << name << " store alignment " << store->getAlign().value()
                        << ", expected " << expected.value() << '\n';
                  ++accesses;
                }
              }
            }
            EXPECT_EQ(accesses, 1u) << name;
            if (accesses != 1)
              llvm::errs() << name << " memory access count " << accesses << '\n';
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(SIMDCodegenTest, AlignsHeapVectorStorage) {
  auto options = Options::getDefault("build/codon_test");
  options->debug = false;
  options->native = false;
  options->standalone = true;
  options->march = "x86-64";
  options->mcpu = "skylake-avx512";
  options->mattrs.clear();
  Compiler compiler(*options);
  llvm::cantFail(compiler.parseCode("heap_vectors.codon", R"(
from simd import Vec
V = Vec[u64, 8]

class Box:
    value: V

@export
def field_read(box: Box) -> V:
    return box.value

@export
def field_write(box: Box, value: V):
    box.value = value

@export
def pair_read(p: Ptr[Tuple[V, V]], i: int) -> V:
    return p[i][1]

@export
def pair_write(p: Ptr[Tuple[V, V]], i: int, value: V):
    p[i] = value, value

@export
def heap_frames(value: V):
    yield value
    yield value + 1u64
)"));
  llvm::cantFail(compiler.compile());
  auto *module = compiler.getLLVMVisitor()->getModule();
  ir::optimize(module, options.get());
  ASSERT_FALSE(llvm::verifyModule(*module, &llvm::errs()));

  for (auto name : {"field_read", "field_write", "pair_read", "pair_write"}) {
    SCOPED_TRACE(name);
    auto *function = module->getFunction(name);
    ASSERT_NE(function, nullptr);
    unsigned accesses = 0;
    for (auto &instruction : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
          load && load->getType()->isVectorTy()) {
        EXPECT_LE(load->getAlign().value(), 16u);
        ++accesses;
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
                 store && store->getValueOperand()->getType()->isVectorTy()) {
        EXPECT_LE(store->getAlign().value(), 16u);
        ++accesses;
      }
    }
    EXPECT_GT(accesses, 0u);
  }

  // The promise (unlike a class field) must meet LLVM's frame ABI: the
  // escaping handle is actually aligned, not merely annotated as aligned.
  auto *frames = module->getFunction("heap_frames");
  ASSERT_NE(frames, nullptr);
  unsigned returns = 0;
  for (auto &block : *frames) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())) {
      auto bits =
          llvm::computeKnownBits(ret->getReturnValue(), module->getDataLayout());
      EXPECT_GE(bits.countMinTrailingZeros(), 6u);
      ++returns;
    }
  }
  EXPECT_GT(returns, 0u);
}

TEST(SIMDCodegenTest, LowersExtendedAPIsToVectorInstructions) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
from simd import Vec

@export
def api_fma(left: Vec[float32, 4], right: Vec[float32, 4], addend: Vec[float32, 4]):
    return left.fma(right, addend)
@export
def api_product(value: Vec[int, 4]):
    return value.prod()
@export
def api_shuffle(value: Vec[int, 4]):
    return value.shuffle((3, 0, 2, 1))
@export
def api_load(data: Ptr[int], mask: Vec[u1, 4]):
    return Vec[int, 4].load(data, mask=mask)
@export
def api_store(data: Ptr[int], value: Vec[int, 4], mask: Vec[u1, 4]):
    value.store(data, mask=mask)
@export
def api_gather(data: Ptr[int], indices: Vec[int, 4], mask: Vec[u1, 4]):
    return Vec[int, 4].gather(data, indices, mask=mask)
@export
def api_scatter(data: Ptr[int], indices: Vec[int, 4], value: Vec[int, 4], mask: Vec[u1, 4]):
    value.scatter(data, indices, mask=mask)
@export
def api_aligned_load(data: Ptr[int]):
    return Vec[int, 4].load(data, alignment=16)
@export
def api_aligned_store(data: Ptr[int], value: Vec[int, 4]):
    value.store(data, alignment=16)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto checkIntrinsic = [&](llvm::StringRef name, llvm::StringRef prefix) {
          auto *function = module->getFunction(name);
          EXPECT_NE(function, nullptr);
          bool found = false;
          if (function)
            for (auto &block : *function)
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  if (auto *callee = call->getCalledFunction())
                    found |= callee->getName().starts_with(prefix);
          EXPECT_TRUE(found) << name.str();
          if (!found)
            llvm::errs() << name << " missing intrinsic " << prefix << '\n';
        };
        checkIntrinsic("api_fma", "llvm.fma.");
        checkIntrinsic("api_product", "llvm.vector.reduce.mul.");
        checkIntrinsic("api_load", "llvm.masked.load.");
        checkIntrinsic("api_store", "llvm.masked.store.");
        checkIntrinsic("api_gather", "llvm.masked.gather.");
        checkIntrinsic("api_scatter", "llvm.masked.scatter.");
        for (auto name : {"api_shuffle", "api_aligned_load", "api_aligned_store"}) {
          auto *function = module->getFunction(name);
          EXPECT_NE(function, nullptr);
          bool found = false;
          if (function)
            for (auto &block : *function)
              for (auto &instruction : block) {
                EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction));
                if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
                  EXPECT_EQ(load->getAlign().value(), 16u);
                  found = load->getType()->isVectorTy();
                } else if (auto *store =
                               llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
                  EXPECT_EQ(store->getAlign().value(), 16u);
                  found = store->getValueOperand()->getType()->isVectorTy();
                } else if (llvm::isa<llvm::ShuffleVectorInst>(&instruction)) {
                  found = true;
                }
              }
          EXPECT_TRUE(found) << name;
          if (!found)
            llvm::errs() << name << " missing vector instruction\n";
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(SIMDCodegenTest, EmitsSingleLaneShufflesWithAVX512) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          for (auto cpu : {"skylake-avx512", "znver4"}) {
            auto options = Options::getDefault("build/codon_test");
            options->debug = debug;
            options->native = false;
            options->standalone = true;
            options->march = "x86-64";
            options->mcpu = cpu;
            options->mattrs.clear();
            Compiler compiler(*options);
            llvm::cantFail(compiler.parseCode("simd_avx512_shuffle.codon", R"(
from simd import Vec

@export
def shuffle_single(value: Vec[int, 4], indices: Vec[int, 1]):
    return value.shuffle(indices)

@export
def shuffle_pair(left: Vec[int, 4], right: Vec[int, 4], indices: Vec[int, 1]):
    return left.shuffle(indices, right)

@export
def shuffle_tuple(value: Vec[int, 4]):
    return value.shuffle((2,))

@export
def shuffle_pair_tuple(left: Vec[int, 4], right: Vec[int, 4]):
    return left.shuffle((7,), right)
)"));
            llvm::cantFail(compiler.compile());
            llvm::SmallString<128> objectPath;
            auto error = llvm::sys::fs::createTemporaryFile("codon-simd-avx512", "o",
                                                            objectPath);
            if (error) {
              llvm::errs() << error.message() << '\n';
              std::_Exit(EXIT_FAILURE);
            }
            llvm::FileRemover objectRemover(objectPath);
            compiler.getLLVMVisitor()->writeToObjectFile(objectPath.str().str());
            uint64_t size = 0;
            error = llvm::sys::fs::file_size(objectPath, size);
            if (error || size == 0) {
              llvm::errs() << cpu << " debug=" << debug
                           << " did not produce an object file: " << error.message()
                           << '\n';
              std::_Exit(EXIT_FAILURE);
            }
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(SIMDCodegenTest, ElidesOptedOutRuntimeChecks) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
from simd import Vec

@export
def unchecked_load(data: List[int], offset: int):
    return Vec[int, 4](data, offset, check=False)
@export
def unchecked_bytes(data: bytes, offset: int):
    return Vec[u8, 16](data, offset, check=False)
@export
def unchecked_extract(value: Vec[int, 4], index: int):
    return value.extract(index, check=False)
@export
def unchecked_insert(value: Vec[int, 4], index: int, replacement: int):
    return value.insert(index, replacement, check=False)
@export
def unchecked_shuffle(value: Vec[int, 4], indices: Vec[int, 4]):
    return value.shuffle(indices, check=False)
@export
def unchecked_lshift(value: Vec[u32, 4], counts: Vec[u32, 4]):
    return value.lshift(counts, check=False)
@export
def unchecked_rshift(value: Vec[u32, 4], count: int):
    return value.rshift(count, check=False)
@export
def unchecked_floordiv(value: Vec[u32, 4], divisors: Vec[u32, 4]):
    return value.floordiv(divisors, check=False)
@export
def unchecked_mod(value: Vec[u32, 4], divisors: Vec[u32, 4]):
    return value.mod(divisors, check=False)
@export
def checked_load(data: List[int], offset: int):
    return Vec[int, 4](data, offset)
@export
def checked_extract(value: Vec[int, 4], index: int):
    return value.extract(index)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto name : {"unchecked_load", "unchecked_bytes", "unchecked_extract",
                          "unchecked_insert", "unchecked_shuffle", "unchecked_lshift",
                          "unchecked_rshift", "unchecked_floordiv", "unchecked_mod"}) {
          auto *function = module->getFunction(name);
          EXPECT_NE(function, nullptr);
          if (!function)
            continue;
          for (auto &block : *function)
            for (auto &instruction : block) {
              const bool runtimeCheck = llvm::isa<llvm::CallBase>(instruction) ||
                                        llvm::isa<llvm::BranchInst>(instruction);
              EXPECT_FALSE(runtimeCheck) << name;
              if (runtimeCheck)
                llvm::errs() << name << " retained " << instruction << '\n';
            }
        }
        for (auto name : {"checked_load", "checked_extract"}) {
          auto *function = module->getFunction(name);
          EXPECT_NE(function, nullptr);
          bool checked = false;
          if (function)
            for (auto &block : *function)
              for (auto &instruction : block)
                if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&instruction))
                  checked |= branch->isConditional();
          EXPECT_TRUE(checked) << name;
          if (!checked)
            llvm::errs() << name << " lost its default runtime check\n";
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(IntrinsicCodegenTest, MaterializesSharedAddressTakenQuery) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          auto options = Options::getDefault("build/codon_test");
          options->debug = debug;
          options->standalone = true;
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("intrinsic_address.codon",
                                            "@export\ndef indirect_query(): return 0\n"
                                            "@export\ndef second_query(): return 0\n"));
          auto *module = compiler.getModule();
          compiler.getPassManager()->run(module);
          auto *query =
              module->getIntrinsic(ir::InternalFunc::Intrinsic::SIZEOF,
                                   module->unsafeGetPointerType(module->getIntType()));
          for (auto *variable : *module) {
            auto *function = ir::cast<ir::BodiedFunc>(variable);
            if (!function || (function->getUnmangledName() != "indirect_query" &&
                              function->getUnmangledName() != "second_query"))
              continue;
            auto *holder = module->Nr<ir::Var>(query->getType());
            function->push_back(holder);
            auto *prefix = module->Nr<ir::SeriesFlow>();
            prefix->push_back(
                module->Nr<ir::AssignInstr>(holder, module->Nr<ir::VarValue>(query)));
            auto *callee =
                module->Nr<ir::FlowInstr>(prefix, module->Nr<ir::VarValue>(holder));
            auto *body = module->Nr<ir::SeriesFlow>();
            body->push_back(
                module->Nr<ir::ReturnInstr>(module->Nr<ir::CallInstr>(callee)));
            function->setBody(body);
          }
          compiler.getLLVMVisitor()->visit(module);
          auto *llvmModule = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*llvmModule, &llvm::errs()));
          size_t wrappers = 0;
          for (auto &function : *llvmModule) {
            if (!function.getName().contains("intrinsic.sizeof"))
              continue;
            ++wrappers;
            EXPECT_TRUE(function.hasPrivateLinkage());
            auto *returned = llvm::dyn_cast<llvm::ReturnInst>(
                function.getEntryBlock().getTerminator());
            ASSERT_NE(returned, nullptr);
            auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(returned->getReturnValue());
            ASSERT_NE(constant, nullptr);
            EXPECT_EQ(constant->getZExtValue(),
                      llvmModule->getDataLayout().getPointerSize());
          }
          EXPECT_EQ(wrappers, 1u);
          for (auto name : {"indirect_query", "second_query"}) {
            auto *function = llvmModule->getFunction(name);
            ASSERT_NE(function, nullptr);
            size_t indirect = 0;
            for (auto &block : *function)
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  indirect += !call->getCalledFunction();
            EXPECT_EQ(indirect, 1u);
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(IntrinsicCodegenTest, RepresentationCastsShareIdentityLowering) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        llvm::cantFail(compiler.parseCode(
            "representation_cast.codon",
            "class RepresentationBase(object):\n"
            "    value: int\n"
            "class RepresentationChild(RepresentationBase):\n"
            "    extra: int\n"
            "@tuple\n"
            "class RepresentationPair:\n"
            "    first: int\n"
            "    second: int\n"
            "@export\n"
            "def representation_pointer(value: RepresentationBase):\n"
            "    return type._force_cast(type._ref_raw(value), RepresentationBase)\n"
            "@export\n"
            "def representation_optional(value: Optional[RepresentationBase]):\n"
            "    return type._force_cast(value, Optional[RepresentationBase])\n"
            "@export\n"
            "def representation_raw(value: Ptr[u8]):\n"
            "    return type._force_cast(value, Ptr[u8])\n"
            "@export\n"
            "def representation_generator(value: Generator[int]):\n"
            "    return type._force_cast(value, Generator[int])\n"
            "@export\n"
            "def representation_function(value: Function[[int], int]):\n"
            "    return type._force_cast(value, Function[[int], int])\n"
            "@export\n"
            "def representation_record(value: tuple[int, int]):\n"
            "    return type._force_value_cast(value, RepresentationPair)\n"
            "@export\n"
            "def representation_scalar(value: int):\n"
            "    return type._force_value_cast(value, int)\n"
            "print(representation_pointer(RepresentationChild(value=7, "
            "extra=9)).value)\n"));
        llvm::cantFail(compiler.compile());
        bool pointer = false;
        bool raw = false;
        bool record = false;
        for (auto *variable : *compiler.getModule()) {
          auto *function = ir::cast<ir::InternalFunc>(variable);
          if (!function)
            continue;
          const auto &name = function->getName();
          bool pointerHelper = name.find("._force_cast") != std::string::npos;
          bool rawHelper = name.find("._ref_raw") != std::string::npos;
          bool recordHelper = name.find("._force_value_cast") != std::string::npos;
          if (!pointerHelper && !rawHelper && !recordHelper)
            continue;
          EXPECT_EQ(function->getIntrinsic(),
                    ir::InternalFunc::Intrinsic::REPRESENTATION_CAST);
          EXPECT_TRUE(function->hasValidIntrinsicSignature());
          pointer |= pointerHelper;
          raw |= rawHelper;
          record |= recordHelper;
        }
        EXPECT_TRUE(pointer);
        EXPECT_TRUE(raw);
        EXPECT_TRUE(record);
        auto *module = compiler.getLLVMVisitor()->getModule();
        ir::optimize(module, options.get());
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (const auto *name :
             {"representation_pointer", "representation_optional", "representation_raw",
              "representation_generator", "representation_function",
              "representation_record", "representation_scalar"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          ASSERT_EQ(function->arg_size(), 1u);
          ASSERT_EQ(function->size(), 1u);
          auto *returned =
              llvm::dyn_cast<llvm::ReturnInst>(function->front().getTerminator());
          ASSERT_NE(returned, nullptr);
          EXPECT_EQ(returned->getReturnValue(), function->getArg(0)) << name;
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(IntrinsicCodegenTest, PointerCastHelpersRejectNonPointerTypes) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          for (const auto *source :
               {"print(type._force_cast(1, int))\n", "print(type._ref_raw(1))\n",
                "print(type._force_cast(1, Ptr[u8]))\n",
                "print(type._force_cast(Ptr[u8](1), int))\n",
                "@export\ndef invalid(value: Optional[Ptr[u8]]):\n"
                "    return type._force_cast(value, Optional[Ptr[u8]])\n",
                "@export\ndef invalid(value: Optional[Generator[int]]):\n"
                "    return type._force_cast(value, Optional[Generator[int]])\n",
                "@export\ndef invalid(value: Optional[Function[[int], int]]):\n"
                "    return type._force_cast(value, Optional[Function[[int], "
                "int]])\n"}) {
            auto options = Options::getDefault("build/codon_test");
            options->debug = debug;
            options->standalone = true;
            Compiler compiler(*options);
            auto error = compiler.parseCode("invalid_pointer_cast.codon", source);
            EXPECT_TRUE(bool(error)) << source;
            if (error)
              EXPECT_NE(llvm::toString(std::move(error))
                            .find("pointer cast requires pointer-like source and "
                                  "destination types"),
                        std::string::npos)
                  << source;
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(IntrinsicCodegenTest, RepresentationCastRejectsDifferentLLVMTypes) {
  for (bool debug : {false, true}) {
    ASSERT_EXIT(
        {
          auto options = Options::getDefault("build/codon_test");
          options->debug = debug;
          options->standalone = true;
          Compiler compiler(*options);
          llvm::cantFail(
              compiler.parseCode("invalid_representation_cast.codon",
                                 "@export\ndef incompatible_cast(value: int):\n"
                                 "    return type._force_value_cast(value, float)\n"));
          llvm::cantFail(compiler.compile());
          std::_Exit(EXIT_SUCCESS);
        },
        testing::ExitedWithCode(EXIT_FAILURE),
        "invalid representation-preserving cast");
  }
}

TEST(RTTICodegenTest, UsesUnconditionalBaseExceptionSelector) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        llvm::cantFail(compiler.parseCode("exception_selector.codon",
                                          "@export\n"
                                          "def catch_root(error: BaseException):\n"
                                          "    try:\n"
                                          "        raise error\n"
                                          "    except ValueError:\n"
                                          "        return 1\n"
                                          "    except BaseException:\n"
                                          "        return 2\n"
                                          "@export\n"
                                          "def catch_all(error: BaseException):\n"
                                          "    try:\n"
                                          "        raise error\n"
                                          "    except:\n"
                                          "        return 3\n"));
        llvm::cantFail(compiler.compile());
        auto *module = compiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        bool foundRoot = false;
        bool foundTyped = false;
        bool foundAll = false;
        for (auto &global : module->globals()) {
          auto name = global.getName();
          if (name.starts_with("codon.win.catchids")) {
            auto *ids = global.getInitializer();
            for (unsigned i = 0; i < ids->getType()->getArrayNumElements(); ++i) {
              auto selector = llvm::cast<llvm::ConstantInt>(ids->getAggregateElement(i))
                                  ->getSExtValue();
              foundRoot |= selector == runtime::BASE_EXCEPTION_SELECTOR;
              foundTyped |= selector > runtime::CATCH_ALL_SELECTOR;
            }
            continue;
          }
          if (!name.starts_with("codon.typeidx."))
            continue;
          auto selector = llvm::cast<llvm::ConstantInt>(
                              global.getInitializer()->getAggregateElement(0u))
                              ->getSExtValue();
          if (name.contains("BaseException")) {
            foundRoot = true;
            EXPECT_EQ(selector, runtime::BASE_EXCEPTION_SELECTOR);
          } else if (name.contains("ValueError")) {
            foundTyped = true;
            EXPECT_GT(selector, runtime::CATCH_ALL_SELECTOR);
          } else if (name.contains("<all>")) {
            foundAll = true;
            EXPECT_EQ(selector, runtime::CATCH_ALL_SELECTOR);
          }
        }
        if (llvm::Triple(module->getTargetTriple()).isWindowsMSVCEnvironment()) {
          // SEH catch-all handlers use selector zero directly, without a typeidx
          // global or a call to the typed exception matcher.
          auto *catchAll = module->getFunction("catch_all");
          ASSERT_NE(catchAll, nullptr);
          foundAll = true;
          for (auto &block : *catchAll)
            for (auto &instruction : block)
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                if (auto *callee = call->getCalledFunction())
                  EXPECT_NE(callee->getName(), "seq_exc_match");
        }
        EXPECT_TRUE(foundRoot && foundTyped && foundAll);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, KeepsBaseFieldsAtStableOffsets) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(
            "class PrefixBase(object):\n"
            "    tag: u8\n"
            "    value: int\n"
            "class PrefixChild(PrefixBase):\n"
            "    extra: int\n"
            "class PrefixGrandchild(PrefixChild):\n"
            "    padding: tuple[int, int, int]\n"
            "@export\n"
            "def prefix_update(value: PrefixBase, delta: int):\n"
            "    value.value += delta\n"
            "    return value.value\n"
            "@export\n"
            "def prefix_child_update(value: PrefixChild, delta: int):\n"
            "    value.extra += delta\n"
            "    return value.extra\n"
            "@export\n"
            "def prefix_base(): return PrefixBase(tag=u8(1), value=11)\n"
            "@export\n"
            "def prefix_child(): return PrefixChild(tag=u8(2), value=13, extra=17)\n"
            "@export\n"
            "def prefix_grandchild():\n"
            "    return PrefixGrandchild(tag=u8(3), value=19, extra=23, "
            "padding=(29, 31, 37))\n");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (const auto *name : {"prefix_update", "prefix_child_update"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          size_t loads = 0;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
                ++loads;
                EXPECT_FALSE(load->getType()->isPointerTy()) << name;
              }
              EXPECT_FALSE(llvm::isa<llvm::CallBase>(instruction)) << name;
            }
          }
          EXPECT_EQ(loads, 1u) << name;
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, FoldsUniformFieldsAndSpecializesCalls) {
  ASSERT_EXIT(
      {
        auto compiler =
            compileAndOptimize("import sys\n"
                               "class FixedBase:\n"
                               "    value: int\n"
                               "    def result(self): return self.value + 1\n"
                               "class FixedChild(FixedBase):\n"
                               "    def result(self): return self.value + 2\n"
                               "@noinline\n"
                               "def field_kernel(value: FixedBase):\n"
                               "    value.value += 1\n"
                               "    return value.value\n"
                               "@noinline\n"
                               "def dispatch_kernel(value: FixedBase):\n"
                               "    return value.result()\n"
                               "if len(sys.argv) & 1:\n"
                               "    value: FixedBase = FixedBase(len(sys.argv))\n"
                               "else:\n"
                               "    value: FixedBase = FixedChild(len(sys.argv))\n"
                               "print(field_kernel(value), dispatch_kernel(value))\n");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        bool foundFields = false;
        bool foundDispatch = false;
        for (auto &function : *module) {
          bool fields = function.getName().starts_with("field_kernel.");
          bool dispatch = function.getName().starts_with("dispatch_kernel.");
          foundFields |= fields;
          foundDispatch |= dispatch;
          for (auto &block : function) {
            for (auto &instruction : block) {
              if (fields) {
                if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
                  EXPECT_FALSE(load->getType()->isPointerTy());
              }
              if (dispatch) {
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  EXPECT_NE(call->getCalledFunction(), nullptr);
              }
            }
          }
        }
        EXPECT_TRUE(foundFields);
        EXPECT_TRUE(foundDispatch);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, DevirtualizesKnownExceptionFields) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        llvm::cantFail(compiler.parseCode(
            "devirtualize.codon",
            "class ExceptionPadding(object):\n"
            "    padding: int\n"
            "class LargerIndexError(IndexError, ExceptionPadding):\n"
            "    payload: str\n"
            "    def __init__(self, message: str):\n"
            "        super().__init__(message)\n"
            "        self.padding = 17\n"
            "        self.payload = message\n"
            "@export\n"
            "def known_exception(message: str, choose: bool):\n"
            "    if choose:\n"
            "        error = IndexError(message)\n"
            "    else:\n"
            "        error = IndexError(\"fallback\")\n"
            "    error.message = message\n"
            "    return error.message\n"
            "@export\n"
            "def unknown_exception(error: IndexError, message: str):\n"
            "    error.message = message\n"
            "    return error.message\n"
            "print(LargerIndexError(\"child\").payload)\n"));
        llvm::cantFail(compiler.compile());
        auto *module = compiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto check = [&](const std::string &name, bool dynamic) {
          auto *kernel = module->getFunction(name);
          ASSERT_NE(kernel, nullptr);
          size_t lookups = 0;
          size_t specializedConstructors = 0;
          for (auto &block : *kernel) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (callee && callee->getName().starts_with(".codon.field.offset"))
                ++lookups;
              if (!dynamic && call) {
                EXPECT_NE(callee, nullptr) << name;
                if (callee &&
                    callee->getName().starts_with("std.internal.types.error.") &&
                    callee->getName().contains(".__init__")) {
                  EXPECT_TRUE(callee->getName().contains(".devirtualized")) << name;
                  ++specializedConstructors;
                }
              }
            }
          }
          EXPECT_EQ(lookups != 0, dynamic) << name;
          if (!dynamic)
            EXPECT_EQ(specializedConstructors, 2u);
          if (testing::Test::HasFailure())
            kernel->print(llvm::errs());
        };
        check("known_exception", false);
        check("unknown_exception", true);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, DevirtualizationRespectsControlFlow) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        llvm::cantFail(compiler.parseCode("devirtualize_cfg.codon", R"(
class FieldBase(object):
  value: int

class FieldPadding(object):
  extra: int

class FieldChild(FieldBase, FieldPadding):
  pass

class NoInlineRecord(object):
  value: int

  @noinline
  def __init__(self, value: int):
    self.value = value

@export
def annotated_constructor(number: int):
  return NoInlineRecord(number).value

@export
def alias_field(number: int):
  value = FieldBase(number)
  alias = value
  value = FieldBase(number + 1)
  alias.value += 2
  return alias.value

@export
def mixed_field(flag: bool):
  if flag:
    value: FieldBase = FieldBase(1)
  else:
    value: FieldBase = FieldChild(value=2, extra=3)
  return value.value

@export
def parameter_field(value: FieldBase, flag: bool):
  if flag:
    value = FieldBase(4)
  return value.value

@export
def loop_field(value: FieldBase, count: int):
  total = 0
  for index in range(count):
    total += value.value
    value = FieldBase(index)
  return total

@export
def exact_loop_field(count: int):
  value = FieldBase(0)
  for index in range(count):
    value = FieldBase(index)
  return value.value

@export
def child_field(number: int):
  value: FieldBase = FieldChild(value=number, extra=17)
  value.value += 1
  return value.value

@export
def escaped_variable(number: int, replacement: FieldBase):
  value = FieldBase(number)
  pointer = __ptr__(value)
  pointer[0] = replacement
  return value.value

@export
def caught_field(value: IndexError):
  try:
    raise value
  except IndexError as error:
    return error.message

@export
def constructor_named_function(value: FieldBase):
  return value

@export
def unknown_factory_field(value: FieldBase):
  return constructor_named_function(value).value
)"));
        llvm::cantFail(compiler.compile());
        auto *module = compiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto check = [&](const std::string &name, bool dynamic) {
          auto *kernel = module->getFunction(name);
          ASSERT_NE(kernel, nullptr);
          size_t lookups = 0;
          for (auto &block : *kernel) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              lookups += callee && callee->getName().starts_with(".codon.field.offset");
            }
          }
          EXPECT_EQ(lookups != 0, dynamic) << name;
          if (testing::Test::HasFailure())
            kernel->print(llvm::errs());
        };
        check("alias_field", false);
        check("mixed_field", true);
        check("parameter_field", true);
        check("loop_field", true);
        check("exact_loop_field", false);
        check("child_field", false);
        check("escaped_variable", true);
        check("unknown_factory_field", true);
        auto *annotated = module->getFunction("annotated_constructor");
        ASSERT_NE(annotated, nullptr);
        size_t constructors = 0;
        for (auto &block : *annotated) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            constructors += callee &&
                            callee->getName().starts_with("NoInlineRecord.") &&
                            callee->getName().contains(".__init__");
          }
        }
        EXPECT_EQ(constructors, 1u);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, DevirtualizationRejectsSharedEvaluationLocations) {
  ASSERT_EXIT(
      {
        struct CollectFields : ir::util::Operator {
          std::vector<ir::ExtractInstr *> fields;
          void handle(ir::ExtractInstr *value) override {
            if (value->getField() == "value")
              fields.push_back(value);
          }
        };
        struct ShareValues : ir::transform::Pass {
          std::string getKey() const override { return "test-share-values"; }
          void run(ir::Module *module) override {
            size_t changed = 0;
            for (auto *variable : *module) {
              auto *function = ir::cast<ir::BodiedFunc>(variable);
              if (!function || function->getUnmangledName().find("sharing_") != 0)
                continue;
              CollectFields collected;
              collected.process(function->getBody());
              ASSERT_EQ(collected.fields.size(), 2u);
              auto *receiverType = collected.fields.front()->getVal()->getType();
              ASSERT_EQ(receiverType, collected.fields.back()->getVal()->getType());
              auto *local = module->N<ir::Var>(function, receiverType);
              function->push_back(local);
              auto *read = module->N<ir::VarValue>(function, local);
              auto *flow = module->N<ir::FlowInstr>(
                  function, module->N<ir::SeriesFlow>(function), read);
              ir::util::CloneVisitor clone(module);
              auto *assignment = module->N<ir::AssignInstr>(
                  function, local, clone.clone(collected.fields.front()->getVal()));
              auto *constant = module->getInt(42);
              auto *reference = module->N<ir::VarValue>(function, function);
              const auto &name = function->getUnmangledName();
              for (auto *field : collected.fields) {
                auto *setup = module->N<ir::SeriesFlow>(field);
                setup->push_back(constant);
                setup->push_back(reference);
                setup->push_back(
                    module->N<ir::AssignInstr>(field, local, field->getVal()));
                ir::Value *receiver = module->N<ir::VarValue>(field, local);
                if (name == "sharing_read")
                  receiver = read;
                else if (name == "sharing_flow")
                  receiver = flow;
                else if (name == "sharing_assignment")
                  setup->push_back(assignment);
                field->setVal(module->N<ir::FlowInstr>(field, setup, receiver));
              }
              ++changed;
            }
            EXPECT_EQ(changed, 4u);
          }
        };
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        compiler.getPassManager()->registerPass(
            std::make_unique<ShareValues>(),
            ir::transform::cleanup::DevirtualizationPass::KEY, {},
            {ir::analyze::dataflow::CFAnalysis::KEY,
             ir::analyze::dataflow::RDAnalysis::KEY});
        std::string source =
            "class SharingBase(object):\n"
            "    value: int\n"
            "class SharingPadding(object):\n"
            "    padding: int\n"
            "class SharingChild(SharingBase, SharingPadding):\n"
            "    pass\n"
            "@noinline\n"
            "def make_sharing_base(number: int) -> SharingBase:\n"
            "    return SharingBase(value=number)\n"
            "@noinline\n"
            "def make_sharing_child(number: int) -> SharingBase:\n"
            "    return SharingChild(value=number + 1, padding=1000)\n";
        for (const auto *name : {"sharing_read", "sharing_flow", "sharing_assignment",
                                 "sharing_distinct"}) {
          source += "@export\n@noinline\ndef " + std::string(name) +
                    "(number: int):\n"
                    "    current: SharingBase = make_sharing_base(number)\n"
                    "    first = current.value\n"
                    "    current = make_sharing_child(number)\n"
                    "    return first + current.value\n";
        }
        llvm::cantFail(compiler.parseCode("devirtualize_shared.codon", source));
        llvm::cantFail(compiler.compile());
        auto *module = compiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (const auto *name : {"sharing_read", "sharing_flow", "sharing_assignment",
                                 "sharing_distinct"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          size_t lookups = 0;
          for (auto &block : *function)
            for (auto &instruction : block)
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                if (auto *callee = call->getCalledFunction())
                  lookups += callee->getName().starts_with(".codon.field.offset");
          EXPECT_EQ(lookups, std::string(name) == "sharing_distinct" ? 0u : 2u) << name;
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, SpecializesExactArgumentContextsWithoutInlining) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        std::string source =
            "class ContextBase(object):\n"
            "    value: int\n"
            "    def result(self):\n"
            "        return self.value\n"
            "class ContextPadding(object):\n"
            "    extra: int\n"
            "class ContextChild(ContextBase, ContextPadding):\n"
            "    def result(self):\n"
            "        return self.extra\n"
            "@llvm\n"
            "def context_opaque_identity(value: ContextBase) -> ContextBase:\n"
            "    ret ptr %value\n"
            "@export\n"
            "def context_opaque(number: int):\n"
            "    return context_opaque_identity(ContextBase(number)).value\n"
            "@export\n"
            "@noinline\n"
            "def context_local(value: ContextBase):\n"
            "    return ContextBase(4).result() + value.value\n"
            "@noinline\n"
            "def context_late(value: int):\n"
            "    return value + 1\n"
            R"(
@export
@noinline
def context_read(value: ContextBase):
    return value.value

@export
@noinline
def context_pack(value: ContextBase):
    return ((value,), 3)

@export
@noinline
def context_alternate(value: ContextBase, other: ContextBase, count: int) -> int:
    if count:
        return context_alternate(other, value, count - 1)
    return value.value

@export
def context_first(number: int):
    return context_read(ContextBase(number))

@export
def context_second(number: int):
    return context_read(ContextBase(number + 1))

@export
def context_nested(number: int):
    return context_pack(ContextChild(value=number, extra=9))[0][0].value

print(context_read(ContextBase(0)))
print(context_alternate(ContextBase(7), ContextChild(value=11, extra=13), 3))
print(context_local(ContextChild(value=5, extra=7)))
)";
        for (int index = 0; index < 12; ++index) {
          auto name = "ContextVariant" + std::to_string(index);
          source += "\nclass " + name + "(ContextBase):\n    extra: int\n";
          source += "print(context_read(" + name + "(1, 2)))\n";
        }
        llvm::cantFail(compiler.parseCode("devirtualize_contexts.codon", source));
        auto *cirModule = compiler.getModule();
        auto *late =
            cirModule->getOrRealizeFunc("context_late", {cirModule->getIntType()});
        ASSERT_NE(late, nullptr);
        auto lateId = late->getId();
        auto lateReference = late->referenceString();
        llvm::cantFail(compiler.compile());
        auto *module = compiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto hasLookup = [](llvm::Function *function) {
          for (auto &block : *function)
            for (auto &instruction : block)
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                if (auto *callee = call->getCalledFunction())
                  if (callee->getName().starts_with(".codon.field.offset"))
                    return true;
          return false;
        };
        auto readTarget = [&](const char *name) -> llvm::Function * {
          auto *function = module->getFunction(name);
          if (!function)
            return nullptr;
          for (auto &block : *function)
            for (auto &instruction : block)
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                if (auto *callee = call->getCalledFunction())
                  if (callee->getName().starts_with("context_read"))
                    return callee;
          return nullptr;
        };
        auto *first = readTarget("context_first");
        ASSERT_NE(first, nullptr);
        EXPECT_TRUE(first->getName().contains(".devirtualized"));
        EXPECT_EQ(first, readTarget("context_second"));
        auto *original = module->getFunction("context_read");
        ASSERT_NE(original, nullptr);
        EXPECT_TRUE(original->hasExternalLinkage());
        EXPECT_TRUE(hasLookup(original));
        auto *nested = module->getFunction("context_nested");
        ASSERT_NE(nested, nullptr);
        EXPECT_FALSE(hasLookup(nested));
        auto *opaque = module->getFunction("context_opaque");
        ASSERT_NE(opaque, nullptr);
        EXPECT_TRUE(hasLookup(opaque));
        size_t readVariants = 0;
        size_t recursiveVariants = 0;
        size_t localVariants = 0;
        for (auto &function : *module) {
          if (!function.getName().contains(".devirtualized"))
            continue;
          bool read = function.getName().starts_with("context_read");
          bool recursive = function.getName().starts_with("context_alternate");
          bool local = function.getName().starts_with("context_local");
          if (!read && !recursive && !local)
            continue;
          readVariants += read;
          recursiveVariants += recursive;
          localVariants += local;
          EXPECT_TRUE(function.hasPrivateLinkage());
          EXPECT_TRUE(function.hasFnAttribute(llvm::Attribute::NoInline));
          EXPECT_FALSE(hasLookup(&function));
          if (recursive) {
            bool foundRecursion = false;
            for (auto &block : function)
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  if (auto *callee = call->getCalledFunction())
                    if (callee->getName().starts_with("context_alternate")) {
                      foundRecursion = true;
                      EXPECT_NE(callee, &function);
                      EXPECT_TRUE(callee->getName().contains(".devirtualized"));
                    }
            EXPECT_TRUE(foundRecursion);
          }
        }
        EXPECT_EQ(readVariants, 8u);
        EXPECT_EQ(recursiveVariants, 2u);
        EXPECT_EQ(localVariants, 1u);
        auto emittedNames = [](llvm::Module *module) {
          std::vector<std::string> names;
          for (auto &function : *module)
            if (function.getName().contains(".devirtualized") ||
                function.getName().starts_with("context_late"))
              names.push_back(function.getName().str());
          std::sort(names.begin(), names.end());
          return names;
        };
        auto emittedTargets = [](llvm::Module *module) {
          std::vector<std::vector<std::string>> targets;
          for (auto &function : *module) {
            size_t callIndex = 0;
            for (auto &block : function)
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  if (auto *callee = call->getCalledFunction())
                    if (callee->getName().contains(".devirtualized"))
                      targets.push_back({function.getName().str(),
                                         std::to_string(callIndex++),
                                         callee->getName().str()});
          }
          std::sort(targets.begin(), targets.end());
          return targets;
        };
        auto names = emittedNames(module);
        auto targets = emittedTargets(module);
        EXPECT_FALSE(targets.empty());
        EXPECT_TRUE(std::any_of(names.begin(), names.end(), [](const auto &name) {
          return name.find("context_late") == 0;
        }));
        Compiler shiftedCompiler(*options);
        llvm::cantFail(
            shiftedCompiler.parseCode("devirtualize_contexts.codon", source));
        auto *shiftedCIR = shiftedCompiler.getModule();
        for (int index = 0; index < 97; ++index)
          shiftedCIR->N<ir::Var>(SrcInfo(), shiftedCIR->getIntType());
        auto *shiftedLate =
            shiftedCIR->getOrRealizeFunc("context_late", {shiftedCIR->getIntType()});
        ASSERT_NE(shiftedLate, nullptr);
        EXPECT_NE(lateId, shiftedLate->getId());
        EXPECT_NE(lateReference, shiftedLate->referenceString());
        llvm::cantFail(shiftedCompiler.compile());
        auto *shiftedModule = shiftedCompiler.getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*shiftedModule, &llvm::errs()));
        EXPECT_EQ(names, emittedNames(shiftedModule));
        EXPECT_EQ(targets, emittedTargets(shiftedModule));
        llvm::Function *other = nullptr;
        for (auto &function : *module)
          if (&function != first && function.getName().starts_with("context_read") &&
              function.getName().contains(".devirtualized")) {
            other = &function;
            break;
          }
        ASSERT_NE(other, nullptr);
        auto firstName = first->getName().str();
        auto otherName = other->getName().str();
        first->setName(firstName + ".swap");
        other->setName(firstName);
        first->setName(otherName);
        EXPECT_EQ(names, emittedNames(module));
        EXPECT_NE(targets, emittedTargets(module));
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        if (testing::Test::HasFailure()) {
          llvm::errs() << "read variants: " << readVariants
                       << ", recursive variants: " << recursiveVariants << '\n';
          first->print(llvm::errs());
          nested->print(llvm::errs());
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, StabilizesSpecializationsAcrossRealizationOrder) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        std::vector<std::string> originalTargets;
        std::vector<std::string> originalQueries;
        for (int reversed = 0; reversed < 2; ++reversed) {
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("pgo_order.codon", R"(
class OrderBase(object):
    value: int
    @noinline
    def result(self):
        return self.value

class OrderFirst(OrderBase):
    extra: int
    @noinline
    def result(self):
        return self.extra

class OrderSecond(OrderBase):
    extra: int
    @noinline
    def result(self):
        return self.extra

@noinline
def order_read(value: OrderBase):
    return value.result()

def order_first(number: int):
    return order_read(OrderFirst(number, number + 1))

def order_second(number: int):
    return order_read(OrderSecond(number, number + 2))
)"));
          auto *cirModule = compiler.getModule();
          auto queryTypes = (std::vector<ir::Type *>{cirModule->getIntType(),
                                                     cirModule->getBoolType()});
          if (reversed)
            std::reverse(queryTypes.begin(), queryTypes.end());
          for (auto *type : queryTypes)
            cirModule->getIntrinsic(ir::InternalFunc::Intrinsic::SIZEOF, type);
          std::sort(queryTypes.begin(), queryTypes.end(), [](auto *left, auto *right) {
            return left->getName() < right->getName();
          });
          std::vector<std::string> queries;
          for (auto *type : queryTypes)
            queries.push_back(
                cirModule->getIntrinsic(ir::InternalFunc::Intrinsic::SIZEOF, type)
                    ->getName());
          EXPECT_NE(queries.front(), queries.back());
          if (reversed)
            EXPECT_EQ(originalQueries, queries);
          else
            originalQueries = queries;
          auto entries = (std::vector<std::string>{"order_first", "order_second"});
          if (reversed)
            std::reverse(entries.begin(), entries.end());
          for (const auto &entry : entries) {
            auto *function =
                cirModule->getOrRealizeFunc(entry, {cirModule->getIntType()});
            ASSERT_NE(function, nullptr);
            ir::util::setExport(function, true);
          }
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          std::sort(entries.begin(), entries.end());
          std::vector<std::string> targets;
          for (const auto &entry : entries) {
            auto *function = module->getFunction(entry);
            ASSERT_NE(function, nullptr);
            llvm::Function *target = nullptr;
            for (auto &block : *function)
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction))
                  if (auto *callee = call->getCalledFunction())
                    if (callee->getName().starts_with("order_read") &&
                        callee->getName().contains(".devirtualized")) {
                      EXPECT_EQ(target, nullptr);
                      target = callee;
                    }
            ASSERT_NE(target, nullptr);
            targets.push_back(target->getName().str());
          }
          ASSERT_EQ(targets.size(), 2u);
          EXPECT_NE(targets.front(), targets.back());
          if (reversed)
            EXPECT_EQ(originalTargets, targets);
          else
            originalTargets = targets;
          if (testing::Test::HasFailure())
            for (const auto &target : targets)
              llvm::errs() << "reversed=" << reversed << " target=" << target << '\n';
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, StabilizesGeneratedHelpersAcrossRealizationOrder) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        options->disabled.push_back("core-pythonic-generator-loop-fusion");
        std::vector<std::vector<std::string>> originalTargets;
        for (int reversed = 0; reversed < 2; ++reversed) {
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("helper_order.codon", R"(
import numpy as np

def helper_values(count: int):
    for index in range(count):
        yield index + 1

def helper_first(count: int):
    total = 0
    @par
    for index in range(count):
        total += index
    @par
    for value in helper_values(count):
        total += value
    values = np.arange(count, dtype=float)
    return total + sum(helper_values(count)) + (values * values + 1.0).sum()

def helper_second(count: int):
    total = 0
    @par
    for index in range(count):
        total += index * index
    @par
    for value in helper_values(count):
        total += value * value
    values = np.arange(count, dtype=float)
    return total + sum(helper_values(count), 2) + (values * values + 2.0).sum()
)"));
          auto *cirModule = compiler.getModule();
          auto entries = (std::vector<std::string>{"helper_first", "helper_second"});
          if (reversed)
            std::reverse(entries.begin(), entries.end());
          for (const auto &entry : entries) {
            auto *function =
                cirModule->getOrRealizeFunc(entry, {cirModule->getIntType()});
            ASSERT_NE(function, nullptr);
            ir::util::setExport(function, true);
          }
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          std::sort(entries.begin(), entries.end());
          std::vector<std::vector<std::string>> targets;
          for (const auto &entry : entries) {
            auto *function = module->getFunction(entry);
            ASSERT_NE(function, nullptr);
            std::vector<llvm::Function *> pending{function};
            std::set<llvm::Function *> seen;
            std::vector<std::string> names;
            bool foundOutline = false;
            bool foundTaskReduction = false;
            bool foundGenerator = false;
            bool foundNumPy = false;
            while (!pending.empty()) {
              auto *current = pending.back();
              pending.pop_back();
              if (!seen.insert(current).second)
                continue;
              auto name = current->getName();
              bool outline = name.starts_with("__outlined");
              bool taskReduction = name.starts_with("__red_");
              bool generator = name.starts_with("__sum_wrapper");
              bool numpy = name.starts_with("__numpy_fusion_scalar_fn");
              if (outline || taskReduction || generator || numpy ||
                  name.starts_with("__omp_reducer") ||
                  name.contains("_loop_outline_template"))
                names.push_back(name.str());
              foundOutline |= outline;
              foundTaskReduction |= taskReduction;
              foundGenerator |= generator;
              foundNumPy |= numpy;
              for (auto &block : *current)
                for (auto &instruction : block)
                  for (auto &operand : instruction.operands())
                    if (auto *callee = llvm::dyn_cast<llvm::Function>(operand.get()))
                      pending.push_back(callee);
            }
            EXPECT_TRUE(foundOutline) << entry;
            EXPECT_TRUE(foundTaskReduction) << entry;
            EXPECT_TRUE(foundGenerator) << entry;
            EXPECT_TRUE(foundNumPy) << entry;
            std::sort(names.begin(), names.end());
            targets.push_back(std::move(names));
          }
          if (reversed)
            EXPECT_EQ(originalTargets, targets);
          else
            originalTargets = targets;
          if (testing::Test::HasFailure())
            for (size_t index = 0; index < targets.size(); ++index)
              for (const auto &name : targets[index])
                llvm::errs() << "reversed=" << reversed << " " << entries[index]
                             << " -> " << name << '\n';
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, StabilizesRealizationsAndClones) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        std::vector<std::string> originalNames;
        std::string originalReference;
        for (int shifted = 0; shifted < 2; ++shifted) {
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("pgo_names.codon",
                                            "@noinline\n"
                                            "def naming_pair(value):\n"
                                            "    return (value, value)\n"
                                            "def naming_unrelated(value: int):\n"
                                            "    return value + 3\n"));
          auto *cirModule = compiler.getModule();
          if (shifted)
            for (int index = 0; index < 97; ++index)
              cirModule->N<ir::Var>(SrcInfo(), cirModule->getIntType());
          auto *integer =
              cirModule->getOrRealizeFunc("naming_pair", {cirModule->getIntType()});
          auto *floating =
              cirModule->getOrRealizeFunc("naming_pair", {cirModule->getFloatType()});
          ASSERT_NE(integer, nullptr);
          ASSERT_NE(floating, nullptr);
          EXPECT_NE(integer, floating);
          EXPECT_EQ(integer, cirModule->getOrRealizeFunc("naming_pair",
                                                         {cirModule->getIntType()}));
          if (shifted)
            EXPECT_NE(originalReference, integer->referenceString());
          else
            originalReference = integer->referenceString();
          auto *unrelated = cirModule->getOrRealizeFunc("naming_unrelated",
                                                        {cirModule->getIntType()});
          ASSERT_NE(unrelated, nullptr);
          ir::util::CloneVisitor firstCloner(cirModule);
          if (shifted)
            firstCloner.forceClone(unrelated);
          auto *first = firstCloner.forceClone(integer);
          EXPECT_NE(first, integer);
          EXPECT_EQ(first, firstCloner.forceClone(integer));
          ir::util::CloneVisitor secondCloner(cirModule);
          auto *second = secondCloner.forceClone(integer);
          EXPECT_NE(second, first);
          EXPECT_NE(second->referenceString(), first->referenceString());
          auto *integerType = ir::cast<ir::FuncType>(integer->getType());
          auto *floatingType = ir::cast<ir::FuncType>(floating->getType());
          ir::Func *integerConstructor = nullptr;
          ir::Func *floatingConstructor = nullptr;
          for (auto *variable : *cirModule) {
            auto *function = ir::cast<ir::InternalFunc>(variable);
            if (!function ||
                function->getIntrinsic() != ir::InternalFunc::Intrinsic::RECORD_NEW)
              continue;
            auto *signature = ir::cast<ir::FuncType>(function->getType());
            if (signature->getReturnType() == integerType->getReturnType())
              integerConstructor = function;
            if (signature->getReturnType() == floatingType->getReturnType())
              floatingConstructor = function;
          }
          ASSERT_NE(integerConstructor, nullptr);
          ASSERT_NE(floatingConstructor, nullptr);
          EXPECT_NE(integerConstructor->getName(), floatingConstructor->getName());
          EXPECT_EQ(integerConstructor->getName(),
                    integerConstructor->getType()->getName());
          EXPECT_EQ(floatingConstructor->getName(),
                    floatingConstructor->getType()->getName());
          EXPECT_NE(integerConstructor->getType(), floatingConstructor->getType());
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          const auto &functions = compiler.getLLVMVisitor()->getFuncs();
          EXPECT_EQ(functions.at(integer->getId())->getName(),
                    integer->getName() + ".0");
          EXPECT_EQ(functions.at(first->getId())->getName(), integer->getName() + ".1");
          EXPECT_EQ(functions.at(second->getId())->getName(),
                    integer->getName() + ".2");
          std::vector<std::string> names;
          size_t integerFunctions = 0;
          size_t floatingFunctions = 0;
          size_t tupleConstructors = 0;
          for (auto &function : *module) {
            auto *tuple = llvm::dyn_cast<llvm::StructType>(function.getReturnType());
            if (!tuple || tuple->getNumElements() != 2)
              continue;
            if (tuple->getElementType(0) != tuple->getElementType(1) ||
                (!tuple->getElementType(0)->isIntegerTy(64) &&
                 !tuple->getElementType(0)->isDoubleTy()))
              continue;
            if (function.getName().starts_with("naming_pair")) {
              integerFunctions += tuple->getElementType(0)->isIntegerTy(64);
              floatingFunctions += tuple->getElementType(0)->isDoubleTy();
            } else if (function.getName().starts_with(integerConstructor->getName() +
                                                      ".") ||
                       function.getName().starts_with(floatingConstructor->getName() +
                                                      ".")) {
              ++tupleConstructors;
            } else {
              continue;
            }
            names.push_back(function.getName().str());
          }
          EXPECT_EQ(integerFunctions, 3u);
          EXPECT_EQ(floatingFunctions, 1u);
          EXPECT_EQ(tupleConstructors, 2u);
          std::sort(names.begin(), names.end());
          EXPECT_EQ(std::adjacent_find(names.begin(), names.end()), names.end());
          std::vector<std::string> expectedNames;
          expectedNames.push_back(integerConstructor->getName() + ".0");
          expectedNames.push_back(floatingConstructor->getName() + ".0");
          expectedNames.push_back(floating->getName() + ".0");
          for (int index = 0; index < 3; ++index)
            expectedNames.push_back(integer->getName() + "." + std::to_string(index));
          std::sort(expectedNames.begin(), expectedNames.end());
          EXPECT_EQ(expectedNames, names);
          if (shifted)
            EXPECT_EQ(originalNames, names);
          else
            originalNames = names;
          if (testing::Test::HasFailure()) {
            llvm::errs() << "shifted=" << shifted << " integer=" << integerFunctions
                         << " floating=" << floatingFunctions
                         << " constructors=" << tupleConstructors << '\n';
            llvm::errs() << integerConstructor->getName() << " / "
                         << floatingConstructor->getName() << '\n';
            for (const auto &name : names)
              llvm::errs() << name << '\n';
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, RemovesExceptionMachineryFromStringIndexing) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
@export
def exception_kernel(message: str):
    return IndexError(message).message

@export
def character_kernel(value: str, position: int):
    return value[position]
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto *exception = module->getFunction("exception_kernel");
        ASSERT_NE(exception, nullptr);
        size_t instructions = 0;
        for (auto &block : *exception)
          instructions += block.size();
        EXPECT_EQ(instructions, 1u);
        auto *returned =
            llvm::dyn_cast<llvm::ReturnInst>(exception->front().getTerminator());
        ASSERT_NE(returned, nullptr);
        EXPECT_EQ(returned->getReturnValue(), exception->getArg(0));

        auto *character = module->getFunction("character_kernel");
        ASSERT_NE(character, nullptr);
        bool canThrow = false;
        for (auto &block : *character) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            if (!call)
              continue;
            auto *callee = call->getCalledFunction();
            ASSERT_NE(callee, nullptr);
            auto name = callee->getName();
            EXPECT_FALSE(name.contains(".__init__"));
            EXPECT_FALSE(name.contains(".__getitem__"));
            EXPECT_FALSE(name.starts_with(".codon.field.offset"));
            canThrow |= name == "seq_throw";
          }
        }
        EXPECT_TRUE(canThrow);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, BoundsDispatchByReceiverSelection) {
  ASSERT_EXIT(
      {
        std::string source;
        auto hierarchy = [&](const std::string &prefix, int receivers,
                             int implementations, bool large) {
          // Pin the receiver type so that inherited methods share one target.
          // This fixture measures the LLVM cutoff, not runtime Self specialization.
          for (int index = 0; index < receivers; ++index) {
            auto name = prefix + std::to_string(index);
            auto parent = index ? prefix + "0" : "object";
            source += "class " + name + "(" + parent + "):\n";
            if (index < implementations) {
              source += "    def fee(self: " + name + ", units: int):\n";
              if (large) {
                for (int operation = 0; operation < 32; ++operation)
                  source += "        units = (units * 17 + " +
                            std::to_string(operation + 1) + ") & 1023\n";
              }
              source += "        return units * " + std::to_string(index + 17) + " + " +
                        std::to_string(index + 3) + "\n";
            } else {
              source += "    pass\n";
            }
            source += "print(" + name + "().fee(7))\n";
          }
          source += "@export\ndef " + prefix + "_dispatch(value: " + prefix +
                    "0, units: int):\n    return value.fee(units)\n";
        };
        hierarchy("Small", 4, 4, false);
        hierarchy("SmallShared", 4, 2, false);
        hierarchy("Boundary", 5, 5, false);
        hierarchy("Expanded", 8, 8, false);
        hierarchy("Shared", 64, 2, false);
        hierarchy("Singleton", 64, 1, false);
        hierarchy("SmallLarge", 3, 3, true);
        hierarchy("Large", 6, 6, true);
        hierarchy("General", 65, 65, false);
        hierarchy("SingletonLimit", 65, 1, false);
        auto compiler = compileAndOptimize(source);
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto &function : *module)
          EXPECT_FALSE(function.getName().starts_with(".codon.dispatch.target."));
        auto check = [&](const std::string &name, bool indirect) {
          auto *kernel = module->getFunction(name + "_dispatch");
          ASSERT_NE(kernel, nullptr);
          size_t indirectCalls = 0;
          for (auto &block : *kernel) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              if (!call)
                continue;
              auto *callee = call->getCalledFunction();
              indirectCalls += !callee;
            }
          }
          EXPECT_EQ(indirectCalls, indirect ? 1u : 0u) << name;
          if (testing::Test::HasFailure())
            kernel->print(llvm::errs());
        };
        // Sharing helps only when it removes selection altogether. Otherwise,
        // receiver count bounds per-site code regardless of method body size.
        check("Small", false);
        check("SmallShared", false);
        check("Boundary", true);
        check("Expanded", true);
        check("Shared", true);
        check("Singleton", false);
        check("SmallLarge", false);
        check("Large", true);
        check("General", true);
        check("SingletonLimit", true);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, ReusesJITFieldOwnerOffsets) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->jit = true;
        options->debug = false;
        jit::JIT instance(*options);
        llvm::cantFail(instance.init());
        llvm::cantFail(instance.compile(
            "class FieldBase(object):\n"
            "    balance: int\n"
            "    accrued: int\n"
            "@export\n"
            "def field_kernel(value: FieldBase, interest: int):\n"
            "    value.balance += interest\n"
            "    value.accrued += value.balance\n"
            "    return value.balance + value.accrued\n"
            "@export\n"
            "def field_loop(value: FieldBase, rounds: int):\n"
            "    for index in range(rounds):\n"
            "        value.balance = (value.balance * 3 + index) & 65535\n"
            "    return value.balance\n"
            "@export\n"
            "def exact_field(number: int):\n"
            "    value = FieldBase(number, 0)\n"
            "    value.balance += 2\n"
            "    return value.balance\n"));
        auto *compiler = instance.getCompiler();
        compiler->getPassManager()->run(compiler->getModule());
        auto moduleAndContext =
            compiler->getLLVMVisitor()->takeModule(compiler->getModule());
        auto *module = moduleAndContext.first.get();
        ir::optimize(module, compiler->getOptions());
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto *kernel = module->getFunction("field_kernel");
        ASSERT_NE(kernel, nullptr);
        size_t lookups = 0;
        for (auto &block : *kernel) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            if (callee && callee->getName().starts_with(".codon.field.offset"))
              ++lookups;
          }
        }
        // Both fields belong to one owner. Payload writes must not force a new
        // ancestry search for each subsequent field read or write.
        std::string code;
        llvm::raw_string_ostream output(code);
        kernel->print(output);
        EXPECT_EQ(lookups, 1u) << code;
        llvm::DominatorTree dominators(*kernel);
        llvm::LoopInfo loops(dominators);
        EXPECT_TRUE(loops.empty()) << code;
        if (testing::Test::HasFailure())
          llvm::errs() << code;

        auto *loopKernel = module->getFunction("field_loop");
        ASSERT_NE(loopKernel, nullptr);
        llvm::DominatorTree loopDominators(*loopKernel);
        llvm::LoopInfo kernelLoops(loopDominators);
        EXPECT_FALSE(kernelLoops.empty());
        size_t loopLookups = 0;
        for (auto &block : *loopKernel) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            if (callee && callee->getName().starts_with(".codon.field.offset")) {
              ++loopLookups;
              // The receiver is unchanged, so its owner offset belongs outside
              // the loop even though each iteration mutates its payload.
              EXPECT_EQ(kernelLoops.getLoopFor(&block), nullptr);
            }
          }
        }
        EXPECT_EQ(loopLookups, 1u);
        auto *exact = module->getFunction("exact_field");
        ASSERT_NE(exact, nullptr);
        for (auto &block : *exact) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            if (callee)
              EXPECT_FALSE(callee->getName().starts_with(".codon.field.offset"));
          }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(RTTICodegenTest, CompactMethodTablesPreserveCollisions) {
  ASSERT_EXIT(
      {
        std::string code;
        for (int index = 0; index < 32; ++index) {
          auto suffix = std::to_string(index);
          code += "class TableRoot" + suffix +
                  ":\n"
                  "    def result(self): return 0\n"
                  "class TableBase" +
                  suffix + "(TableRoot" + suffix +
                  "):\n"
                  "    def result(self): return 1\n"
                  "class TableChild" +
                  suffix + "(TableBase" + suffix +
                  "):\n"
                  "    def result(self): return 2\n"
                  "@noinline\n"
                  "def dispatch" +
                  suffix + "(value: TableBase" + suffix +
                  "):\n"
                  "    return value.result()\n"
                  "print(dispatch" +
                  suffix + "(TableChild" + suffix +
                  "()))\n"
                  "@export\n"
                  "def descriptor" +
                  suffix +
                  "():\n"
                  "    return TypeInfo.cache(TableChild" +
                  suffix + ")\n";
          if (index % 2 == 1)
            code += "class TablePad" + suffix +
                    ": pass\n"
                    "_pad" +
                    suffix + " = TablePad" + suffix + "()\n";
        }
        auto compiler = compileAndOptimize(code);
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        size_t tables = 0;
        size_t collisions = 0;
        size_t offsetTables = 0;
        size_t offsetCollisions = 0;
        for (auto &global : module->globals()) {
          if (global.getName().ends_with(".offsets") && global.hasInitializer()) {
            auto name = global.getName().drop_back(8);
            auto *descriptor = module->getNamedGlobal(name);
            ASSERT_NE(descriptor, nullptr);
            auto *initializer = descriptor->getInitializer();
            auto count = llvm::cast<llvm::ConstantInt>(
                             initializer->getAggregateElement(runtime::MRO_COUNT))
                             ->getZExtValue();
            auto size =
                llvm::cast<llvm::ArrayType>(global.getValueType())->getNumElements();
            bool polymorphic =
                !llvm::cast<llvm::ConstantInt>(
                     initializer->getAggregateElement(runtime::POLYMORPHIC))
                     ->isZero();
            if (!polymorphic) {
              // Header-free classes do not pay for the owner index.
              EXPECT_EQ(size, count);
              continue;
            }
            auto *mro = module->getNamedGlobal((name + ".mro").str());
            ASSERT_NE(mro, nullptr);
            auto element = [&](uint64_t index) {
              return llvm::cast<llvm::ConstantInt>(
                         global.getInitializer()->getAggregateElement(unsigned(index)))
                  ->getZExtValue();
            };
            auto mask = element(count);
            auto capacity = mask + 1;
            EXPECT_EQ(capacity & mask, 0u);
            EXPECT_GE(capacity, 2 * count);
            EXPECT_LE(capacity, 4 * count);
            EXPECT_EQ(size, count + 1 + 2 * capacity);
            for (unsigned position = 0; position < count; ++position) {
              auto id = llvm::cast<llvm::ConstantInt>(
                            mro->getInitializer()->getAggregateElement(position))
                            ->getZExtValue();
              auto slot = runtime::methodHash(id) & mask;
              bool found = false;
              for (uint64_t probe = 0; probe < capacity; ++probe) {
                auto offset = element(count + 2 + 2 * slot);
                ASSERT_NE(offset, 0u);
                if (element(count + 1 + 2 * slot) == id) {
                  EXPECT_EQ(offset, element(position));
                  offsetCollisions += probe != 0;
                  found = true;
                  break;
                }
                slot = (slot + 1) & mask;
              }
              EXPECT_TRUE(found);
            }
            ++offsetTables;
            continue;
          }
          if (!global.getName().ends_with(".methods") || !global.hasInitializer())
            continue;
          auto *array = llvm::cast<llvm::ArrayType>(global.getValueType());
          auto capacity = array->getNumElements();
          EXPECT_EQ(capacity & (capacity - 1), 0u);
          size_t live = 0;
          for (unsigned position = 0; position < capacity; ++position) {
            auto *entry = global.getInitializer()->getAggregateElement(position);
            auto *id = llvm::cast<llvm::ConstantInt>(entry->getAggregateElement(0u));
            if (id->isZero())
              continue;
            ++live;
            auto expected = runtime::methodHash(id->getZExtValue()) & (capacity - 1);
            collisions += expected != position;
            while (expected != position) {
              auto *previous =
                  global.getInitializer()->getAggregateElement(unsigned(expected));
              EXPECT_FALSE(
                  llvm::cast<llvm::ConstantInt>(previous->getAggregateElement(0u))
                      ->isZero());
              expected = (expected + 1) & (capacity - 1);
            }
          }
          EXPECT_GE(capacity, 2 * live);
          EXPECT_LE(capacity, 4 * live);
          ++tables;
        }
        EXPECT_GE(tables, 32u);
        EXPECT_GT(collisions, 0u);
        EXPECT_GE(offsetTables, 32u);
        EXPECT_GT(offsetCollisions, 0u);
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST_F(GPUCodegenTest, FoldsNumpyArrayOrderChecks) {
  // Keep compiler state isolated, as in the source-file test harness.
  ASSERT_EXIT(
      {
        auto ptx = compileToPTX(R"(
import numpy as np

values = np.ones(16)
@par(gpu=True)
for i in range(len(values)):
    values[i] = np.exp(values[i])
)");

        EXPECT_NE(std::string::npos, ptx.find(".visible .entry"));
        EXPECT_NE(std::string::npos, ptx.find("__nv_exp"));
        EXPECT_EQ(std::string::npos, ptx.find("memcmp"));
        EXPECT_EQ(std::string::npos, ptx.find("_str_"));
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST_F(GPUCodegenTest, LowersRuntimeStringEquality) {
  ASSERT_EXIT(
      {
        auto ptx = compileToPTX(R"(
import gpu

@gpu.kernel
def compare(a, b, result):
    result[0] = a == b

result = [False]
compare('hello', 'world', result, grid=1, block=1)
)");

        EXPECT_NE(std::string::npos, ptx.find(".visible .entry"));
        // A device-side helper is fine; an external libc symbol is not.
        EXPECT_EQ(std::string::npos, ptx.find(") memcmp\n"));
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PreservesLinuxArm64UnwindFramePointers) {
  auto options = Options::getDefault("build/codon_test");
  Compiler compiler(*options);
  for (const auto &triple : {"aarch64-unknown-linux-gnu", "arm64-apple-darwin",
                             "x86_64-unknown-linux-gnu"}) {
    SCOPED_TRACE(triple);
    llvm::LLVMContext context;
    llvm::SMDiagnostic diagnostic;
    auto module = llvm::parseAssemblyString(R"(
declare void @may_throw()
define void @caller() {
  call void @may_throw()
  ret void
}
)",
                                            diagnostic, context);
    ASSERT_NE(nullptr, module);
    module->setTargetTriple(triple);

    llvm::LoopAnalysisManager loops;
    llvm::FunctionAnalysisManager functions;
    llvm::CGSCCAnalysisManager callGraph;
    llvm::ModuleAnalysisManager modules;
    llvm::PassBuilder builder;
    builder.registerModuleAnalyses(modules);
    builder.registerCGSCCAnalyses(callGraph);
    builder.registerFunctionAnalyses(functions);
    builder.registerLoopAnalyses(loops);
    builder.crossRegisterProxies(loops, functions, callGraph, modules);
    ir::addNativeLLVMPasses(&builder);
    auto pipeline = builder.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O1);
    pipeline.run(*module, modules);

    auto *caller = module->getFunction("caller");
    ASSERT_NE(nullptr, caller);
    EXPECT_EQ(llvm::StringRef(triple) == "aarch64-unknown-linux-gnu" ? "non-leaf"
                                                                     : "none",
              caller->getFnAttribute("frame-pointer").getValueAsString().str());
  }
}

TEST(LLVMOptimizationTest, RemovesUnusedStandardStreamInitialization) {
  auto compiler = compileAndOptimize("print(\"hello world\")\n");
  auto *module = compiler->getLLVMVisitor()->getModule();

  EXPECT_EQ(nullptr, module->getFunction("seq_alloc"));
  EXPECT_EQ(nullptr, module->getFunction("seq_alloc_atomic"));
  EXPECT_EQ(nullptr, module->getFunction("seq_env"));
  EXPECT_EQ(nullptr, module->getFunction("seq_stdin"));
  EXPECT_EQ(nullptr, module->getFunction("seq_stderr"));
  EXPECT_NE(nullptr, module->getFunction("seq_stdout"));

  unsigned definitions = 0;
  for (const auto &function : *module) {
    EXPECT_FALSE(function.getName().contains("std.internal.format"));
    EXPECT_FALSE(function.getName().contains("std.internal.types.str"));
    definitions += !function.isDeclaration();
  }
  EXPECT_EQ(1, definitions);
}

TEST(LLVMOptimizationTest, ElidesSafeGeneratorAndZipIteration) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
def generator_values(data: Ptr[int], count: int):
  index = 0
  while index < count:
    yield data[index]
    index += 1

@export
def consume_generator(data: Ptr[int], count: int) -> int:
  total = 0
  for value in generator_values(data, count):
    total += value
  return total

@export
def consume_zip(data: Ptr[int], count: int) -> int:
  total = 0
  for left, right in zip(generator_values(data, count), generator_values(data, count)):
    total += left + right
  return total

@export
def consume_aliased_zip(data: Ptr[int], count: int) -> int:
  total = 0
  items = generator_values(data, count)
  for left, right in zip(items, items):
    total += left + right
  return total

def range_values(data: Ptr[int], count: int):
  for index in range(count):
    yield data[index]

def delegated_values(data: Ptr[int], count: int):
  yield from range_values(data, count)
  yield from range_values(data + 1, count)

@export
def consume_delegated(data: Ptr[int], count: int) -> int:
  total = 0
  for value in delegated_values(data, count):
    total += value
  return total

@export
def consume_nested_zip(data: Ptr[int], count: int) -> int:
  total = 0
  inner = zip(range_values(data, count), range_values(data + 1, count))
  for pair, third in zip(inner, range_values(data + 2, count)):
    total += pair[0] * pair[1] + third
  return total

@export
def escaping_generator(data: Ptr[int], count: int):
  return generator_values(data, count)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (const auto &name :
             {"consume_generator", "consume_zip", "consume_aliased_zip",
              "consume_delegated", "consume_nested_zip"}) {
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                auto *callee = call->getCalledFunction();
                EXPECT_TRUE(callee && callee->isIntrinsic() &&
                            !callee->getName().starts_with("llvm.coro."))
                    << "generator iteration retained a call in " << name;
              }
            }
          }
        }
        for (const auto *name : {"consume_delegated", "consume_nested_zip"}) {
          SCOPED_TRACE(name);
          bool vectorized = false;
          for (auto &block : *module->getFunction(name))
            for (auto &instruction : block)
              vectorized |= llvm::isa<llvm::BinaryOperator>(instruction) &&
                            instruction.getType()->isVectorTy();
          EXPECT_TRUE(vectorized);
        }
        auto *escaping = module->getFunction("escaping_generator");
        ASSERT_NE(nullptr, escaping);
        bool allocates = false;
        for (auto &block : *escaping) {
          for (auto &instruction : block) {
            if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
              auto *callee = call->getCalledFunction();
              allocates |= callee && callee->getName() == "seq_alloc";
            }
          }
        }
        EXPECT_TRUE(allocates);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ElidesChainedAndSlicedGenerators) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
from itertools import chain, islice

def slice_values(data: Ptr[int], count: int):
  for index in range(count):
    yield data[index]

@export
def chained_sum(data: Ptr[int], count: int) -> int:
  return sum(chain(slice_values(data, count), slice_values(data + 1, count)))

@export
def chained_loop(data: Ptr[int], count: int) -> int:
  total = 0
  for value in chain(slice_values(data, count), slice_values(data + 1, count)):
    total += value
  return total

@export
def prefix_sum(data: Ptr[int], count: int) -> int:
  return sum(islice(slice_values(data, count), max(count // 2, 0)))

@export
def prefix_loop(data: Ptr[int], count: int) -> int:
  total = 0
  for value in islice(slice_values(data, count), max(count // 2, 0)):
    total += value
  return total

@export
def prefix_manual(data: Ptr[int], count: int) -> int:
  total = 0
  for index in range(max(count // 2, 0)):
    total += data[index]
  return total

@export
def strided_sum(data: Ptr[int], count: int) -> int:
  return sum(islice(slice_values(data, count), 1, max(count, 0), 2))

@export
def strided_loop(data: Ptr[int], count: int) -> int:
  total = 0
  for value in islice(slice_values(data, count), 1, max(count, 0), 2):
    total += value
  return total

@export
def sliced_chain_loop(data: Ptr[int], count: int) -> int:
  total = 0
  items = chain(slice_values(data, count), slice_values(data + 1, count))
  for value in islice(items, 1, max(count, 0)):
    total += value
  return total
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto *name : {"chained_sum", "chained_loop", "prefix_sum", "prefix_loop",
                           "strided_sum", "strided_loop", "sliced_chain_loop"}) {
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          for (auto &block : *function)
            for (auto &instruction : block) {
              EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(instruction));
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                auto *callee = call->getCalledFunction();
                EXPECT_TRUE(callee && callee->isIntrinsic() &&
                            !callee->getName().starts_with("llvm.coro."))
                    << (callee ? callee->getName().str() : "indirect call");
              }
            }
        }
        auto vectorAccumulators = [](llvm::Function *function) {
          unsigned maximum = 0;
          for (auto &block : *function) {
            unsigned count = 0;
            for (auto &instruction : block)
              count += llvm::isa<llvm::PHINode>(instruction) &&
                       instruction.getType()->isVectorTy();
            maximum = std::max(maximum, count);
          }
          return maximum;
        };
        auto expected = vectorAccumulators(module->getFunction("prefix_manual"));
        EXPECT_GT(expected, 0u);
        EXPECT_EQ(expected, vectorAccumulators(module->getFunction("prefix_sum")));
        EXPECT_EQ(expected, vectorAccumulators(module->getFunction("prefix_loop")));
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PreservesUserUnrollMetadata) {
  // Without our ownership marker, the disable hint and unrelated metadata must
  // survive cleanup. Volatile loads keep the control loop from disappearing.
  ASSERT_EXIT(
      {
        auto result = compileAndOptimizeIR(R"(
define i64 @user_unroll_guard(ptr %data, i64 %count) {
entry:
  br label %loop

loop:
  %index = phi i64 [ 0, %entry ], [ %next, %loop ]
  %total = phi i64 [ 0, %entry ], [ %updated, %loop ]
  %address = getelementptr i64, ptr %data, i64 %index
  %value = load volatile i64, ptr %address
  %updated = add i64 %total, %value
  %next = add i64 %index, 1
  %again = icmp ult i64 %next, %count
  br i1 %again, label %loop, label %exit, !llvm.loop !0

exit:
  ret i64 %updated
}

!0 = distinct !{!0, !1, !2}
!1 = !{!"llvm.loop.unroll.disable"}
!2 = !{!"codon.test.preserve"}
)");
        ASSERT_NE(nullptr, result.module);
        auto *function = result.module->getFunction("user_unroll_guard");
        ASSERT_NE(nullptr, function);
        llvm::DominatorTree dominators(*function);
        llvm::LoopInfo loops(dominators);
        ASSERT_FALSE(loops.empty());
        auto *identifier = (*loops.begin())->getLoopID();
        ASSERT_NE(nullptr, identifier);
        bool disabled = false;
        bool preserved = false;
        for (unsigned index = 1; index < identifier->getNumOperands(); ++index) {
          auto *node = llvm::dyn_cast<llvm::MDNode>(identifier->getOperand(index));
          if (!node || !node->getNumOperands())
            continue;
          auto *name = llvm::dyn_cast<llvm::MDString>(node->getOperand(0));
          if (!name)
            continue;
          disabled |= name->getString() == "llvm.loop.unroll.disable";
          preserved |= name->getString() == "codon.test.preserve";
        }
        EXPECT_TRUE(disabled);
        EXPECT_TRUE(preserved);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, FoldsFilteredGeneratorsWithoutPrematureUnrolling) {
  // The LLVM fix must fold the reducer independently of CIR producer/consumer fusion.
  for (bool disableFusion : {false, true}) {
    SCOPED_TRACE(disableFusion);
    ASSERT_EXIT(
        {
          std::vector<std::string> disabled;
          if (disableFusion)
            disabled.push_back("core-pythonic-generator-loop-fusion");
          std::string code = R"(
@export
def filtered_start() -> int:
  return sum(filter(lambda value: value % 2 == 0,
                    (index for index in range(25))), 7)

@export
def filtered_reject() -> int:
  return sum(filter(lambda value: value < 0,
                    (index for index in range(25))))

@export
def unfiltered() -> int:
  return sum(index for index in range(25))

@export
def consumed() -> int:
  total = 0
  for value in filter(lambda value: value % 2 == 0,
                      (index for index in range(25))):
    total += value
  return total

@export
def ordinary(data: Ptr[int]) -> int:
  total = 0
  for index in range(4):
    total += data[index]
  return total

def yielding(data: Ptr[int]):
  for value in range(25):
    total = 0
    for index in range(4):
      total += data[index]
    yield total + value

@export
def escaping(data: Ptr[int]):
  return yielding(data)
)";
          for (int count : {0, 1, 2, 24, 25, 26, 64})
            code += "\n@export\ndef filtered_" + std::to_string(count) +
                    "() -> int:\n"
                    "  return sum(filter(lambda value: value % 2 == 0, "
                    "(index for index in range(" +
                    std::to_string(count) + "))))\n";
          auto compiler = compileAndOptimize(code, disabled);
          auto *module = compiler->getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          std::string ir;
          llvm::raw_string_ostream output(ir);
          module->print(output, nullptr);
          // The unfused direct consumer exercises metadata left on non-loop branches.
          EXPECT_EQ(ir.find("codon.coro.unroll"), std::string::npos);
          auto expectConstant = [&](const std::string &name, int64_t expected) {
            auto *function = module->getFunction(name);
            ASSERT_NE(nullptr, function);
            ASSERT_EQ(function->size(), 1u) << name;
            ASSERT_EQ(function->front().size(), 1u) << name;
            auto *result =
                llvm::dyn_cast<llvm::ReturnInst>(function->front().getTerminator());
            ASSERT_NE(nullptr, result);
            auto *value = llvm::dyn_cast<llvm::ConstantInt>(result->getReturnValue());
            ASSERT_NE(nullptr, value) << name;
            EXPECT_EQ(value->getSExtValue(), expected) << name;
          };
          for (int count : {0, 1, 2, 24, 25, 26, 64}) {
            int64_t expected = 0;
            for (int index = 0; index < count; index += 2)
              expected += index;
            expectConstant("filtered_" + std::to_string(count), expected);
          }
          expectConstant("filtered_start", 163);
          expectConstant("filtered_reject", 0);
          expectConstant("unfiltered", 300);
          if (!disableFusion)
            expectConstant("consumed", 156);
          // Guard against accidentally disabling ordinary unrolling globally or
          // throughout an entire coroutine function instead of just yielding loops.
          auto *ordinary = module->getFunction("ordinary");
          ASSERT_NE(nullptr, ordinary);
          llvm::DominatorTree dominators(*ordinary);
          llvm::LoopInfo loops(dominators);
          EXPECT_TRUE(loops.empty());
          bool sawResume = false;
          for (auto &function : *module) {
            if (!function.getName().contains("yielding") ||
                !function.getName().ends_with(".resume"))
              continue;
            sawResume = true;
            llvm::DominatorTree resumeDominators(function);
            llvm::LoopInfo resumeLoops(resumeDominators);
            EXPECT_TRUE(resumeLoops.empty());
          }
          EXPECT_TRUE(sawResume);
          std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
        },
        testing::ExitedWithCode(EXIT_SUCCESS), "");
  }
}

TEST(LLVMOptimizationTest, FusesNestedGeneratorsIntoHandwrittenLoopStructure) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
def fusion_values(data: Ptr[int], count: int):
  for index in range(count):
    yield data[index]

def fusion_positive(items):
  for value in items:
    if value > 0:
      yield value

def fusion_triple(items):
  for value in items:
    yield value * 3

@export
def fusion_handwritten(data: Ptr[int], count: int) -> int:
  total = 0
  for index in range(count):
    value = data[index]
    if value > 0:
      total += value * 3
  return total

@export
def fusion_builtins(data: Ptr[int], count: int) -> int:
  total = 0
  for value in map(lambda value: value * 3,
                   filter(lambda value: value > 0, fusion_values(data, count))):
    total += value
  return total

@export
def fusion_nested(data: Ptr[int], count: int) -> int:
  total = 0
  for value in fusion_triple(fusion_positive(fusion_values(data, count))):
    total += value
  return total

@export
def fusion_expression(data: Ptr[int], count: int) -> int:
  total = 0
  for value in (value * 3 for value in fusion_values(data, count) if value > 0):
    total += value
  return total

@export
def fusion_deep(data: Ptr[int], count: int) -> int:
  total = 0
  for value in fusion_triple(fusion_positive(fusion_positive(
                 fusion_positive(fusion_values(data, count))))):
    total += value
  return total

def fusion_frame_local(value: int):
  local = value
  yield __ptr__(local)

@export
def fusion_frame_address(value: int) -> Ptr[int]:
  for address in fusion_frame_local(value):
    return address
  return Ptr[int]()
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto structure = [](llvm::Function *function) {
          std::vector<std::vector<unsigned>> result;
          llvm::DominatorTree dominators(*function);
          llvm::LoopInfo loops(dominators);
          for (auto &block : *function) {
            EXPECT_LE(loops.getLoopDepth(&block), 1u);
            std::vector<unsigned> signature;
            signature.push_back(loops.getLoopDepth(&block));
            for (auto &instruction : block) {
              signature.push_back(instruction.getOpcode());
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                auto *callee = call->getCalledFunction();
                EXPECT_TRUE(callee && callee->isIntrinsic() &&
                            !callee->getName().starts_with("llvm.coro."));
              }
              EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(instruction));
            }
            for (auto *successor : llvm::successors(&block))
              signature.push_back(
                  std::distance(function->begin(), successor->getIterator()));
            result.push_back(std::move(signature));
          }
          return result;
        };
        auto expected = structure(module->getFunction("fusion_handwritten"));
        for (auto *name :
             {"fusion_builtins", "fusion_nested", "fusion_expression", "fusion_deep"}) {
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          EXPECT_EQ(expected, structure(function));
        }
        bool retainsFrame = false;
        for (auto *value : *compiler->getModule()) {
          auto *function = ir::cast<ir::BodiedFunc>(value);
          if (!function || function->getUnmangledName() != "fusion_frame_address")
            continue;
          std::vector<ir::Value *> pending{function->getBody()};
          while (!pending.empty()) {
            auto *node = pending.back();
            pending.pop_back();
            retainsFrame |= ir::isA<ir::ForFlow>(node);
            auto children = node->getUsedValues();
            pending.insert(pending.end(), children.begin(), children.end());
          }
        }
        EXPECT_TRUE(retainsFrame);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, MergesEquivalentGuardedPointerStates) {
  for (bool sameInitial : {true, false}) {
    for (bool nullEdge : {true, false}) {
      SCOPED_TRACE(sameInitial);
      SCOPED_TRACE(nullEdge);
      std::string code = R"(
declare ptr @advance(ptr)
define i1 @test(ptr %initial, ptr %other, i64 %count) {
entry:
  br label %header
header:
  %left = phi ptr [ %initial, %entry ], [ %left.next, %latch ]
  %right = phi ptr [ INITIAL, %entry ], [ %right.next, %latch ]
  %index = phi i64 [ 0, %entry ], [ %next, %latch ]
  %finished = icmp eq i64 %index, %count
  br i1 %finished, label %exit, label %pull
pull:
  %done = icmp PREDICATE ptr %right, null
  br i1 %done, label %latch, label %resume
resume:
  %value = call ptr @advance(ptr %left)
  br label %latch
latch:
  %left.next = phi ptr [ %left, %pull ], [ %value, %resume ]
  %right.next = phi ptr [ null, %pull ], [ %value, %resume ]
  %next = add i64 %index, 1
  br label %header
exit:
  %equal = icmp eq ptr %left, %right
  ret i1 %equal
}
)";
      code.replace(code.find("INITIAL"), 7, sameInitial ? "%initial" : "%other");
      code.replace(code.find("PREDICATE"), 9, nullEdge ? "eq" : "ne");
      auto optimized = compileAndOptimizeIR(code);
      ASSERT_NE(nullptr, optimized.module);
      auto *function = optimized.module->getFunction("test");
      ASSERT_NE(nullptr, function);
      bool alwaysEqual = true;
      bool returns = false;
      for (auto &block : *function) {
        if (auto *result = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())) {
          auto *constant = llvm::dyn_cast<llvm::ConstantInt>(result->getReturnValue());
          alwaysEqual &= constant && constant->isOne();
          returns = true;
        }
      }
      EXPECT_TRUE(returns);
      EXPECT_EQ(sameInitial && nullEdge, alwaysEqual);
    }
  }
}

TEST(LLVMOptimizationTest, RespectsResumeNoInlineAttributes) {
  for (bool calleeNoInline : {false, true}) {
    for (bool callNoInline : {false, true}) {
      SCOPED_TRACE("callee noinline: " + std::to_string(calleeNoInline));
      SCOPED_TRACE("call noinline: " + std::to_string(callNoInline));
      std::string code = "define internal void @values.resume(ptr nocapture %frame) "
                         "\"codon.generator\" " +
                         std::string(calleeNoInline ? "noinline" : "") + R"( {
entry:
  %value = load i64, ptr %frame
  %updated = add i64 %value, 1
  store i64 %updated, ptr %frame
  ret void
}

define i64 @test(i64 %initial) {
entry:
  %frame = alloca i64
  store i64 %initial, ptr %frame
  call void @values.resume(ptr %frame))" +
                         (callNoInline ? " noinline" : "") + R"(
  %result = load i64, ptr %frame
  ret i64 %result
}
)";
      auto optimized = compileAndOptimizeIR(code);
      ASSERT_NE(nullptr, optimized.module);
      auto *function = optimized.module->getFunction("test");
      ASSERT_NE(nullptr, function);
      bool hasResumeCall = false;
      for (auto &block : *function) {
        for (auto &instruction : block) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
          auto *callee = call ? call->getCalledFunction() : nullptr;
          hasResumeCall |= callee && callee->getName().starts_with("values.resume");
        }
      }
      EXPECT_EQ(calleeNoInline || callNoInline, hasResumeCall);
    }
  }
}

TEST(LLVMOptimizationTest, ElidesRepeatedGeneratorPulls) {
  ASSERT_EXIT(
      {
        std::string code = R"(
def values(data: Ptr[int], count: int):
  for index in range(count):
    yield data[index]

@export
def return_generator(data: Ptr[int], count: int):
  return values(data, count)

@export
def store_generator(data: Ptr[int], count: int, output: Ptr[Generator[int]]):
  output[0] = values(data, count)
)";
        for (int pulls : {16, 32, 64}) {
          code += "\n@export\ndef pull_" + std::to_string(pulls) +
                  "(data: Ptr[int], count: int) -> int:\n"
                  "  items = values(data, count)\n  total = 0\n";
          for (int index = 0; index < pulls; ++index)
            code += "  total += next(items, -1)\n";
          code += "  return total\n";
        }
        auto compiler = compileAndOptimize(code);
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (int pulls : {16, 32, 64}) {
          auto name = "pull_" + std::to_string(pulls);
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          for (auto &block : *function) {
            for (auto &instruction : block) {
              EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(instruction));
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                auto *callee = call->getCalledFunction();
                EXPECT_TRUE(callee && callee->isIntrinsic() &&
                            !callee->getName().starts_with("llvm.coro."))
                    << (callee ? callee->getName().str() : "indirect call");
              }
            }
          }
        }
        for (const auto *name : {"return_generator", "store_generator"}) {
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          bool allocates = false;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                auto *callee = call->getCalledFunction();
                allocates |= callee && callee->getName() == "seq_alloc";
              }
            }
          }
          EXPECT_TRUE(allocates);
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, RequiresKnownNumpyOwnership) {
  using ir::transform::numpy::hasOwnedResult;
  using ir::transform::numpy::NumPyExpr;
  using ir::transform::numpy::NumPyType;
  auto owns = [](NumPyExpr::Op op, bool array = true) {
    NumPyType type(array ? NumPyType::NP_TYPE_ARR_F64 : NumPyType::NP_TYPE_F64,
                   array ? 1 : 0);
    NumPyExpr expression(type, nullptr, op, std::make_unique<NumPyExpr>(type, nullptr));
    return hasOwnedResult(expression);
  };
  for (auto op : {NumPyExpr::NP_OP_NEG, NumPyExpr::NP_OP_ADD, NumPyExpr::NP_OP_EXP,
                  NumPyExpr::NP_OP_MATMUL, NumPyExpr::NP_OP_ZEROS_LIKE,
                  NumPyExpr::NP_OP_ONES_LIKE, NumPyExpr::NP_OP_ROLL,
                  NumPyExpr::NP_OP_SUM, NumPyExpr::NP_OP_PROD, NumPyExpr::NP_OP_ANY,
                  NumPyExpr::NP_OP_ALL, NumPyExpr::NP_OP_AMIN, NumPyExpr::NP_OP_AMAX}) {
    EXPECT_TRUE(owns(op));
    EXPECT_FALSE(owns(op, false));
  }
  for (auto op : {NumPyExpr::NP_OP_NONE, NumPyExpr::NP_OP_POS, NumPyExpr::NP_OP_CONJ,
                  NumPyExpr::NP_OP_TRANSPOSE, NumPyExpr::NP_OP_CAST,
                  static_cast<NumPyExpr::Op>(NumPyExpr::NP_OP_AMAX + 1)})
    EXPECT_FALSE(owns(op));
  NumPyExpr leaf(NumPyType(NumPyType::NP_TYPE_ARR_F64, 1), nullptr);
  EXPECT_FALSE(hasOwnedResult(leaf));
}

TEST(LLVMOptimizationTest, ConstructsLiteralArraysWithOneAllocation) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def literal_square(x: int):
    return np.array([[x, 2], [3, 4]])

@export
def literal_rectangle(x: int):
    return np.array([[1, 2, 3], [4, 5, x]])

@export
def literal_column(x: int):
    return np.array([[x], [x + 1], [x + 2]])
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        for (auto name : {"literal_square", "literal_rectangle", "literal_column"}) {
          SCOPED_TRACE(name);
          auto *func = module->getFunction(name);
          ASSERT_NE(func, nullptr);
          int allocations = 0;
          for (auto &inst : llvm::instructions(func)) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if (!call)
              continue;
            auto *callee = call->getCalledFunction();
            ASSERT_NE(callee, nullptr);
            if (callee->isIntrinsic())
              continue;
            EXPECT_EQ(callee->getName(), "seq_alloc_atomic");
            ++allocations;
          }
          EXPECT_EQ(allocations, 1);
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, FusesSingleAxisNumpyRolls) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def fused_roll(values: np.ndarray[float, 1], shift: int):
    return np.roll(values, shift, 0) + 2.0 * np.roll(values, -shift, 0) + values

@export
def forwarded_roll(values: np.ndarray[float, 1], shift: int):
    rolled = np.roll(values, shift, 0)
    return rolled + values + shift
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        for (auto name : {"fused_roll", "forwarded_roll"}) {
          SCOPED_TRACE(name);
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          llvm::DominatorTree dominators(*function);
          llvm::LoopInfo loops(dominators);
          int allocations = 0;
          int vectorLoads = 0;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                if (auto *callee = call->getCalledFunction()) {
                  allocations += callee->getName() == "seq_alloc_atomic";
                  EXPECT_FALSE(callee->getName().contains("std.numpy.routines.roll"));
                }
              }
              if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
                vectorLoads += load->getType()->isVectorTy();
              if (auto *elementLoop = loops.getLoopFor(&block);
                  elementLoop && elementLoop->isInnermost()) {
                if (instruction.getOpcode() == llvm::Instruction::SDiv ||
                    instruction.getOpcode() == llvm::Instruction::UDiv ||
                    instruction.getOpcode() == llvm::Instruction::SRem ||
                    instruction.getOpcode() == llvm::Instruction::URem)
                  llvm::errs()
                      << name << ": division/remainder in element loop: " << instruction
                      << '\n';
                EXPECT_NE(instruction.getOpcode(), llvm::Instruction::SDiv);
                EXPECT_NE(instruction.getOpcode(), llvm::Instruction::UDiv);
                EXPECT_NE(instruction.getOpcode(), llvm::Instruction::SRem);
                EXPECT_NE(instruction.getOpcode(), llvm::Instruction::URem);
              }
            }
          }
          EXPECT_EQ(allocations, 1);
          EXPECT_GT(vectorLoads, 0);
          if (HasFailure())
            llvm::errs() << name << ": allocations=" << allocations
                         << ", vector loads=" << vectorLoads << '\n';
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, FusesMultiAxisNumpyRolls) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def fused_laplacian(values: np.ndarray[float, 3]):
    return (np.roll(values, 1, 0) + np.roll(values, -1, 0) +
            np.roll(values, 1, 1) + np.roll(values, -1, 1) +
            np.roll(values, 1, 2) + np.roll(values, -1, 2) - 6.0 * values)

@export
def fused_roll_energy(values: np.ndarray[float, 3]):
    return np.mean((np.roll(values, -1, 0) - values) ** 2 +
                   (np.roll(values, -1, 1) - values) ** 2 +
                   (np.roll(values, -1, 2) - values) ** 2)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto name : {"fused_laplacian", "fused_roll_energy"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          int allocations = 0;
          int vectorLoads = 0;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                if (auto *callee = call->getCalledFunction()) {
                  allocations += callee->getName() == "seq_alloc_atomic";
                  EXPECT_FALSE(callee->getName().contains("std.numpy.routines.roll"));
                }
              }
              if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction))
                vectorLoads += load->getType()->isVectorTy();
            }
          }
          EXPECT_EQ(allocations, 1) << name;
          EXPECT_GT(vectorLoads, 0) << name;
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ReleasesNumpyUpdateTemporaries) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def release_update(values: np.ndarray[float, 1]):
    values += 2.0 * values[::-1]
    return values

@export
def release_fused_update(values: np.ndarray[float, 1]):
  values[:] = values * values + 1.0

@export
def release_named_update(values: np.ndarray[float, 1]):
  temporary = values * 2.0
  values[:] = temporary
  values[:] = temporary

@export
def retain_view(values: np.ndarray[float, 1]):
    temporary = values * 2.0
    view = temporary[::-1]
    values[:] = temporary
    return view

@noinline
def keep_array(values):
    return values

@export
def retain_unknown(values: np.ndarray[float, 1]):
    temporary = values * 2.0
    alias = keep_array(temporary)
    values[:] = temporary
    return alias

@export
def retain_borrowed(values: np.ndarray[float, 1]):
    temporary = values.astype(float, copy=False)
    values[:] = temporary
    return temporary

@export
def retain_loop_carried(values: np.ndarray[float, 1], count: int):
    temporary = values * 2.0
    for iteration in range(count):
        values[:] = temporary
        temporary = values * 3.0
    return temporary

@export
def retain_container(values: np.ndarray[float, 1]):
    temporary = values * 2.0
    saved = [temporary]
    values[:] = temporary
    return saved

@export
def retain_inplace_result(values: np.ndarray[float, 1]):
    temporary = values * 2.0
    alias = temporary.__iadd__(values)
    return alias

@export
def retain_pointer(values: np.ndarray[float, 1]):
  temporary = values * 2.0
  pointer = temporary.data
  values[:] = temporary
  return pointer

@export
def retain_branch(values: np.ndarray[float, 1], condition: bool):
  temporary = values * 2.0
  if condition:
    values[:] = temporary
  return temporary

@export
def release_loop_update(values: np.ndarray[float, 1], count: int):
  for iteration in range(count):
    temporary = values * values + 1.0
    values[:] = temporary
    values[:] = temporary

@export
def release_reassigned_update(values: np.ndarray[float, 1]):
  temporary = values * 2.0
  values[:] = temporary
  temporary = temporary * 3.0
  values[:] = temporary

@export
def retain_conjugate(values: np.ndarray[float, 1]):
    temporary = np.conj(values)
    values[:] = temporary
    return temporary

@export
def retain_transferred(values: np.ndarray[float, 1]):
    temporary = np.exp(values)
    total = temporary.sum()
    return temporary / total

@export
def release_masked_update(values: np.ndarray[complex, 1], mask: np.ndarray[bool, 1]):
  values[mask] = values[mask] ** 2 + values[mask]

@export
def release_gather(values: np.ndarray[float, 1], mask: np.ndarray[bool, 1], output: np.ndarray[float, 1]):
  temporary = values[mask]
  output[:] = temporary

@export
def retain_gather_view(values: np.ndarray[float, 1], mask: np.ndarray[bool, 1], output: np.ndarray[float, 1]):
  temporary = values[mask]
  view = temporary[:]
  output[:] = temporary
  return view

@export
def replace_filtered(values: np.ndarray[float, 1], count: int):
  for iteration in range(count):
    if not len(values):
      break
    np.ones(values.shape)
    np.multiply(values, 1., values)
    mask = values > iteration
    np.logical_not(mask, mask)
    np.logical_not(mask, mask)
    values = values[mask]
  return values

@export
def retain_filtered_alias(values: np.ndarray[float, 1], count: int):
  saved = []
  for iteration in range(count):
    saved.append(values[:])
    values = values[values > iteration]
  return saved

@export
def replace_filtered_pair(left: np.ndarray[float, 1], right: np.ndarray[float, 1], mask: np.ndarray[bool, 1], count: int):
  for iteration in range(count):
    left, right = left[mask], right[mask]
  return left, right

@export
def retain_filtered_tuple(values: np.ndarray[float, 1], mask: np.ndarray[bool, 1], count: int):
  saved = []
  for iteration in range(count):
    pair = values[mask], values[mask]
    values = pair[0]
    saved.append(pair)
  return saved
)");
        auto countReleases = [&](llvm::StringRef name) {
          int releases = 0;
          for (auto &function : *compiler->getLLVMVisitor()->getModule()) {
            if (!function.getName().contains(name))
              continue;
            for (auto &block : function) {
              for (auto &instruction : block) {
                auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                auto *callee = call ? call->getCalledFunction() : nullptr;
                if (callee && callee->getName() == "seq_free")
                  ++releases;
              }
            }
          }
          return releases;
        };
        EXPECT_EQ(countReleases("release_update"), 1);
        EXPECT_EQ(countReleases("release_fused_update"), 1);
        EXPECT_EQ(countReleases("release_named_update"), 1);
        EXPECT_EQ(countReleases("retain_view"), 0);
        EXPECT_EQ(countReleases("retain_unknown"), 0);
        EXPECT_EQ(countReleases("retain_borrowed"), 0);
        EXPECT_GE(countReleases("retain_loop_carried"), 1);
        EXPECT_EQ(countReleases("retain_container"), 0);
        EXPECT_EQ(countReleases("retain_inplace_result"), 0);
        EXPECT_EQ(countReleases("retain_pointer"), 0);
        EXPECT_EQ(countReleases("retain_branch"), 0);
        EXPECT_GE(countReleases("release_loop_update"), 1);
        EXPECT_EQ(countReleases("release_reassigned_update"), 2);
        EXPECT_EQ(countReleases("retain_conjugate"), 0);
        EXPECT_EQ(countReleases("retain_transferred"), 0);
        EXPECT_GE(countReleases("release_masked_update"), 2);
        EXPECT_EQ(countReleases("release_gather"), 1);
        EXPECT_EQ(countReleases("retain_gather_view"), 0);
        EXPECT_GE(countReleases("replace_filtered"), 1);
        EXPECT_EQ(countReleases("retain_filtered_alias"), 0);
        if (countReleases("replace_filtered_pair") < 2)
          llvm::errs() << "Filtered pair releases: "
                       << countReleases("replace_filtered_pair") << '\n';
        EXPECT_GE(countReleases("replace_filtered_pair"), 2);
        EXPECT_EQ(countReleases("retain_filtered_tuple"), 0);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ThresholdsNumpyReplacementCleanup) {
  for (unsigned threshold : {512u, 0u, 1024u}) {
    SCOPED_TRACE(threshold);
    ASSERT_EXIT(
        {
          if (threshold != 512) {
            auto *option = llvm::cl::getRegisteredOptions().lookup("npfree-threshold");
            ASSERT_NE(nullptr, option);
            ASSERT_FALSE(option->addOccurrence(0, "npfree-threshold",
                                               std::to_string(threshold)));
          }
          auto compiler = compileAndOptimize(R"(
import numpy as np
from numpy.fusion import _free, _free_replacement

@export
def below_threshold(data: Ptr[byte]):
    _free_replacement(np.ndarray[np.uint8, 1]((511,), data), 512)

@export
def at_threshold(data: Ptr[byte]):
    _free_replacement(np.ndarray[np.uint8, 1]((512,), data), 512)

@export
def above_threshold(data: Ptr[byte]):
    _free_replacement(np.ndarray[np.uint8, 1]((513,), data), 512)

@export
def matrix_at_threshold(data: Ptr[float]):
    _free_replacement(np.ndarray[float, 2]((8, 8), data), 512)

@export
def ordinary_small_free(data: Ptr[byte]):
    _free(np.ndarray[np.uint8, 1]((511,), data))

@export
def replace_small(data: Ptr[float], count: int):
  values = np.ndarray[float, 1]((63,), data)
  for iteration in range(count):
    temporary = values * values + 1.0
    values[:] = temporary
    values[:] = temporary

@export
def replace_large(data: Ptr[float], count: int):
  values = np.ndarray[float, 1]((64,), data)
  for iteration in range(count):
    temporary = values * values + 1.0
    values[:] = temporary
    values[:] = temporary
)");
          auto *module = compiler->getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          for (auto name : {"below_threshold", "at_threshold", "above_threshold",
                            "matrix_at_threshold", "ordinary_small_free",
                            "replace_small", "replace_large"}) {
            auto *function = module->getFunction(name);
            ASSERT_NE(nullptr, function);
            unsigned releases = 0;
            for (auto &block : *function) {
              for (auto &instruction : block) {
                auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                auto *callee = call ? call->getCalledFunction() : nullptr;
                if (!callee)
                  continue;
                EXPECT_FALSE(callee->getName().contains("_free_replacement"));
                releases += callee->getName() == "seq_free";
              }
            }
            unsigned expected = llvm::StringRef(name) != "below_threshold";
            if (llvm::StringRef(name) == "replace_small")
              expected = threshold <= 63 * sizeof(double);
            else if (llvm::StringRef(name) == "replace_large")
              expected = threshold <= 64 * sizeof(double);
            bool validReleases =
                llvm::StringRef(name).starts_with("replace_") && expected
                    ? releases >= expected
                    : releases == expected;
            if (!validReleases)
              llvm::errs() << name << ": releases=" << releases
                           << ", expected=" << expected << '\n'
                           << *function;
            EXPECT_TRUE(validReleases) << name;
          }
          std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
        },
        testing::ExitedWithCode(EXIT_SUCCESS), "");
  }
}

TEST(LLVMOptimizationTest, UnpackingDoesNotAllocateTemporaryContainers) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
@export
def unpack_pair(values: Tuple[int, int]):
    left, right = values
    return left + right

@export
def unpack_list(values: list[int]):
    if len(values) != 2:
        return 0
    left, right = values
    return left + right

def pair_values(left: int, right: int):
    yield left
    yield right

@export
def unpack_generator(left: int, right: int):
    first, second = pair_values(left, right)
    return first + second

@export
def unpack_star(values: list[int]):
    if len(values) < 2:
        return values
    first, *middle, last = values
    return middle

@export
def unpack_generated_star(first: int, second: int):
  head, *middle, tail = (value for value in (first, second, first, second))
  return middle

@export
def slice_middle(values: list[int]):
    if len(values) < 2:
        return values
    return values[1:-1]
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        auto allocations = [&](const char *name) {
          auto *function = module->getFunction(name);
          EXPECT_NE(nullptr, function);
          unsigned count = 0;
          std::unordered_set<llvm::Function *> visited;
          std::function<void(llvm::Function *)> inspect = [&](llvm::Function *callee) {
            if (!callee || !visited.insert(callee).second)
              return;
            std::unordered_set<llvm::BasicBlock *> returning;
            std::vector<llvm::BasicBlock *> pending;
            for (auto &block : *callee)
              if (llvm::isa<llvm::ReturnInst>(block.getTerminator()))
                pending.push_back(&block);
            while (!pending.empty()) {
              auto *block = pending.back();
              pending.pop_back();
              if (returning.insert(block).second)
                for (auto *predecessor : llvm::predecessors(block))
                  pending.push_back(predecessor);
            }
            for (auto &block : *callee) {
              if (!returning.count(&block))
                continue;
              for (auto &instruction : block)
                if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
                  auto *target = call->getCalledFunction();
                  if (target && target->getName().starts_with("seq_alloc"))
                    ++count;
                  else
                    inspect(target);
                }
            }
          };
          inspect(function);
          return count;
        };
        EXPECT_EQ(0u, allocations("unpack_pair"));
        EXPECT_EQ(0u, allocations("unpack_list"));
        EXPECT_EQ(0u, allocations("unpack_generator"));
        EXPECT_EQ(allocations("slice_middle"), allocations("unpack_star"));
        EXPECT_EQ(allocations("slice_middle"), allocations("unpack_generated_star"));
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PacksAndReleasesReversedDotOperands) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def dot_reversed(left: np.ndarray[float, 1], right: np.ndarray[float, 1]):
    return np.dot(left[::-1], right[::-1])
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        auto *function = module->getFunction("dot_reversed");
        ASSERT_NE(nullptr, function);
        auto countCalls = [&](llvm::StringRef prefix) {
          std::unordered_set<llvm::Function *> visited;
          std::function<unsigned(llvm::Function *)> count =
              [&](llvm::Function *current) {
                if (!visited.insert(current).second)
                  return 0u;
                unsigned calls = 0;
                for (auto &block : *current) {
                  for (auto &instruction : block) {
                    auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                    auto *callee = call ? call->getCalledFunction() : nullptr;
                    if (callee)
                      calls +=
                          callee->getName().starts_with(prefix) ? 1 : count(callee);
                  }
                }
                return calls;
              };
          return count(function);
        };
        auto dots = countCalls("cblas_ddot");
        auto releases = countCalls("seq_free");
        // Dynamic strides retain both the common and packed BLAS call sites.
        if (dots != 2 || releases != 2)
          llvm::errs() << "Reversed dot: BLAS calls=" << dots
                       << ", scratch releases=" << releases << '\n';
        EXPECT_EQ(2, dots);
        EXPECT_EQ(2, releases);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, InlinesOnlyCoveredNumpyHelpers) {
  ASSERT_EXIT(
      {
        auto options = Options::getDefault("build/codon_test");
        options->debug = false;
        options->standalone = true;
        Compiler compiler(*options);
        std::string code = R"(
import numpy as np

def helper_chain(values):
  squared = values * values
  shifted = squared + 1
  return shifted

def helper_rebind(values):
  values = values + 1
  return values * 2

def helper_mean(values):
  squared = values * values
  total = np.mean(squared)
  return total

def helper_where(values):
  condition = values > 0
  selected = np.where(condition, values * 2, values + 1)
  return selected

def helper_shared(values):
  temporary = values + 1
  return temporary * temporary

def helper_uncovered(values, other):
  unused = values + other
  return values * 2

def helper_effect(values):
  temporary = values + 1
  print('retained')
  return temporary * 2

def helper_reduction(values):
  total = values.mean()
  return values - total

def helper_alias(values):
  alias = values
  return alias + 1

@noinline
def helper_kept(values):
  temporary = values + 1
  return temporary * 2

def helper_branch(values, condition):
  if condition:
    return values + 1
  return values * 2

def helper_large(values):
  return values + 1 + 2 + 3 + 4 + 5 + 6 + 7 + 8 + 9

def helper_nested(values):
  return helper_chain(values) + 2

def helper_reordered(values):
  first = values + 1
  second = values * 2
  return second + first

def helper_reordered_matmul(left, right, other_left, other_right):
  first = left + right
  second = other_left @ other_right
  return second + first

def helper_recursive(values: np.ndarray[float, 1]) -> np.ndarray[float, 1]:
  return helper_recursive(values) + 1

def helper_mutual(values: np.ndarray[float, 1]) -> np.ndarray[float, 1]:
  return helper_mutual_other(values) + 1

def helper_mutual_other(values: np.ndarray[float, 1]) -> np.ndarray[float, 1]:
  return helper_mutual(values) + 1

def helper_diamond(values):
  return helper_chain(values) + helper_chain(values)

def helper_nested_where(values):
  return helper_where(values) + 1

def helper_nested_reordered(values):
  return helper_reordered(values) + 1

def helper_staged_siblings(values):
  first = helper_chain(values)
  second = helper_chain(values)
  return second + first

def helper_nested_shared(values):
  temporary = values + 1
  return helper_chain(temporary) + 2

def helper_nested_reduction(values):
  return values - helper_mean(values)

def helper_hidden_reduction(values):
  return values - float(helper_mean(values))

def helper_nested_actual(values):
  return helper_chain(values + 1) + 2

def helper_fanout(values):
  return helper_diamond(values) + helper_diamond(values)

def helper_nodes_limit(values):
  return np.sin(values + 1 + 2 + 3 + 4 + 5 + 6 + 7)

def helper_nodes_over(values):
  return np.cos(helper_nodes_limit(values))
)";
        auto accepted = std::vector<std::string>(
            {"chain", "rebind", "mean", "where", "nested", "reordered",
             "reordered_matmul", "diamond", "nested_where", "nested_reordered",
             "staged_siblings", "depth_2", "depth_3", "nodes_limit"});
        auto rejected = std::vector<std::string>(
            {"shared", "uncovered", "effect", "reduction", "alias", "kept", "branch",
             "large", "recursive", "mutual", "nested_shared", "nested_reduction",
             "hidden_reduction", "nested_actual", "fanout", "depth_4", "nodes_over"});
        code += "\ndef helper_depth_0(values):\n    return values + 1\n";
        for (int depth = 1; depth <= 20; ++depth)
          code += "\ndef helper_depth_" + std::to_string(depth) +
                  "(values):\n    return helper_depth_" + std::to_string(depth - 1) +
                  "(values) + 1\n";
        std::vector<std::string> cases = accepted;
        cases.insert(cases.end(), rejected.begin(), rejected.end());
        for (const auto &name : cases) {
          auto arguments = name == "reordered_matmul" ? "values, values, values, values"
                           : name == "uncovered"      ? "values, values"
                           : name == "branch"         ? "values, condition"
                                                      : "values";
          auto rank = name == "reordered_matmul" ? "2" : "1";
          code += "\n@export\ndef probe_" + name + "(values: np.ndarray[float, " +
                  rank + "], condition: bool):\n    return helper_" + name + "(" +
                  arguments + ") + 2\n";
        }
        code += "\n@export\ndef probe_budget(values: np.ndarray[float, 1]):\n"
                "    return helper_depth_20(values)\n";
        // Five depth-four calls cost twenty expansions even with a cached
        // summary. Four must disappear; the fifth must retain its helper call.
        code += "\n@export\ndef probe_occurrences(values: np.ndarray[float, 1]):\n";
        for (int index = 0; index < 5; ++index)
          code += "    print(helper_depth_3(values))\n";
        // Validation preludes count toward the IR budget. These templates must
        // exhaust it before the independent sixteen-expansion caller limit.
        code += "\n@export\ndef probe_ir_budget(values: np.ndarray[float, 1]):\n";
        for (int index = 0; index < 20; ++index)
          code += "    print(helper_reordered(values))\n";
        llvm::cantFail(compiler.parseCode("numpy_inline_coverage.codon", code));
        struct Inspect : ir::transform::OperatorPass {
          std::unordered_set<std::string> callers;
          std::unordered_set<std::string> retained;
          unsigned occurrenceCalls = 0;
          unsigned irBudgetCalls = 0;
          std::string getKey() const override { return "test-numpy-inline-coverage"; }
          void handle(ir::CallInstr *call) override {
            auto *parent = getParentFunc();
            auto *callee = ir::util::getFunc(call->getCallee());
            if (!parent || !callee ||
                parent->getUnmangledName().rfind("probe_", 0) != 0)
              return;
            callers.insert(parent->getUnmangledName());
            if (callee->getUnmangledName().rfind("helper_", 0) == 0)
              retained.insert(parent->getUnmangledName());
            if (parent->getUnmangledName() == "probe_occurrences" &&
                callee->getUnmangledName() == "helper_depth_3")
              ++occurrenceCalls;
            if (parent->getUnmangledName() == "probe_ir_budget" &&
                callee->getUnmangledName() == "helper_reordered")
              ++irBudgetCalls;
          }
        };
        auto inspector = std::make_unique<Inspect>();
        auto *inspection = inspector.get();
        compiler.getPassManager()->registerPass(std::move(inspector),
                                                "core-numpy-fusion");
        llvm::cantFail(compiler.compile());
        for (const auto &name : cases) {
          auto caller = "probe_" + name;
          bool expected =
              std::find(rejected.begin(), rejected.end(), name) != rejected.end();
          if (!inspection->callers.count(caller) ||
              bool(inspection->retained.count(caller)) != expected)
            llvm::errs() << caller
                         << ": retained=" << inspection->retained.count(caller)
                         << ", expected=" << expected << '\n';
          EXPECT_EQ(1, inspection->callers.count(caller));
          EXPECT_EQ(expected, bool(inspection->retained.count(caller)));
        }
        EXPECT_EQ(1, inspection->retained.count("probe_budget"));
        EXPECT_EQ(1, inspection->occurrenceCalls);
        EXPECT_GT(inspection->irBudgetCalls, 4);
        EXPECT_LT(inspection->irBudgetCalls, 20);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ForwardsAcrossReconvergingBranches) {
  ASSERT_EXIT(
      {
        std::string code = "import numpy as np\n@export\ndef branch_probe(values: "
                           "np.ndarray[float, 1], flags: Tuple[";
        for (int index = 0; index < 32; ++index)
          code += index ? ", bool" : "bool";
        code += "]):\n    temporary = values + 1.\n    total = 0\n";
        for (int index = 0; index < 32; ++index) {
          auto position = std::to_string(index);
          auto increment = std::to_string(index + 1);
          code += "    if flags[" + position + "]:\n        total += " + increment +
                  "\n    else:\n        total -= " + increment + "\n";
        }
        code += "    return temporary * 2., total\n";
        auto compiler = compileAndOptimize(code);
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto *function = module->getFunction("branch_probe");
        ASSERT_NE(nullptr, function);
        unsigned allocations = 0;
        for (auto &block : *function) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            if (callee && (callee->getName() == "seq_alloc_atomic" ||
                           callee->getName() == "seq_alloc"))
              ++allocations;
          }
        }
        if (allocations != 1)
          llvm::errs() << "Reconverging branch allocations: " << allocations << '\n';
        EXPECT_EQ(1, allocations);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, SpecializesFusedSumCallbacks) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def sum_product(left: np.ndarray[float, 1], right: np.ndarray[float, 1]):
  return np.sum(left * right)

@export
def sum_add(left: np.ndarray[float, 1], right: np.ndarray[float, 1]):
  return np.sum(left + right)

@export
def sum_offset(values: np.ndarray[float, 1], offset: float):
  return np.sum(values + offset)

@export
def sum_scaled(values: np.ndarray[float, 1], scale: float):
  return np.sum(values * scale)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto name : {"sum_product", "sum_add", "sum_offset", "sum_scaled"})
          ASSERT_NE(nullptr, module->getFunction(name));
        unsigned sumFunctions = 0;
        for (auto &function : *module) {
          if (function.isDeclaration() ||
              !function.getName().starts_with("std.numpy.fusion._sum_expr."))
            continue;
          ++sumFunctions;
          for (auto &block : function) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              if (call && call->isIndirectCall()) {
                llvm::errs() << "Indirect fused sum callback: " << instruction << '\n';
                ADD_FAILURE();
              }
            }
          }
        }
        EXPECT_GE(sumFunctions, 4);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, InlinesLayoutSensitiveFusionCallbacks) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def layout_stencil(steps: int, left: np.ndarray[float, 3], right: np.ndarray[float, 3]):
  for step in range(1, steps):
    right[1:-1, 1:-1, 1:-1] = (
      0.125 * (left[2:, 1:-1, 1:-1] - 2.0 * left[1:-1, 1:-1, 1:-1] + left[:-2, 1:-1, 1:-1])
      + 0.125 * (left[1:-1, 2:, 1:-1] - 2.0 * left[1:-1, 1:-1, 1:-1] + left[1:-1, :-2, 1:-1])
      + 0.125 * (left[1:-1, 1:-1, 2:] - 2.0 * left[1:-1, 1:-1, 1:-1] + left[1:-1, 1:-1, :-2])
      + left[1:-1, 1:-1, 1:-1])
    left[1:-1, 1:-1, 1:-1] = (
      0.125 * (right[2:, 1:-1, 1:-1] - 2.0 * right[1:-1, 1:-1, 1:-1] + right[:-2, 1:-1, 1:-1])
      + 0.125 * (right[1:-1, 2:, 1:-1] - 2.0 * right[1:-1, 1:-1, 1:-1] + right[1:-1, :-2, 1:-1])
      + 0.125 * (right[1:-1, 1:-1, 2:] - 2.0 * right[1:-1, 1:-1, 1:-1] + right[1:-1, 1:-1, :-2])
      + right[1:-1, 1:-1, 1:-1])
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto *stencil = module->getFunction("layout_stencil");
        ASSERT_NE(stencil, nullptr);
        EXPECT_FALSE(stencil->isDeclaration());
        for (auto &function : *module) {
          if (function.getName().contains("_loop_alloc_layout") ||
              function.getName().starts_with("__numpy_fusion_scalar_fn"))
            llvm::errs() << "Outlined fusion helper: " << function.getName() << '\n';
          EXPECT_FALSE(function.getName().contains("_loop_alloc_layout"))
              << function.getName().str();
          EXPECT_FALSE(function.getName().starts_with("__numpy_fusion_scalar_fn"))
              << function.getName().str();
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, VectorizesNumpyUfuncOuter) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def outer_sum(left: np.ndarray[np.int32, 1], right: np.ndarray[np.int32, 1]):
  return np.add.outer(left, right)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        auto *outer = module->getFunction("outer_sum");
        ASSERT_NE(outer, nullptr);
        bool vectorAdd = false;
        for (auto &block : *outer) {
          for (auto &instruction : block) {
            if (instruction.getOpcode() == llvm::Instruction::Add &&
                instruction.getType()->isVectorTy() &&
                instruction.getType()->getScalarType()->isIntegerTy(32))
              vectorAdd = true;
          }
        }
        if (!vectorAdd)
          llvm::errs() << "Missing vector int32 addition in ufunc outer\n";
        EXPECT_TRUE(vectorAdd);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, VectorizesNumpyUfuncAxisLoops) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def reduce_int(values: np.ndarray[np.int32, 2]):
  return np.add.reduce(values, axis=0, initial=np.int32(0))

@export
def scan_int(values: np.ndarray[np.int32, 2]):
  return np.add.accumulate(values, axis=0)

@export
def reduce_float(values: np.ndarray[float, 2]):
  return np.add.reduce(values, axis=0, initial=0.)

@export
def scan_float(values: np.ndarray[float, 2]):
  return np.add.accumulate(values, axis=0)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto name : {"reduce_int", "scan_int", "reduce_float", "scan_float"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(function, nullptr);
          bool vectorAdd = false;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (instruction.getOpcode() == llvm::Instruction::FAdd) {
                EXPECT_FALSE(instruction.getFastMathFlags().allowReassoc());
                vectorAdd |= instruction.getType()->isVectorTy();
              } else if (instruction.getOpcode() == llvm::Instruction::Add &&
                         instruction.getType()->isVectorTy() &&
                         instruction.getType()->getScalarType()->isIntegerTy(32)) {
                vectorAdd = true;
              }
            }
          }
          if (!vectorAdd)
            llvm::errs() << "Missing vector addition in " << name << '\n';
          EXPECT_TRUE(vectorAdd);
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, FusesSingleExpressionArrayHelpers) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

def square(values):
    return values * values

@noinline
def kept_square(values):
    return values * values

@export
def unfused_helper(values: np.ndarray[float, 1]):
    return kept_square(values) + 1.0

@export
def fused_helper(values: np.ndarray[float, 1]):
    return square(values) + 1.0

def staged_helper(values):
  squared = values * values
  shifted = squared + 1.0
  return shifted

@export
def fused_staged_helper(values: np.ndarray[float, 1]):
  return staged_helper(values) + 2.0

def nested_helper(values):
  shifted = staged_helper(values)
  return shifted + 2.0

@export
def fused_nested_helper(values: np.ndarray[float, 1]):
  return nested_helper(values) + 3.0

def nested_direct(values):
  return staged_helper(values) + 2.0

def nested_deep(values):
  return nested_direct(values) + 3.0

@export
def fused_nested_direct(values: np.ndarray[float, 1]):
  return nested_direct(values) + 3.0

@export
def fused_nested_deep(values: np.ndarray[float, 1]):
  return nested_deep(values) + 4.0

@export
def fused_nested_diamond(values: np.ndarray[float, 1]):
  return nested_diamond(values) + 3.0

def nested_diamond(values):
  return staged_helper(values) + staged_helper(values)

def nested_siblings(values):
  first = staged_helper(values)
  second = staged_helper(values)
  return second + first

@export
def fused_nested_siblings(values: np.ndarray[float, 1]):
  return nested_siblings(values) + 3.0

def staged_rebind(values):
  values = values + 1.0
  result = values * 2.0
  return result

@export
def fused_staged_rebind(values: np.ndarray[float, 1]):
  return staged_rebind(values) + 2.0

def staged_reordered(left, right):
  first = left + right
  second = left * right
  return second + first

@export
def fused_staged_reordered(left: np.ndarray[float, 1], right: np.ndarray[float, 1]):
  return staged_reordered(left, right) + 3.0

def nested_reordered(left, right):
  return staged_reordered(left, right) + 2.0

@export
def fused_nested_reordered(left: np.ndarray[float, 1], right: np.ndarray[float, 1]):
  return nested_reordered(left, right) + 3.0

def staged_mean(values):
  squared = values * values
  result = np.mean(squared + 1.0)
  return result

@export
def fused_staged_mean(values: np.ndarray[float, 1]):
  return staged_mean(values)

def affine_helper(left, right, bias):
  return left * right + bias

@export
def fused_affine_helper(left: np.ndarray[float, 2], right: np.ndarray[float, 2], bias: np.ndarray[float, 2]):
  return affine_helper(left, right, bias) * bias

@export
def direct_affine_helper(left: np.ndarray[float, 2], right: np.ndarray[float, 2], bias: np.ndarray[float, 2]):
  return (left * right + bias) * bias

@export
def fused_slices(values: np.ndarray[float, 2]):
  return (values[1:, :-1] + values[:-1, 1:]) * values[1:, 1:]

@export
def fused_indexed_slices(values: np.ndarray[float, 2], index: int):
  return (values[1:, index] + values[:-1, index]) * values[1:, index]

@export
def indexed_slices_reference(values: np.ndarray[float, 2], index: int):
  left = values[1:, index]
  right = values[:-1, index]
  factor = values[1:, index]
  return (left + right) * factor

@export
def fused_clip(values: np.ndarray[float, 2]):
  return (np.clip(values, 2., 10.) * 3. + values) * 2.

@export
def fused_clip_min(values: np.ndarray[float, 2]):
  return values.clip(min=2.) + 1.

@export
def fused_clip_max(values: np.ndarray[float, 2]):
  return np.clip(values, None, 10.) * 2.

@export
def fused_clip_bounds(values: np.ndarray[float, 2], lower: np.ndarray[float, 1], upper: np.ndarray[float, 2]):
  return np.clip(values + 1., lower, upper) * 2.

@export
def fused_clip_sum(values: np.ndarray[float, 2]):
  return np.clip(values, -2., 2.).sum()

@export
def fused_scalar_coefficients(values: np.ndarray[float, 2], dx: float, dy: float):
  return (values[1:, :-1] / (2 * dx) + values[:-1, 1:] * (1 / dy)) / (2 * (dx ** 2 + dy ** 2))

@export
def fused_complex_grid(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  return left + right * 1j

@export
def fused_masked_square(values: np.ndarray[complex, 1], other: np.ndarray[complex, 1], mask: np.ndarray[bool, 1]):
  return values[mask] ** 2 + other[mask]

@export
def masked_gather_reference(values: np.ndarray[complex, 1], mask: np.ndarray[bool, 1]):
  return values[mask]

@export
def fused_sum(values: np.ndarray[float, 1]):
    return np.sum(values.astype(np.float32).copy() * 2 + 1.0)

@export
def fused_mean(values: np.ndarray[float, 1]):
  return np.mean(values * values + 1)

@export
def fused_where(values: np.ndarray[float, 1]):
  return np.where(values > 0, values * 2, values + 1)

@export
def fused_where_mean(values: np.ndarray[float, 2]):
  return np.where(values > 0, values * 2, values + 1).mean()

@export
def fused_axis_mean(values: np.ndarray[float, 2]):
  return (values + 1).mean(axis=1)

@export
def fused_prod(values: np.ndarray[int, 1]):
    return (values + 1).prod()

@export
def fused_filled(values: np.ndarray[float, 1]):
    return np.sum(np.ones_like(values) + np.zeros_like(values))

@export
def fused_sum_2d(values: np.ndarray[float, 2]):
    return (values + 1.0).sum()

@export
def fused_sum_transpose(values: np.ndarray[float, 2]):
    return (values.T + 1.0).sum()

@export
def fused_sum_3d(values: np.ndarray[float, 3]):
    return (values + 1.0).sum()

@export
def fused_prod_3d(values: np.ndarray[float, 3]):
    return (values + 1.0).prod()

@export
def fused_any(values: np.ndarray[float, 2]):
    return (values < 1).any()

@export
def fused_all(values: np.ndarray[float, 3]):
    return np.all(values >= 1)

@export
def fused_min(values: np.ndarray[float, 2]):
    return (values + 1).min()

@export
def fused_max(values: np.ndarray[float, 3]):
    return np.max(values + 1, initial=0.)

@export
def fused_amin(values: np.ndarray[float, 2]):
    return np.amin(values * 2)

@export
def fused_amax(values: np.ndarray[float, 2]):
    return np.amax(values * 2)

@export
def fused_producers_2d(values: np.ndarray[float, 2]):
    return ((values + 1).astype(np.float32, order='F').copy(order='C') + np.ones_like(values, order='F')).sum()

@export
def fused_filled_3d(values: np.ndarray[float, 3]):
    return (np.ones_like(values, order='K') + np.zeros_like(values, order='F')).sum()

@export
def fused_cast_4d(values: np.ndarray[float, 4]):
    return values.astype(np.float32, order='F').sum()

@export
def fused_any_producer(values: np.ndarray[float, 2]):
    return (values.astype(np.int8, order='F') < 1).any()

@export
def fused_copy_array(values: np.ndarray[float, 2]):
    return (values + 1).copy(order='F')

@export
def fused_cast_array(values: np.ndarray[float, 2]):
    return (values + 1).astype(np.float32, order='F')

@export
def fused_filled_array(values: np.ndarray[float, 3]):
    return np.zeros_like(values + 1, order='F') + np.ones_like(values, order='C')

@export
def fused_axis_sum(values: np.ndarray[float, 2], axis: int):
  return (values + 1).sum(axis=axis)

@export
def fused_axis_any(values: np.ndarray[float, 3]):
  return (values < 1).any(axis=(0, 2), keepdims=True)

@export
def fused_axis_min(values: np.ndarray[float, 3], axis: int):
  return (values + 1).min(axis=axis)

@export
def fused_axis_keepdims(values: np.ndarray[float, 3], axis: int):
  return (values.copy(order='F') + 1).sum(axis=axis, keepdims=True)

@export
def forwarded_axis_sum(values: np.ndarray[np.float32, 2]):
    reduced = np.sum(values, axis=1)
    return reduced * np.float32(2)

@export
def axis_sum_reference(values: np.ndarray[np.float32, 2]):
    return np.sum(values, axis=1)

retained_sum = np.zeros(0, dtype=np.float32)

@export
def global_axis_sum(values: np.ndarray[np.float32, 2]):
  global retained_sum
  retained_sum = np.sum(values, axis=1)
  return retained_sum * np.float32(2)

@export
def get_retained_sum():
  return retained_sum

@export
def last_use_division(values: np.ndarray[np.float32, 4]):
  temporary = np.exp(values)
  total = temporary.sum()
  return temporary / total

@export
def last_use_reference(values: np.ndarray[np.float32, 4]):
  temporary = np.exp(values)
  total = temporary.sum()
  return temporary, total

@export
def last_use_alias_mutation(values: np.ndarray[np.float32, 4]):
  temporary = np.exp(values)
  alias = temporary
  total = temporary.sum()
  alias[0, 0, 0, 0] = np.float32(123.)
  return temporary / total

@export
def last_use_view_mutation(values: np.ndarray[np.float32, 4]):
  temporary = np.exp(values)
  view = temporary[::-1]
  total = temporary.sum()
  view[0, 0, 0, 0] = np.float32(123.)
  return temporary / total

@export
def destination_slice(values: np.ndarray[float, 2]):
  out = np.empty_like(values)
  out[:] = values * values + 1.0
  return out

@export
def destination_ufunc(values: np.ndarray[float, 2]):
  out = np.empty_like(values)
  return np.add(values * values, 1.0, out=out)

@export
def destination_reference(values: np.ndarray[float, 2]):
  return np.empty_like(values)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        // Count allocations on paths that can return normally. On SEH targets a
        // throw ends in invoke, with unreachable in a separate successor block.
        // Merely checking the current terminator also counts error formatting
        // and all of its callees as array allocations.
        auto normalBlocks = [](llvm::Function *function) {
          auto result = (llvm::SmallPtrSet<llvm::BasicBlock *, 32>());
          std::vector<llvm::BasicBlock *> pending;
          for (auto &block : *function)
            if (llvm::isa<llvm::ReturnInst>(block.getTerminator()))
              pending.push_back(&block);
          while (!pending.empty()) {
            auto *block = pending.back();
            pending.pop_back();
            if (!result.insert(block).second)
              continue;
            for (auto *predecessor : llvm::predecessors(block)) {
              auto *invoke =
                  llvm::dyn_cast<llvm::InvokeInst>(predecessor->getTerminator());
              if (!invoke || invoke->getNormalDest() == block)
                pending.push_back(predecessor);
            }
          }
          return result;
        };
        auto allocationCount = [&](llvm::Function *function) {
          unsigned allocations = 0;
          auto blocks = normalBlocks(function);
          for (auto &block : *function) {
            if (!blocks.contains(&block))
              continue;
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (callee && (callee->getName() == "seq_alloc_atomic" ||
                             callee->getName() == "seq_alloc"))
                ++allocations;
            }
          }
          return allocations;
        };
        for (auto name : {"fused_helper",
                          "fused_staged_helper",
                          "fused_nested_helper",
                          "fused_nested_direct",
                          "fused_nested_deep",
                          "fused_nested_diamond",
                          "fused_nested_reordered",
                          "fused_nested_siblings",
                          "fused_staged_rebind",
                          "fused_staged_reordered",
                          "fused_copy_array",
                          "fused_cast_array",
                          "fused_filled_array",
                          "fused_axis_sum",
                          "fused_axis_any",
                          "fused_axis_min",
                          "fused_axis_keepdims",
                          "fused_slices",
                          "fused_scalar_coefficients",
                          "fused_complex_grid"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          auto allocations = allocationCount(function);
          if (allocations != 1)
            function->print(llvm::errs());
          EXPECT_EQ(1, allocations) << name;
        }
        auto *masked = module->getFunction("fused_masked_square");
        ASSERT_NE(nullptr, masked);
        auto *forwarded = module->getFunction("forwarded_axis_sum");
        auto *reference = module->getFunction("axis_sum_reference");
        ASSERT_NE(nullptr, forwarded);
        ASSERT_NE(nullptr, reference);
        std::vector<llvm::Function *> active;
        std::function<unsigned(llvm::Function *)> reachableAllocations =
            [&](llvm::Function *function) {
              if (std::find(active.begin(), active.end(), function) != active.end())
                return 0u;
              active.push_back(function);
              auto count = allocationCount(function);
              auto blocks = normalBlocks(function);
              for (auto &block : *function) {
                if (!blocks.contains(&block))
                  continue;
                for (auto &instruction : block) {
                  auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                  auto *callee = call ? call->getCalledFunction() : nullptr;
                  if (callee && !callee->isDeclaration())
                    count += reachableAllocations(callee);
                }
              }
              active.pop_back();
              return count;
            };
        auto *clipped = module->getFunction("fused_clip");
        auto *gather = module->getFunction("masked_gather_reference");
        ASSERT_NE(nullptr, gather);
        auto expectedMasked = 2 * reachableAllocations(gather) + 1;
        if (reachableAllocations(masked) != expectedMasked)
          llvm::errs() << "Masked allocations: " << reachableAllocations(masked)
                       << ", expected: " << expectedMasked << '\n';
        EXPECT_EQ(expectedMasked, reachableAllocations(masked));
        ASSERT_NE(nullptr, clipped);
        EXPECT_EQ(1, reachableAllocations(clipped));
        for (auto name : {"fused_clip_min", "fused_clip_max", "fused_clip_bounds"}) {
          auto *clip = module->getFunction(name);
          ASSERT_NE(nullptr, clip);
          EXPECT_EQ(1, reachableAllocations(clip)) << name;
        }
        auto *clipSum = module->getFunction("fused_clip_sum");
        ASSERT_NE(nullptr, clipSum);
        EXPECT_EQ(0, reachableAllocations(clipSum));
        auto *where = module->getFunction("fused_where");
        ASSERT_NE(nullptr, where);
        if (reachableAllocations(where) != 1)
          llvm::errs() << "Where allocations: " << reachableAllocations(where) << '\n';
        EXPECT_EQ(1, reachableAllocations(where));
        auto *mean = module->getFunction("fused_mean");
        auto *whereMean = module->getFunction("fused_where_mean");
        ASSERT_NE(nullptr, mean);
        ASSERT_NE(nullptr, whereMean);
        if (reachableAllocations(mean) || reachableAllocations(whereMean))
          llvm::errs() << "Mean allocations: " << reachableAllocations(mean)
                       << ", where mean allocations: "
                       << reachableAllocations(whereMean) << '\n';
        EXPECT_EQ(0, reachableAllocations(mean));
        EXPECT_EQ(0, reachableAllocations(whereMean));
        auto *axisMean = module->getFunction("fused_axis_mean");
        ASSERT_NE(nullptr, axisMean);
        if (reachableAllocations(axisMean) != 1)
          llvm::errs() << "Axis mean allocations: " << reachableAllocations(axisMean)
                       << '\n';
        EXPECT_EQ(1, reachableAllocations(axisMean));
        auto *indexed = module->getFunction("fused_indexed_slices");
        auto *indexedReference = module->getFunction("indexed_slices_reference");
        ASSERT_NE(nullptr, indexed);
        ASSERT_NE(nullptr, indexedReference);
        EXPECT_GT(allocationCount(indexedReference), 0);
        EXPECT_EQ(allocationCount(indexedReference), allocationCount(indexed));
        auto *destinationReference = module->getFunction("destination_reference");
        auto *affineHelper = module->getFunction("fused_affine_helper");
        auto *directAffine = module->getFunction("direct_affine_helper");
        ASSERT_NE(nullptr, affineHelper);
        ASSERT_NE(nullptr, directAffine);
        EXPECT_EQ(reachableAllocations(directAffine),
                  reachableAllocations(affineHelper));
        ASSERT_NE(nullptr, destinationReference);
        auto destinationAllocations = reachableAllocations(destinationReference);
        EXPECT_GT(destinationAllocations, 0);
        for (auto name : {"destination_slice", "destination_ufunc"}) {
          auto *destination = module->getFunction(name);
          ASSERT_NE(nullptr, destination);
          auto count = reachableAllocations(destination);
          if (count != destinationAllocations)
            llvm::errs() << name << ": " << count
                         << " allocation sites; reference: " << destinationAllocations
                         << '\n';
          EXPECT_EQ(destinationAllocations, count) << name;
        }
        auto referenceAllocations = reachableAllocations(reference);
        auto forwardedAllocations = reachableAllocations(forwarded);
        if (referenceAllocations == 0 || referenceAllocations != forwardedAllocations)
          llvm::errs() << "Reference allocations: " << referenceAllocations
                       << ", forwarded allocations: " << forwardedAllocations << '\n';
        EXPECT_GT(referenceAllocations, 0);
        EXPECT_EQ(referenceAllocations, forwardedAllocations);
        auto *global = module->getFunction("global_axis_sum");
        ASSERT_NE(nullptr, global);
        EXPECT_GT(reachableAllocations(global), referenceAllocations);
        auto *lastUse = module->getFunction("last_use_division");
        auto *lastUseReference = module->getFunction("last_use_reference");
        ASSERT_NE(nullptr, lastUse);
        ASSERT_NE(nullptr, lastUseReference);
        auto lastUseAllocations = reachableAllocations(lastUse);
        auto lastUseReferenceAllocations = reachableAllocations(lastUseReference);
        if (lastUseAllocations != lastUseReferenceAllocations) {
          llvm::errs() << "Last-use allocations: " << lastUseAllocations
                       << ", reference allocations: " << lastUseReferenceAllocations
                       << '\n';
          lastUse->print(llvm::errs());
        }
        EXPECT_GT(lastUseReferenceAllocations, 0);
        EXPECT_EQ(lastUseReferenceAllocations, lastUseAllocations);
        for (auto name : {"last_use_alias_mutation", "last_use_view_mutation"}) {
          auto *mutated = module->getFunction(name);
          ASSERT_NE(nullptr, mutated);
          auto allocations = reachableAllocations(mutated);
          if (allocations <= lastUseReferenceAllocations)
            llvm::errs() << name << ": " << allocations
                         << " allocation sites; reference: "
                         << lastUseReferenceAllocations << '\n';
          EXPECT_GT(allocations, lastUseReferenceAllocations) << name;
        }
        auto *unfused = module->getFunction("unfused_helper");
        ASSERT_NE(nullptr, unfused);
        bool keptCall = false;
        for (auto &block : *unfused) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            keptCall |= callee && callee->getName().contains("kept_square");
          }
        }
        EXPECT_TRUE(keptCall);
        for (auto name :
             {"fused_sum", "fused_staged_mean", "fused_prod", "fused_filled",
              "fused_sum_2d", "fused_sum_transpose", "fused_sum_3d", "fused_prod_3d",
              "fused_any", "fused_all", "fused_min", "fused_max", "fused_amin",
              "fused_amax", "fused_producers_2d", "fused_filled_3d", "fused_cast_4d",
              "fused_any_producer"}) {
          auto *reduction = module->getFunction(name);
          ASSERT_NE(nullptr, reduction);
          auto blocks = normalBlocks(reduction);
          for (auto &block : *reduction) {
            if (!blocks.contains(&block))
              continue;
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (callee && callee->getName() == "seq_alloc_atomic") {
                llvm::errs() << "Unexpected array allocation in " << name << '\n';
                reduction->print(llvm::errs());
                ADD_FAILURE();
              }
            }
          }
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PreservesHighwayMathLoops) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def highway_sin(values: np.ndarray[float, 2], bias: np.ndarray[float, 2]):
    return np.sin(values) + bias

@export
def highway_exp(values: np.ndarray[np.float32, 2], bias: np.ndarray[np.float32, 2]):
    return np.exp(values) + bias

@export
def highway_log(values: np.ndarray[float, 2], bias: np.ndarray[float, 2]):
    return np.log(values) + bias

@export
def highway_hypot(left: np.ndarray[np.float32, 2], right: np.ndarray[np.float32, 2]):
    return np.hypot(left, right) + right
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        for (auto name :
             {"highway_sin", "highway_exp", "highway_log", "highway_hypot"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          std::string expected = "cnp_" + std::string(name).substr(8) + "_float";
          std::unordered_set<llvm::Function *> visited;
          std::function<bool(llvm::Function *)> hasHighwayCall =
              [&](llvm::Function *current) {
                if (!visited.insert(current).second)
                  return false;
                if (current->getName().starts_with(expected))
                  return true;
                for (auto &block : *current) {
                  for (auto &instruction : block) {
                    auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                    auto *callee = call ? call->getCalledFunction() : nullptr;
                    if (callee && hasHighwayCall(callee))
                      return true;
                  }
                }
                return false;
              };
          EXPECT_TRUE(hasHighwayCall(function)) << name;
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

namespace {
void checkMatmulAddFusion(bool enabled) {
  if (!enabled) {
    auto *option = llvm::cl::getRegisteredOptions().lookup("npfuse-matmul");
    ASSERT_NE(nullptr, option);
    ASSERT_FALSE(option->addOccurrence(0, "npfuse-matmul", "false"));
  }
  auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def fused_gemv(left: np.ndarray[float, 2], right: np.ndarray[float, 1],
               bias: np.ndarray[float, 1]):
    return left @ right + bias

@export
def fused_gemm(left: np.ndarray[np.float32, 2], right: np.ndarray[np.float32, 2],
               bias: np.ndarray[np.float32, 2]):
    return left @ right + bias

@export
def fused_gemm_into(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
    output = np.ones((left.shape[0], right.shape[1]))
    output[:] = left @ right + output
    return output

@export
def fused_gemm_out(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
    output = np.ones((left.shape[0], right.shape[1]))
    return np.add(left @ right, output, out=output)

@export
def reversed_gemv(left: np.ndarray[float, 2], right: np.ndarray[float, 1],
          bias: np.ndarray[float, 1]):
  return bias + left @ right

@export
def reversed_gemm(left: np.ndarray[np.float32, 2], right: np.ndarray[np.float32, 2],
          bias: np.ndarray[np.float32, 2]):
  return bias + left @ right

@export
def reversed_gemm_into(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  output[:] = output + left @ right
  return output

@export
def reversed_gemm_out(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  return np.add(output, left @ right, out=output)

@export
def subtract_gemv(left: np.ndarray[float, 2], right: np.ndarray[float, 1],
          bias: np.ndarray[float, 1]):
  return left @ right - bias

@export
def reverse_subtract_gemv(left: np.ndarray[float, 2], right: np.ndarray[float, 1],
              bias: np.ndarray[float, 1]):
  return bias - left @ right

@export
def subtract_gemm(left: np.ndarray[np.float32, 2], right: np.ndarray[np.float32, 2],
          bias: np.ndarray[np.float32, 2]):
  return left @ right - bias

@export
def reverse_subtract_gemm(left: np.ndarray[np.float32, 2], right: np.ndarray[np.float32, 2],
              bias: np.ndarray[np.float32, 2]):
  return bias - left @ right

@export
def subtract_gemm_into(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  output[:] = left @ right - output
  return output

@export
def reverse_subtract_gemm_into(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  output[:] = output - left @ right
  return output

@export
def subtract_gemm_out(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  return np.subtract(left @ right, output, out=output)

@export
def reverse_subtract_gemm_out(left: np.ndarray[float, 2], right: np.ndarray[float, 2]):
  output = np.ones((left.shape[0], right.shape[1]))
  return np.subtract(output, left @ right, out=output)
)");
  auto *module = compiler->getLLVMVisitor()->getModule();
  std::vector<llvm::Function *> active;
  std::function<unsigned(llvm::Function *, double, double)> accumulatingCalls =
      [&](llvm::Function *function, double expectedAlpha, double expectedBeta) {
        if (std::find(active.begin(), active.end(), function) != active.end())
          return 0u;
        active.push_back(function);
        unsigned count = 0;
        for (auto &block : *function) {
          for (auto &instruction : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
            auto *callee = call ? call->getCalledFunction() : nullptr;
            if (!callee)
              continue;
            auto name = callee->getName();
            bool gemm = name.contains("cblas_sgemm") || name.contains("cblas_dgemm");
            bool gemv = name.contains("cblas_sgemv") || name.contains("cblas_dgemv");
            if (gemm || gemv) {
              auto *alpha =
                  llvm::dyn_cast<llvm::ConstantFP>(call->getArgOperand(gemm ? 6 : 4));
              auto *beta =
                  llvm::dyn_cast<llvm::ConstantFP>(call->getArgOperand(gemm ? 11 : 9));
              count += alpha && beta && alpha->isExactlyValue(expectedAlpha) &&
                       beta->isExactlyValue(expectedBeta);
            } else if (!callee->isDeclaration()) {
              count += accumulatingCalls(callee, expectedAlpha, expectedBeta);
            }
          }
        }
        active.pop_back();
        return count;
      };
  struct {
    const char *name;
    double alpha;
    double beta;
  } cases[] = {{"fused_gemv", 1, 1},          {"fused_gemm", 1, 1},
               {"fused_gemm_into", 1, 1},     {"fused_gemm_out", 1, 1},
               {"reversed_gemv", 1, 1},       {"reversed_gemm", 1, 1},
               {"reversed_gemm_into", 1, 1},  {"reversed_gemm_out", 1, 1},
               {"subtract_gemv", 1, -1},      {"reverse_subtract_gemv", -1, 1},
               {"subtract_gemm", 1, -1},      {"reverse_subtract_gemm", -1, 1},
               {"subtract_gemm_into", 1, -1}, {"reverse_subtract_gemm_into", -1, 1},
               {"subtract_gemm_out", 1, -1},  {"reverse_subtract_gemm_out", -1, 1}};
  for (auto &test : cases) {
    auto *function = module->getFunction(test.name);
    ASSERT_NE(nullptr, function);
    auto count = accumulatingCalls(function, test.alpha, test.beta);
    if ((count > 0) != enabled)
      llvm::errs() << test.name << ": accumulating BLAS calls=" << count
                   << ", enabled=" << enabled << '\n';
    EXPECT_EQ(enabled, count > 0) << test.name;
  }
}
} // namespace

TEST(LLVMOptimizationTest, FusesMatmulAddByDefault) {
  ASSERT_EXIT(
      {
        checkMatmulAddFusion(true);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, DisablesMatmulAddFusion) {
  ASSERT_EXIT(
      {
        checkMatmulAddFusion(false);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PreservesSyrkForMatmulAdd) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def syrk_right(values: Ptr[float], addend: Ptr[float]):
  left = np.ndarray((8, 16), values)
  bias = np.ndarray((8, 8), addend)
  return left @ left.T + bias

@export
def syrk_left(values: Ptr[np.float32], addend: Ptr[np.float32]):
  right = np.ndarray((16, 8), values)
  bias = np.ndarray((8, 8), addend)
  return bias + right.T @ right

@export
def syrk_into(values: Ptr[float]):
  right = np.ndarray((16, 8), values)
  output = np.ones((8, 8))
  output[:] = right.T @ right - output
  return output

@export
def syrk_out(values: Ptr[np.float32]):
  left = np.ndarray((8, 16), values)
  output = np.ones((8, 8), dtype=np.float32)
  return np.subtract(output, left @ left.T, out=output)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto name : {"syrk_right", "syrk_left", "syrk_into", "syrk_out"}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          std::unordered_set<llvm::Function *> visited;
          std::vector<llvm::Function *> pending = {function};
          unsigned syrkCalls = 0;
          unsigned accumulatingGemmCalls = 0;
          while (!pending.empty()) {
            auto *current = pending.back();
            pending.pop_back();
            if (!visited.insert(current).second)
              continue;
            for (auto &block : *current) {
              for (auto &instruction : block) {
                auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                auto *callee = call ? call->getCalledFunction() : nullptr;
                if (!callee)
                  continue;
                auto calleeName = callee->getName();
                if (calleeName.contains("cblas_dsyrk") ||
                    calleeName.contains("cblas_ssyrk"))
                  ++syrkCalls;
                else if (calleeName.contains("cblas_dgemm") ||
                         calleeName.contains("cblas_sgemm")) {
                  auto *beta =
                      llvm::dyn_cast<llvm::ConstantFP>(call->getArgOperand(11));
                  if (!beta || !beta->isZero())
                    ++accumulatingGemmCalls;
                } else if (!callee->isDeclaration())
                  pending.push_back(callee);
              }
            }
          }
          if (syrkCalls == 0 || accumulatingGemmCalls != 0)
            llvm::errs() << name << ": SYRK=" << syrkCalls
                         << ", accumulating GEMM=" << accumulatingGemmCalls << '\n';
          EXPECT_GT(syrkCalls, 0) << name;
          EXPECT_EQ(accumulatingGemmCalls, 0) << name;
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ReleasesMatmulFallbackTemporaries) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np
from numpy.fusion import _matmul_add_fallback

@export
def fallback_return(values: Ptr[float], addend: Ptr[float]):
  left = np.ndarray((8, 0), values)
  bias = np.ndarray((8, 8), addend)
  return _matmul_add_fallback(left, left.T, bias, None, 0)

@export
def fallback_into(values: Ptr[float], addend: Ptr[float]):
  left = np.ndarray((8, 0), values)
  bias = np.ndarray((8, 8), addend)
  return _matmul_add_fallback(left, left.T, bias, bias, 1)

@export
def expanded_return(values: Ptr[float], addend: Ptr[float]):
  left = np.ndarray((1, 0), values)
  right = np.ndarray((0, 8), values)
  bias = np.ndarray((8, 8), addend)
  return _matmul_add_fallback(left, right, bias, None, 2)

@export
def expanded_into(values: Ptr[float], addend: Ptr[float]):
  left = np.ndarray((1, 0), values)
  right = np.ndarray((0, 8), values)
  bias = np.ndarray((8, 8), addend)
  return _matmul_add_fallback(left, right, bias, bias, 3)
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
        for (auto [name, expected] : {std::pair{"fallback_return", 1},
                                      {"fallback_into", 2},
                                      {"expanded_return", 1},
                                      {"expanded_into", 2}}) {
          auto *function = module->getFunction(name);
          ASSERT_NE(nullptr, function);
          unsigned releases = 0;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (callee && callee->getName() == "seq_free")
                ++releases;
            }
          }
          if (releases != expected)
            llvm::errs() << name << ": releases=" << releases
                         << ", expected=" << expected << '\n';
          EXPECT_EQ(expected, releases) << name;
        }
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, ReusesOpenMPThreadIds) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import openmp as omp

@export
def static_ids(data: Ptr[int], count: int):
    @par(num_threads=4)
    for index in range(count):
        data[index] = omp._get_gtid() + omp.get_thread_num()
    data[0] = omp.get_thread_num()

@export
def chunked_ids(data: Ptr[int], count: int):
    @par(schedule='static', chunk_size=7)
    for index in range(count):
        data[index] = omp._get_gtid() + omp.get_thread_num()

@export
def dynamic_ids(data: Ptr[int], count: int):
    @par(schedule='dynamic', chunk_size=7)
    for index in range(count):
        data[index] = omp._get_gtid() + omp.get_thread_num()

def items(count):
  for index in range(count):
    yield index

@export
def task_ids(data: Ptr[int], count: int):
  @par
  for index in items(count):
    data[index] = omp._get_gtid()
)");
        unsigned outlines = 0;
        unsigned outsideQueries = 0;
        for (auto &function : *compiler->getLLVMVisitor()->getModule()) {
          if (function.isDeclaration())
            continue;
          bool outlined = function.getName()
                              .split(".context.")
                              .first.contains("_loop_outline_template");
          outlines += outlined;
          for (auto &block : function) {
            for (auto &instruction : block) {
              auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (callee && (callee->getName() == "__kmpc_global_thread_num" ||
                             callee->getName() == "omp_get_thread_num")) {
                EXPECT_FALSE(outlined) << function.getName().str();
                outsideQueries += !outlined;
              }
            }
          }
        }
        EXPECT_EQ(5, outlines);
        EXPECT_GT(outsideQueries, 0);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, KeepsOpenMPAccumulatorsInRegisters) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
@export
def sum_int(data: Ptr[int], count: int):
    total = 0
    @par
    for index in range(count):
        total += data[index]
    return total

@export
def sum_float(data: Ptr[float], count: int):
    total = 0.0
    @par
    for index in range(count):
        total += data[index]
    return total
)");
        unsigned outlines = 0;
        unsigned loopBlocks = 0;
        for (auto &function : *compiler->getLLVMVisitor()->getModule()) {
          if (!function.getName()
                   .split(".context.")
                   .first.contains("_loop_outline_template"))
            continue;
          ++outlines;
          llvm::DominatorTree dominators(function);
          llvm::LoopInfo loops(dominators);
          for (auto &block : function) {
            if (!loops.getLoopFor(&block))
              continue;
            ++loopBlocks;
            for (auto &instruction : block) {
              if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction))
                EXPECT_FALSE(llvm::isa<llvm::AllocaInst>(store->getPointerOperand()));
            }
          }
        }
        EXPECT_EQ(2, outlines);
        EXPECT_GT(loopBlocks, 0);
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, KeepsOpenMPQueriesWithoutStableContext) {
  auto optimized = compileAndOptimizeIR(R"(
declare void @__kmpc_fork_call(ptr, i32, ptr, ...)
declare ptr @__kmpc_omp_task_alloc(ptr, i32, i32, i64, i64, ptr, ptr)
declare i32 @__kmpc_global_thread_num(ptr)
declare i32 @omp_get_thread_num()
declare void @escape(ptr)

define private void @escaped(ptr %gtid, ptr %btid, ptr %result) noinline {
  %global = call i32 @__kmpc_global_thread_num(ptr null)
  %team = call i32 @omp_get_thread_num()
  %total = add i32 %global, %team
  store i32 %total, ptr %result
  ret void
}

define private i32 @untied(i32 %gtid, ptr %task) noinline {
  %global = call i32 @__kmpc_global_thread_num(ptr null)
  ret i32 %global
}

define void @launch(ptr %result) {
  call void (ptr, i32, ptr, ...) @__kmpc_fork_call(ptr null, i32 1,
                                                ptr @escaped, ptr %result)
  call void @escape(ptr @escaped)
  %task = call ptr @__kmpc_omp_task_alloc(ptr null, i32 0, i32 0, i64 64,
                                        i64 0, ptr @untied, ptr null)
  call void @escape(ptr %task)
  ret void
}
)");
  ASSERT_NE(nullptr, optimized.module);
  unsigned queries = 0;
  for (auto &function : *optimized.module) {
    for (auto &block : function) {
      for (auto &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        auto *callee = call ? call->getCalledFunction() : nullptr;
        queries += callee && (callee->getName() == "__kmpc_global_thread_num" ||
                              callee->getName() == "omp_get_thread_num");
      }
    }
  }
  EXPECT_EQ(3, queries);
}

TEST(LLVMOptimizationTest, PreservesRequiredHeapAllocationAlignment) {
  for (unsigned alignment : {8u, 32u}) {
    SCOPED_TRACE(alignment);
    auto optimized = compileAndOptimizeIR(
        R"(
declare noalias ptr @seq_alloc_atomic(i64)
declare i64 @collect()
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define void @test(ptr %source, ptr %output) {
entry:
  %allocation = call ptr @seq_alloc_atomic(i64 32)
  call void @llvm.memcpy.p0.p0.i64(ptr align )" +
        std::to_string(alignment) +
        R"( %allocation, ptr align 1 %source, i64 32, i1 false)
  %count = call i64 @collect()
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %output, ptr align 1 %allocation, i64 %count, i1 false)
  ret void
}
)");
    ASSERT_NE(optimized.module, nullptr);
    EXPECT_EQ(countFixedAllocations(optimized.module.get(), 32), alignment > 8 ? 1 : 0);
  }
}

TEST(LLVMOptimizationTest, UsesAllocationAlignmentContracts) {
  for (unsigned alignment : {1u, 2u, 4u, 8u, 16u, 32u, 64u}) {
    SCOPED_TRACE(alignment);
    auto optimized = compileAndOptimizeIR(
        std::string("declare noalias ") +
        (alignment > 16 ? "align " + std::to_string(alignment) + " " : "") +
        R"(ptr @seq_alloc_atomic(i64)
declare i64 @collect()
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define void @test(ptr %source, ptr %output) {
entry:
  %allocation = call ptr @seq_alloc_atomic(i64 33)
  call void @llvm.memcpy.p0.p0.i64(ptr align )" +
        std::to_string(alignment) +
        R"( %allocation, ptr align 1 %source, i64 33, i1 false)
  %count = call i64 @collect()
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %output, ptr align 1 %allocation, i64 %count, i1 false)
  ret void
}
)");
    ASSERT_NE(nullptr, optimized.module);
    EXPECT_EQ(0, countFixedAllocations(optimized.module.get(), 33));
    unsigned buffers = 0;
    for (auto &block : *optimized.module->getFunction("test")) {
      for (auto &instruction : block) {
        if (auto *buffer = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
          ++buffers;
          EXPECT_EQ(alignment, buffer->getAlign().value());
        }
      }
    }
    EXPECT_EQ(1u, buffers);
  }
}

TEST(LLVMOptimizationTest, ChecksAlignmentThroughAllocationUses) {
  struct Case {
    const char *name;
    const char *allocationAttributes;
    const char *reallocAttributes;
    const char *use;
    unsigned heapAllocations;
    const char *observedPointer = "%allocation";
    const char *reallocParameterAttributes = "";
    const char *allocationCallAttributes = "";
    const char *afterCopy = "";
  };
  const Case cases[] = {
      {"ordinary", "", "", "", 0},
      {"allocator_return", "align 32", "", "", 0},
      {"allocator_weak_return", "align 8", "", "", 0},
      {"memset", "", "",
       "call void @llvm.memset.p0.i64(ptr align 32 %allocation, i8 %byte, i64 %length, "
       "i1 false)\n",
       1},
      {"memcpy_destination", "", "",
       "call void @llvm.memcpy.p0.p0.i64(ptr align 32 %allocation, ptr %source, i64 "
       "%length, i1 false)\n",
       1},
      {"memcpy_source", "", "",
       "call void @llvm.memcpy.p0.p0.i64(ptr %output, ptr align 32 %allocation, i64 "
       "%length, i1 false)\n",
       1},
      {"memmove_destination", "", "",
       "call void @llvm.memmove.p0.p0.i64(ptr align 32 %allocation, ptr %source, i64 "
       "%length, i1 false)\n",
       1},
      {"memmove_source", "", "",
       "call void @llvm.memmove.p0.p0.i64(ptr %output, ptr align 32 %allocation, i64 "
       "%length, i1 false)\n",
       1},
      {"aligned_load", "", "",
       "%loaded = load i64, ptr %allocation, align 32\n"
       "store i64 %loaded, ptr %output, align 1\n",
       1},
      {"aligned_store", "", "", "store i64 %length, ptr %allocation, align 32\n", 1},
      {"constant_offset", "", "",
       "%offset = getelementptr i8, ptr %allocation, i64 8\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"strong_constant_offset", "", "",
       "%offset = getelementptr i8, ptr %allocation, i64 16\n"
       "store i64 %length, ptr %offset, align 16\n",
       0},
      {"dynamic_offset", "", "",
       "%offset = getelementptr i8, ptr %allocation, i64 %index\n"
       "store i8 %byte, ptr %offset, align 1\n",
       0},
      {"dynamic_integer_offset", "", "",
       "%offset = getelementptr i64, ptr %allocation, i64 %index\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_scaled_byte_offset", "", "",
       "%scaled = shl i64 %index, 3\n"
       "%offset = getelementptr i8, ptr %allocation, i64 %scaled\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_weak_scaled_byte_offset", "", "",
       "%scaled = shl i64 %index, 1\n"
       "%offset = getelementptr i8, ptr %allocation, i64 %scaled\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_masked_byte_offset", "", "",
       "%masked = and i64 %index, -8\n"
       "%offset = getelementptr i8, ptr %allocation, i64 %masked\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_strong_alignment", "", "",
       "%offset = getelementptr i64, ptr %allocation, i64 %index\n"
       "store i64 %length, ptr %offset, align 16\n",
       0},
      {"dynamic_byte_strong_alignment", "", "",
       "%offset = getelementptr i8, ptr %allocation, i64 %index\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_struct_field", "", "",
       "%offset = getelementptr {i64, i32}, ptr %allocation, i64 %index, i32 1\n"
       "store i8 %byte, ptr %offset, align 4\n",
       0},
      {"dynamic_misaligned_struct_field", "", "",
       "%offset = getelementptr {i32, i32}, ptr %allocation, i64 %index, i32 1\n"
       "store i8 %byte, ptr %offset, align 8\n",
       0},
      {"dynamic_memset", "", "",
       "%offset = getelementptr i64, ptr %allocation, i64 %index\n"
       "call void @llvm.memset.p0.i64(ptr align 8 %offset, i8 %byte, i64 %length, "
       "i1 false)\n",
       0},
      {"dynamic_realloc", "", "",
       "%offset = getelementptr i64, ptr %allocation, i64 %index\n"
       "%grown = call ptr @seq_realloc(ptr %offset, i64 64, i64 32)\n",
       1, "%grown"},
      {"ordinary_realloc", "", "",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n", 0,
       "%grown"},
      {"realloc_drops_initial_alignment", "align 32", "",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n"
       "%offset = getelementptr i8, ptr %grown, i64 16\n"
       "%loaded = load i8, ptr %offset, align 32\n"
       "store i8 %loaded, ptr %output, align 1\n",
       1, "%grown"},
      {"realloc_stronger_callsite_return", "", "",
       "%grown = call align 64 ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n", 0,
       "%grown"},
      {"realloc_stronger_callee_return", "", "align 64",
       "%grown = call align 8 ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n", 0,
       "%grown"},
      {"dynamic_realloc_use", "", "",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n"
       "%offset = getelementptr i64, ptr %grown, i64 %index\n"
       "store i64 %length, ptr %offset, align 8\n",
       0, "%grown"},
      {"chained_offset", "", "",
       "%first = getelementptr i8, ptr %allocation, i64 1\n"
       "%offset = getelementptr i8, ptr %first, i64 7\n"
       "store i64 %length, ptr %offset, align 8\n",
       0},
      {"dynamic_chained_offset", "", "",
       "%first = getelementptr i64, ptr %allocation, i64 %index\n"
       "%offset = getelementptr i8, ptr %first, i64 4\n"
       "store i8 %byte, ptr %offset, align 8\n",
       0},
      {"assume_alignment", "", "",
       "call void @llvm.assume(i1 true) [\"align\"(ptr %allocation, i64 32)]\n", 1},
      {"call_parameter", "", "", "", 1, "%allocation", "", "",
       "call void @seq_free(ptr align 32 %allocation)\n"},
      {"realloc_return", "", "align 32",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n"
       "%loaded = load i8, ptr %grown, align 1\n"
       "store i8 %loaded, ptr %output, align 1\n",
       0, "%grown"},
      {"realloc_use", "", "",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n"
       "call void @llvm.memset.p0.i64(ptr align 32 %grown, i8 %byte, i64 %length, i1 "
       "false)\n"
       "%loaded = load i8, ptr %grown, align 1\n"
       "store i8 %loaded, ptr %output, align 1\n",
       1, "%grown"},
      {"callsite_return", "", "", "", 0, "%allocation", "", "align 32"},
      {"callee_stronger_return", "align 32", "", "", 0, "%allocation", "", "align 8"},
      {"callee_parameter", "", "",
       "%grown = call ptr @seq_realloc(ptr %allocation, i64 64, i64 32)\n", 1, "%grown",
       "align 32"},
      {"address_space_cast", "", "",
       "%other = addrspacecast ptr %allocation to ptr addrspace(1)\n"
       "store i8 %byte, ptr addrspace(1) %other, align 1\n",
       1},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.name);
    auto optimized = compileAndOptimizeIR(
        std::string("declare noalias ") + test.allocationAttributes +
        " ptr @seq_alloc_atomic(i64)\ndeclare " + test.reallocAttributes +
        " ptr @seq_realloc(ptr " + test.reallocParameterAttributes + R"(, i64, i64)
declare void @seq_free(ptr)
declare i64 @collect()
declare void @llvm.assume(i1 noundef)
declare void @llvm.memset.p0.i64(ptr nocapture writeonly, i8, i64, i1 immarg)
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)
declare void @llvm.memmove.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define void @test(ptr %source, ptr %output, i64 %length, i64 %index, i8 %byte) {
entry:
  %allocation = call )" +
        test.allocationCallAttributes + R"( ptr @seq_alloc_atomic(i64 32)
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %allocation, ptr align 1 %source, i64 32, i1 false)
  %count = call i64 @collect()
)" + test.use +
        "call void @llvm.memcpy.p0.p0.i64(ptr align 1 %output, ptr align 1 " +
        test.observedPointer + ", i64 %count, i1 false)\n" + test.afterCopy +
        "ret void\n}\n");
    ASSERT_NE(optimized.module, nullptr);
    EXPECT_EQ(countFixedAllocations(optimized.module.get(), 32), test.heapAllocations);
    if (!test.heapAllocations) {
      for (auto &block : *optimized.module->getFunction("test")) {
        for (auto &instruction : block) {
          if (auto *buffer = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
            auto name = llvm::StringRef(test.name);
            if (name.starts_with("realloc_stronger_"))
              EXPECT_GE(buffer->getAlign().value(), 64u);
            else if (name == "allocator_return" || name == "callsite_return" ||
                     name == "callee_stronger_return" || name == "realloc_return")
              EXPECT_GE(buffer->getAlign().value(), 32u);
          }
        }
      }
    }
  }
}

TEST(LLVMOptimizationTest, PromotesAllocationsPassedToSafeCalls) {
  struct Case {
    const char *name;
    const char *declaration;
    const char *call;
    unsigned heapAllocations;
  };
  const Case cases[] = {
      {"safe", "declare void @consume(ptr nocapture) nofree",
       "call void @consume(ptr %allocation)", 0},
      {"parameter_nofree", "declare void @consume(ptr nocapture nofree)",
       "call void @consume(ptr %allocation)", 0},
      {"callsite_attributes", "declare void @consume(ptr)",
       "call void @consume(ptr nocapture nofree %allocation)", 0},
      {"tail", "declare void @consume(ptr nocapture) nofree",
       "tail call void @consume(ptr %allocation)", 0},
      {"scalar_result", "declare i64 @consume(ptr nocapture) nofree",
       "%result = call i64 @consume(ptr %allocation)\n"
       "store i64 %result, ptr %output, align 1",
       0},
      {"capture", "declare void @consume(ptr) nofree",
       "call void @consume(ptr %allocation)", 1},
      {"free", "declare void @consume(ptr nocapture)",
       "call void @consume(ptr %allocation)", 1},
      {"readonly", "declare void @consume(ptr readonly)",
       "call void @consume(ptr %allocation)", 1},
      {"pointer_result", "declare ptr @consume(ptr nocapture) nofree",
       "%result = call ptr @consume(ptr %allocation)\n"
       "store ptr %result, ptr %output, align 1",
       1},
      {"strong_alignment", "declare void @consume(ptr nocapture align 32) nofree",
       "call void @consume(ptr %allocation)", 1},
      {"weak_callsite_alignment",
       "declare void @consume(ptr nocapture align 32) nofree",
       "call void @consume(ptr align 8 %allocation)", 1},
      {"two_safe_arguments",
       "declare void @consume(ptr nocapture, ptr nocapture) nofree",
       "call void @consume(ptr %allocation, ptr %allocation)", 0},
      {"dynamic_argument", "declare void @consume(ptr nocapture align 8) nofree",
       "%offset = getelementptr i64, ptr %allocation, i64 %length\n"
       "call void @consume(ptr %offset)",
       0},
      {"misaligned_argument", "declare void @consume(ptr nocapture align 8) nofree",
       "%offset = getelementptr i8, ptr %allocation, i64 4\n"
       "call void @consume(ptr %offset)",
       0},
      {"second_argument_captures", "declare void @consume(ptr nocapture, ptr) nofree",
       "call void @consume(ptr %allocation, ptr %allocation)", 1},
      {"second_argument_frees",
       "declare void @consume(ptr nocapture nofree, ptr nocapture)",
       "call void @consume(ptr %allocation, ptr %allocation)", 1},
      {"operand_bundle", "declare void @consume(ptr nocapture) nofree",
       "call void @consume(ptr %allocation) [\"unknown\"(ptr %allocation)]", 1},
  };
  for (const auto &test : cases) {
    SCOPED_TRACE(test.name);
    auto optimized = compileAndOptimizeIR(
        std::string("declare noalias ptr @seq_alloc_atomic(i64)\n") + test.declaration +
        R"(
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define void @test(ptr %source, ptr %output, i64 %length) {
entry:
  %allocation = call ptr @seq_alloc_atomic(i64 32)
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %allocation, ptr align 1 %source, i64 32, i1 false)
)" + test.call +
        R"(
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %output, ptr align 1 %allocation, i64 %length, i1 false)
  ret void
}
)");
    ASSERT_NE(nullptr, optimized.module);
    EXPECT_EQ(test.heapAllocations, countFixedAllocations(optimized.module.get(), 32));
    if (!test.heapAllocations) {
      unsigned calls = 0;
      for (auto &block : *optimized.module->getFunction("test")) {
        for (auto &instruction : block) {
          auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
          if (call && call->getCalledFunction() &&
              call->getCalledFunction()->getName() == "consume") {
            ++calls;
            EXPECT_FALSE(call->isTailCall());
          }
        }
      }
      EXPECT_EQ(1u, calls);
    }
  }

  auto mandatoryTail = compileAndOptimizeIR(R"(
declare noalias ptr @seq_alloc_atomic(i64)
declare void @consume(ptr nocapture) nofree
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define void @test(ptr %source) {
entry:
  %allocation = call ptr @seq_alloc_atomic(i64 32)
  call void @llvm.memcpy.p0.p0.i64(ptr %allocation, ptr %source, i64 32, i1 false)
  musttail call void @consume(ptr %allocation)
  ret void
}
)");
  ASSERT_NE(nullptr, mandatoryTail.module);
  EXPECT_EQ(1, countFixedAllocations(mandatoryTail.module.get(), 32));
}

TEST(LLVMOptimizationTest, LowersExternalOwnershipAnnotations) {
  auto compiler = compileAndOptimize(R"(
@nocapture
@llvm_nocapture
@llvm_nofree
@C
def annotated_mutation(buffer: cobj, size: int) -> None:
    pass

@nocapture
@C
def codon_capture_contract(buffer: cobj) -> None:
    pass

@export
def invoke_contracts(buffer: cobj, size: int):
    annotated_mutation(buffer, size)
    codon_capture_contract(buffer)
)");
  auto *module = compiler->getLLVMVisitor()->getModule();
  auto *annotated = module->getFunction("annotated_mutation");
  ASSERT_NE(nullptr, annotated);
  EXPECT_TRUE(annotated->hasParamAttribute(0, llvm::Attribute::NoCapture));
  EXPECT_FALSE(annotated->hasParamAttribute(1, llvm::Attribute::NoCapture));
  EXPECT_TRUE(annotated->hasFnAttribute(llvm::Attribute::NoFree));
  EXPECT_FALSE(annotated->onlyReadsMemory());
  auto *codonOnly = module->getFunction("codon_capture_contract");
  ASSERT_NE(nullptr, codonOnly);
  EXPECT_FALSE(codonOnly->hasParamAttribute(0, llvm::Attribute::NoCapture));
  EXPECT_FALSE(codonOnly->hasFnAttribute(llvm::Attribute::NoFree));
}

TEST(LLVMOptimizationTest, PromotesNativeSortBuffers) {
  struct Case {
    const char *suffix;
    const char *type;
    unsigned alignment;
    bool nanLast;
  };
  const Case cases[] = {
      {"int16", "i16", 2, false},
      {"uint16", "u16", 2, false},
      {"int32", "i32", 4, false},
      {"uint32", "u32", 4, false},
      {"int64", "i64", 8, false},
      {"uint64", "u64", 8, false},
      {"uint128", "u128", 16, false},
      {"float32", "float32", 4, false},
      {"float64", "float", 8, false},
      {"float32_nan_last", "float32", 4, true},
      {"float64_nan_last", "float", 8, true},
  };
  ASSERT_EXIT(
      {
        std::string code = "from internal.sort import _try_native_sort\n";
        for (const auto &test : cases) {
          std::string type = test.type;
          code += std::string("@export\ndef sort_") + test.suffix +
                  "(index: int):\n    values = Ptr[" + type + "](4)\n";
          code += "    values[0] = " + type + "(3)\n";
          code += "    values[1] = " + type + "(1)\n";
          code += "    values[2] = " + type + "(4)\n";
          code += "    values[3] = " + type + "(2)\n";
          code += "    supported = _try_native_sort(values, 4, " +
                  std::string(test.nanLast ? "True" : "False") + ")\n";
          code += "    assert supported\n    return int(values[index & 3])\n";
        }
        code += "for index in range(4):\n";
        for (const auto &test : cases)
          code +=
              std::string("    assert sort_") + test.suffix + "(index) == index + 1\n";
        auto compiler = compileAndOptimize(code);
        auto *module = compiler->getLLVMVisitor()->getModule();
        auto heapAlignment = 2 * module->getDataLayout().getPointerSize(0);
        for (const auto &test : cases) {
          SCOPED_TRACE(test.suffix);
          auto *function = module->getFunction(std::string("sort_") + test.suffix);
          auto *native = module->getFunction(std::string("cnp_sort_") + test.suffix);
          ASSERT_NE(nullptr, function);
          ASSERT_NE(nullptr, native);
          EXPECT_TRUE(native->hasParamAttribute(0, llvm::Attribute::NoCapture));
          EXPECT_TRUE(native->hasFnAttribute(llvm::Attribute::NoFree));
          EXPECT_FALSE(native->onlyReadsMemory());
          unsigned allocations = 0;
          unsigned sorts = 0;
          unsigned stackBuffers = 0;
          for (auto &block : *function) {
            for (auto &instruction : block) {
              if (auto *buffer = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
                ++stackBuffers;
                EXPECT_GE(buffer->getAlign().value(), test.alignment);
                EXPECT_GE(buffer->getAlign().value(), heapAlignment);
              }
              auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
              auto *callee = call ? call->getCalledFunction() : nullptr;
              if (!callee)
                continue;
              allocations += callee->getName().starts_with("seq_alloc");
              if (callee == native) {
                ++sorts;
                EXPECT_FALSE(call->isTailCall());
              }
            }
          }
          EXPECT_EQ(1u, sorts);
          EXPECT_EQ(0u, allocations);
          EXPECT_GE(stackBuffers, 1u);
        }
        compiler->getLLVMVisitor()->run({"native_sort_stack_test.codon"});
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, PromotesFunctionLocalContainers) {
  struct Case {
    const char *name;
    unsigned maxDataAllocations;
    unsigned maxObjectAllocations = 0;
  };
  const Case cases[] = {
      {"local_list_index", 0},         {"local_list_loop", 0},
      {"local_list_append", 0},        {"local_list_grow", 4, 1},
      {"local_list_copy", 0},          {"local_list_sort", 0},
      {"local_list_comprehension", 2}, {"local_histogram", 0},
      {"local_array_index", 0},        {"local_array_loop", 0},
      {"local_array_view_index", 0},   {"local_array_view", 1},
      {"local_array_expression", 1},   {"local_object", 0},
      {"local_nested_object", 0},
  };
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
import numpy as np

@export
def local_list_index(value: int, index: int):
    values = [value, value + 1, value + 2, value + 3]
    values[index & 3] += 7
    return sum(values)

@export
def local_list_loop(value: int, limit: int):
    values = [value, value + 1, value + 2, value + 3]
    total = 0
    for offset in range(limit):
        slot = offset & 3
        values[slot] += offset
        total += values[slot]
    return total + sum(values)

@export
def local_list_append(value: int, index: int):
  values = [value]
  values.append(value + 1)
  values.append(value + 2)
  values.append(value + 3)
  values[index & 3] += 7
  return sum(values)

@export
def local_list_grow(value: int):
    values = [value]
    values.append(value + 1)
    values.extend([value + 2, value + 3])
    last = values.pop()
    return sum(values) + last

@export
def local_list_copy(value: int, index: int):
    values = [value, value + 1, value + 2, value + 3]
    copied = values[:]
    copied.reverse()
    copied[index & 3] += 7
    return sum(values) + sum(copied)

@export
def local_list_sort(value: int, index: int):
    values = [value + 3, value, value + 2, value + 1]
    values.sort()
    return values[index & 3]

@export
def local_list_comprehension(value: int, index: int):
    values = [value + offset for offset in range(8)]
    values[index & 7] += 7
    return sum(values)

@export
def local_histogram(data: bytes):
    counts = [0] * 32
    for value in data:
        counts[int(value) & 31] += 1
    return sum(count * count for count in counts)

@export
def local_array_index(value: int, index: int):
    values = np.zeros(8, dtype=np.int64)
    values[index & 7] = value
    return int(values.sum())

@export
def local_array_loop(value: int, limit: int):
    values = np.zeros(8, dtype=np.int64)
    for offset in range(limit):
        values[offset & 7] += value + offset
    return int(values.sum())

@export
def local_array_view_index(value: int, index: int):
  values = np.zeros((2, 4), dtype=np.int64)
  viewed = values.T
  viewed[index & 3, 1] = value
  total = 0
  for column in range(4):
    total += int(values[1, column])
  return total + int(viewed[index & 3, 1])

@export
def local_array_view(value: int, index: int):
    values = np.zeros((2, 4), dtype=np.int64)
    viewed = values.T
    viewed[index & 3, 1] = value
    return int(values.sum()) + int(viewed.sum())

@export
def local_array_expression(value: int, index: int):
    values = np.zeros(8, dtype=np.int64)
    values[index & 7] = value
    updated = values * 3 + 1
    return int(updated.sum()) + int(values.sum())

class LocalPair:
    first: int
    second: int

    def update(self, value: int):
        self.first += value
        self.second -= value

@export
def local_object(value: int, limit: int):
    pair = LocalPair(value, value + 1)
    alias = pair
    for offset in range(limit):
        alias.update(offset)
    return pair.first * 2 + alias.second

class LocalBuffer:
    values: list[int]

@export
def local_nested_object(value: int, index: int):
    buffer = LocalBuffer([value, value + 1, value + 2, value + 3])
    alias = buffer
    alias.values[index & 3] += 7
    return sum(buffer.values)

for value in (-3, 0, 11):
    for index in range(8):
        assert local_list_index(value, index) == 4 * value + 13
        assert local_list_append(value, index) == 4 * value + 13
        assert local_list_copy(value, index) == 8 * value + 19
        assert local_list_sort(value, index) == value + (index & 3)
        assert local_list_comprehension(value, index) == 8 * value + 35
        assert local_array_index(value, index) == value
        assert local_array_view_index(value, index) == 2 * value
        assert local_array_view(value, index) == 2 * value
        assert local_array_expression(value, index) == 4 * value + 8
        assert local_nested_object(value, index) == 4 * value + 13
    assert local_list_grow(value) == 4 * value + 6
    for limit in (0, 1, 19):
        expected = [value, value + 1, value + 2, value + 3]
        total = 0
        for offset in range(limit):
            slot = offset & 3
            expected[slot] += offset
            total += expected[slot]
        assert local_list_loop(value, limit) == total + sum(expected)
        assert local_array_loop(value, limit) == limit * value + limit * (limit - 1) // 2
        assert local_object(value, limit) == 3 * value + 1 + limit * (limit - 1) // 2
assert local_histogram(b"abracadabra") == 35
assert local_histogram(b"") == 0
)");
        auto *module = compiler->getLLVMVisitor()->getModule();
        for (const auto &test : cases) {
          SCOPED_TRACE(test.name);
          auto *function = module->getFunction(test.name);
          ASSERT_NE(nullptr, function);
          std::unordered_set<llvm::Function *> visited;
          unsigned dataAllocations = 0;
          unsigned objectAllocations = 0;
          std::function<void(llvm::Function *)> inspect = [&](llvm::Function *current) {
            if (!visited.insert(current).second)
              return;
            std::unordered_set<llvm::BasicBlock *> returning;
            std::vector<llvm::BasicBlock *> pending;
            for (auto &block : *current)
              if (llvm::isa<llvm::ReturnInst>(block.getTerminator()))
                pending.push_back(&block);
            while (!pending.empty()) {
              auto *block = pending.back();
              pending.pop_back();
              if (returning.insert(block).second)
                for (auto *predecessor : llvm::predecessors(block))
                  pending.push_back(predecessor);
            }
            for (auto &block : *current) {
              if (!returning.count(&block))
                continue;
              for (auto &instruction : block) {
                auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
                auto *callee = call ? call->getCalledFunction() : nullptr;
                if (!callee)
                  continue;
                if (callee->getName() == "seq_alloc_atomic" ||
                    callee->getName() == "seq_realloc") {
                  ++dataAllocations;
                } else if (callee->getName().starts_with("seq_alloc")) {
                  ++objectAllocations;
                } else {
                  inspect(callee);
                }
              }
            }
          };
          inspect(function);
          if (objectAllocations > test.maxObjectAllocations ||
              dataAllocations > test.maxDataAllocations)
            llvm::errs() << test.name << ": objects=" << objectAllocations
                         << ", data=" << dataAllocations << '\n'
                         << *function;
          EXPECT_LE(objectAllocations, test.maxObjectAllocations);
          EXPECT_LE(dataAllocations, test.maxDataAllocations);
        }
        compiler->getLLVMVisitor()->run({"local_containers_test.codon"});
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, AlignsDemotedAllocationsForGarbageCollection) {
  for (auto allocator : {"seq_alloc", "seq_alloc_atomic", "seq_alloc_uncollectable",
                         "seq_alloc_atomic_uncollectable"}) {
    SCOPED_TRACE(allocator);
    auto optimized = compileAndOptimizeIR(std::string("declare noalias ptr @") +
                                          allocator + R"((i64)
declare i64 @collect()
declare void @llvm.memcpy.p0.p0.i64(ptr nocapture writeonly, ptr nocapture readonly, i64, i1 immarg)

define i8 @test(ptr %source) {
entry:
  %allocation = call ptr @)" + allocator + R"((i64 17)
  call void @llvm.memcpy.p0.p0.i64(ptr align 1 %allocation, ptr align 1 %source, i64 17, i1 false)
  %index = call i64 @collect()
  %selected = getelementptr i8, ptr %allocation, i64 %index
  %result = load i8, ptr %selected, align 1
  ret i8 %result
}
)");
    ASSERT_NE(optimized.module, nullptr);
    auto *function = optimized.module->getFunction("test");
    ASSERT_NE(function, nullptr);
    auto pointerAlignment = optimized.module->getDataLayout().getPointerABIAlignment(0);
    bool atomic = llvm::StringRef(allocator).contains("atomic");
    unsigned stackAllocations = 0;
    for (auto &block : *function) {
      for (auto &instruction : block) {
        if (auto *allocation = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
          ++stackAllocations;
          EXPECT_EQ(allocation->getAlign().value(),
                    atomic ? 1u : pointerAlignment.value());
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
          auto *callee = call->getCalledFunction();
          EXPECT_FALSE(callee && callee->getName() == allocator);
        }
      }
    }
    EXPECT_EQ(stackAllocations, 1u);
  }
}

TEST(LLVMOptimizationTest, HoistsNonescapingPointerThroughAggregatePhi) {
  auto compiler =
      compileAndOptimize("PATH = 'allocation_phi_test.txt'\n"
                         "total = 0\n"
                         "with open(PATH, 'r', encoding='utf-8') as stream:\n"
                         "    while True:\n"
                         "        value = stream.read(65536)\n"
                         "        if not value:\n"
                         "            break\n"
                         "        total += len(value)\n"
                         "print(total)\n");

  auto *module = compiler->getLLVMVisitor()->getModule();
  EXPECT_GT(countFixedAllocations(module, 65536), 0);
  EXPECT_EQ(1, countLazyFixedAllocationCaches(module, 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistEscapingPointerThroughAggregatePhi) {
  auto compiler =
      compileAndOptimize("PATH = 'allocation_phi_test.txt'\n"
                         "chunks = List[str]()\n"
                         "with open(PATH, 'r', encoding='utf-8') as stream:\n"
                         "    while True:\n"
                         "        value = stream.read(65536)\n"
                         "        if not value:\n"
                         "            break\n"
                         "        chunks.append(value)\n"
                         "print(len(chunks))\n");

  auto *module = compiler->getLLVMVisitor()->getModule();
  EXPECT_GT(countFixedAllocations(module, 65536, /*inLoopOnly=*/true), 0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(module, 65536));
}

TEST(LLVMOptimizationTest, ResetsLazyAllocationCacheForEachOuterIteration) {
  for (bool freed : {false, true}) {
    SCOPED_TRACE(freed);
    auto optimized = compileAndOptimizeIR(std::string(R"(
declare noalias ptr @seq_alloc_atomic(i64)
declare void @seq_free(ptr) nounwind
declare i8 @read(ptr nocapture) nofree memory(read)

define i64 @test(i64 %limit, i64 %count) {
entry:
  br label %outer
outer:
  %size = phi i64 [ 2, %entry ], [ %next.size, %outer.latch ]
  %total = phi i64 [ 0, %entry ], [ %subtotal, %outer.latch ]
  br label %inner
inner:
  %index = phi i64 [ 0, %outer ], [ %next.index, %inner.latch ]
  %subtotal = phi i64 [ %total, %outer ], [ %updated, %inner.latch ]
  %done = icmp eq i64 %index, %count
  br i1 %done, label %outer.latch, label %body
body:
  %parity = and i64 %index, 1
  %allocate = icmp eq i64 %parity, 0
  br i1 %allocate, label %allocation, label %inner.latch
allocation:
  %buffer = call ptr @seq_alloc_atomic(i64 %size)
  store i8 42, ptr %buffer
  %value = call i8 @read(ptr %buffer)
)") + (freed ? "  call void @seq_free(ptr %buffer)\n" : "") +
                                          R"(
  %extended = zext i8 %value to i64
  %sum = add i64 %subtotal, %extended
  br label %inner.latch
inner.latch:
  %updated = phi i64 [ %subtotal, %body ], [ %sum, %allocation ]
  %next.index = add i64 %index, 1
  br label %inner
outer.latch:
  %next.size = add i64 %size, 1
  %finished = icmp eq i64 %next.size, %limit
  br i1 %finished, label %exit, label %outer
exit:
  ret i64 %subtotal
}
)");
    ASSERT_NE(nullptr, optimized.module);
    auto *function = optimized.module->getFunction("test");
    ASSERT_NE(nullptr, function);
    llvm::DominatorTree dominators(*function);
    llvm::LoopInfo loops(dominators);
    unsigned caches = 0;
    for (auto &block : *function) {
      auto *loop = loops.getLoopFor(&block);
      if (!loop || loop->getLoopDepth() != 2 || loop->getHeader() != &block)
        continue;
      for (auto &phi : block.phis()) {
        if (!phi.getType()->isPointerTy())
          continue;
        ++caches;
        auto *initial = phi.getIncomingValueForBlock(loop->getLoopPreheader());
        EXPECT_TRUE(llvm::isa<llvm::ConstantPointerNull>(initial));
      }
    }
    EXPECT_EQ(1, caches);
    unsigned releases = 0;
    for (auto &block : *function) {
      for (auto &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        auto *callee = call ? call->getCalledFunction() : nullptr;
        if (callee && callee->getName() == "seq_free") {
          // Loop unswitching may retain a free(NULL) on the zero-trip path.
          releases += !llvm::isa<llvm::ConstantPointerNull>(call->getArgOperand(0));
          auto *loop = loops.getLoopFor(&block);
          ASSERT_NE(nullptr, loop);
          EXPECT_EQ(1, loop->getLoopDepth());
        }
      }
    }
    EXPECT_EQ(freed ? 1u : 0u, releases);
  }
}

TEST(LLVMOptimizationTest, HoistsAndReleasesFreedLoopAllocation) {
  auto optimized = compileAndOptimizeIR(
      makeAllocationLoopIR("declare {} @seq_free(ptr) nounwind\n"
                           "declare i8 @read(ptr nocapture) nofree memory(read)\n",
                           "  store i8 42, ptr %allocation\n"
                           "  %value = call i8 @read(ptr %allocation)\n"
                           "  call {} @seq_free(ptr %allocation)\n"));

  ASSERT_NE(nullptr, optimized.module);
  auto *function = optimized.module->getFunction("test");
  ASSERT_NE(nullptr, function);
  llvm::DominatorTree dominators(*function);
  llvm::LoopInfo loops(dominators);
  unsigned releases = 0;
  for (auto &block : *function) {
    for (auto &instruction : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      auto *callee = call ? call->getCalledFunction() : nullptr;
      if (callee && callee->getName() == "seq_free") {
        ++releases;
        EXPECT_EQ(nullptr, loops.getLoopFor(&block));
      }
    }
  }
  EXPECT_EQ(1, releases);
  EXPECT_EQ(1, countFixedAllocations(optimized.module.get(), 65536));
  EXPECT_TRUE(countFixedAllocations(optimized.module.get(), 65536, true) == 0 ||
              countLazyFixedAllocationCaches(optimized.module.get(), 65536) == 1);
}

TEST(LLVMOptimizationTest, HoistsFreedAllocationWithConditionalUseAndEarlyExit) {
  auto optimized = compileAndOptimizeIR(R"(
declare noalias ptr @seq_alloc_atomic(i64)
declare void @seq_free(ptr) nounwind
declare i8 @read(ptr nocapture) nofree memory(read)
declare void @early_exit()

define i64 @test(i64 %count, i64 %stop) {
entry:
  br label %header
header:
  %index = phi i64 [ 0, %entry ], [ %next, %latch ]
  %total = phi i64 [ 0, %entry ], [ %updated, %latch ]
  %done = icmp eq i64 %index, %count
  br i1 %done, label %exit, label %body
body:
  %parity = and i64 %index, 1
  %allocate = icmp eq i64 %parity, 1
  br i1 %allocate, label %allocation, label %latch
allocation:
  %buffer = call ptr @seq_alloc_atomic(i64 65536)
  store i8 42, ptr %buffer
  %value = call i8 @read(ptr %buffer)
  call void @seq_free(ptr nonnull %buffer)
  %extended = zext i8 %value to i64
  %sum = add i64 %total, %extended
  %finish = icmp eq i64 %index, %stop
  br i1 %finish, label %early, label %latch
latch:
  %updated = phi i64 [ %total, %body ], [ %sum, %allocation ]
  %next = add i64 %index, 1
  br label %header
early:
  call void @early_exit()
  ret i64 %sum
exit:
  ret i64 %total
}
)");
  ASSERT_NE(nullptr, optimized.module);
  auto *function = optimized.module->getFunction("test");
  ASSERT_NE(nullptr, function);
  llvm::DominatorTree dominators(*function);
  llvm::LoopInfo loops(dominators);
  unsigned releases = 0;
  for (auto &block : *function) {
    for (auto &instruction : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      auto *callee = call ? call->getCalledFunction() : nullptr;
      if (callee && callee->getName() == "seq_free") {
        ++releases;
        EXPECT_EQ(nullptr, loops.getLoopFor(&block));
      }
    }
  }
  EXPECT_GE(releases, 1u);
  EXPECT_EQ(1, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistMixedOwnerFree) {
  auto optimized = compileAndOptimizeIR(
      makeAllocationLoopIR("declare void @seq_free(ptr) nounwind\n"
                           "declare ptr @other()\n"
                           "declare i1 @choose()\n"
                           "declare i8 @read(ptr nocapture) nofree memory(read)\n",
                           "  store i8 42, ptr %allocation\n"
                           "  %value = call i8 @read(ptr %allocation)\n"
                           "  %other = call ptr @other()\n"
                           "  %choose = call i1 @choose()\n"
                           "  %owner = select i1 %choose, ptr %allocation, ptr %other\n"
                           "  call void @seq_free(ptr %owner)\n"));
  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536, true), 0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistEscapingFreedAllocation) {
  auto optimized = compileAndOptimizeIR(
      makeAllocationLoopIR("@escaped = global ptr null\n"
                           "declare void @seq_free(ptr) nounwind\n"
                           "declare i8 @read(ptr nocapture) nofree memory(read)\n",
                           "  store ptr %allocation, ptr @escaped\n"
                           "  %value = call i8 @read(ptr %allocation)\n"
                           "  call void @seq_free(ptr %allocation)\n"));
  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536, true), 0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistFreeAcrossExceptionalExit) {
  auto optimized = compileAndOptimizeIR(R"(
declare noalias ptr @seq_alloc_atomic(i64)
declare void @seq_free(ptr) nounwind
declare i8 @read(ptr nocapture) nofree
declare void @cleanup() nounwind
declare i32 @__gxx_personality_v0(...)

define i64 @test(i64 %count) personality ptr @__gxx_personality_v0 {
entry:
  br label %header
header:
  %index = phi i64 [ 0, %entry ], [ %next, %normal ]
  %total = phi i64 [ 0, %entry ], [ %updated, %normal ]
  %done = icmp eq i64 %index, %count
  br i1 %done, label %exit, label %body
body:
  %allocation = call ptr @seq_alloc_atomic(i64 65536)
  %value = invoke i8 @read(ptr %allocation) to label %normal unwind label %unwind
normal:
  call void @seq_free(ptr %allocation)
  %extended = zext i8 %value to i64
  %updated = add i64 %total, %extended
  %next = add i64 %index, 1
  br label %header
unwind:
  %exception = landingpad { ptr, i32 } cleanup
  call void @cleanup()
  resume { ptr, i32 } %exception
exit:
  ret i64 %total
}
)");
  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536, true), 0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, ExecutesHoistedFreedLoopAllocations) {
  ASSERT_EXIT(
      {
        auto compiler = compileAndOptimize(R"(
from internal.gc import free

@C
def GC_get_total_bytes() -> int:
  pass

@noinline
def touch(buffer: Ptr[byte], size: int, value: int):
  for offset in range(size):
    buffer[offset] = byte(value + offset)
  return int(buffer[0]) + int(buffer[size - 1])

@noinline
def exercise(limit: int, count: int, stop: int, skip: bool):
  total = 0
  for outer in range(limit):
    size = (outer + 1) * 4096
    for inner in range(count):
      if skip or inner % 2 == 0:
        continue
      buffer = Ptr[byte](size)
      total += touch(buffer, size, outer + inner)
      free(buffer.as_byte())
      if inner == stop:
        return total
  return total

def expected(limit: int, count: int, stop: int, skip: bool):
  total = 0
  for outer in range(limit):
    for inner in range(count):
      if skip or inner % 2 == 0:
        continue
      total += ((outer + inner) & 255) + ((outer + inner - 1) & 255)
      if inner == stop:
        return total
  return total

for count in (0, 1, 8):
  for stop in (-1, 3):
    for skip in (False, True):
      assert exercise(8, count, stop, skip) == expected(8, count, stop, skip)

before = GC_get_total_bytes()
result = exercise(8, 128, -1, False)
allocated = GC_get_total_bytes() - before
assert result == expected(8, 128, -1, False)
assert 0 < allocated < 1024 * 1024
)");
        compiler->getLLVMVisitor()->run({"allocation_free_test.codon"});
        std::_Exit(HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(LLVMOptimizationTest, HoistsAllocationPassedToMetadataOnlyHelper) {
  auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(R"(
declare i8 @observe_size(i64)
declare i8 @read(ptr nocapture) nofree

define i8 @metadata({ { ptr, i64 }, i64 } %descriptor) noinline {
  %nested = extractvalue { { ptr, i64 }, i64 } %descriptor, 0
  %size = extractvalue { ptr, i64 } %nested, 1
  %result = call i8 @observe_size(i64 %size)
  ret i8 %result
}
)",
                                                             R"(
  %descriptor = insertvalue { { ptr, i64 }, i64 } zeroinitializer, ptr %allocation, 0, 0
  %sized = insertvalue { { ptr, i64 }, i64 } %descriptor, i64 %index, 0, 1
  %metadata = call i8 @metadata({ { ptr, i64 }, i64 } %sized)
  %byte = call i8 @read(ptr %allocation)
  %value = add i8 %metadata, %byte
)"));
  ASSERT_NE(nullptr, optimized.module);
  EXPECT_EQ(1, countFixedAllocations(optimized.module.get(), 65536));
  EXPECT_TRUE(countFixedAllocations(optimized.module.get(), 65536,
                                    /*inLoopOnly=*/true) == 0 ||
              countLazyFixedAllocationCaches(optimized.module.get(), 65536) == 1);
}

TEST(LLVMOptimizationTest, HoistsMetadataFieldsThroughAggregateHelpers) {
  auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(R"(
declare i8 @observe_size(i64)
declare i8 @read(ptr nocapture) nofree
declare void @escape_descriptor({ ptr, i64 })

define i8 @metadata_leaf({ ptr, i64 } %descriptor) noinline optnone {
  %cleared = insertvalue { ptr, i64 } %descriptor, ptr null, 0
  call void @escape_descriptor({ ptr, i64 } %cleared)
  %size = extractvalue { ptr, i64 } %descriptor, 1
  %result = call i8 @observe_size(i64 %size)
  ret i8 %result
}

define i8 @metadata({ { ptr, i64 }, i64 } %descriptor, i1 %choose) noinline optnone {
entry:
  %frozen = freeze { { ptr, i64 }, i64 } %descriptor
  %selected = select i1 %choose, { { ptr, i64 }, i64 } %frozen,
                                { { ptr, i64 }, i64 } zeroinitializer
  br i1 %choose, label %first, label %second
first:
  br label %merge
second:
  br label %merge
merge:
  %merged = phi { { ptr, i64 }, i64 } [ %selected, %first ], [ %descriptor, %second ]
  %nested = extractvalue { { ptr, i64 }, i64 } %merged, 0
  %result = call i8 @metadata_leaf({ ptr, i64 } %nested)
  ret i8 %result
}
)",
                                                             R"(
  %descriptor = insertvalue { { ptr, i64 }, i64 } zeroinitializer, ptr %allocation, 0, 0
  %sized = insertvalue { { ptr, i64 }, i64 } %descriptor, i64 %index, 0, 1
  %choose = icmp eq i64 %index, 0
  %metadata = call i8 @metadata({ { ptr, i64 }, i64 } %sized, i1 %choose)
  %byte = call i8 @read(ptr %allocation)
  %value = add i8 %metadata, %byte
)"));
  ASSERT_NE(nullptr, optimized.module);
  EXPECT_EQ(1, countFixedAllocations(optimized.module.get(), 65536));
  EXPECT_TRUE(countFixedAllocations(optimized.module.get(), 65536,
                                    /*inLoopOnly=*/true) == 0 ||
              countLazyFixedAllocationCaches(optimized.module.get(), 65536) == 1);
}

TEST(LLVMOptimizationTest, DoesNotHoistUsedAggregateFields) {
  const char *bodies[] = {
      "store { ptr, i64 } %descriptor, ptr @escaped_descriptor\n",
      "%pointer = extractvalue { ptr, i64 } %descriptor, 0\n"
      "store ptr %pointer, ptr @escaped\n",
      "%pointer = extractvalue { ptr, i64 } %descriptor, 0\n"
      "call void @seq_free(ptr %pointer)\n",
      "call void @unknown({ ptr, i64 } %descriptor)\n",
      "%returned = call { ptr, i64 } @identity({ ptr, i64 } %descriptor)\n"
      "call void @unknown({ ptr, i64 } %returned)\n",
      "%indirect = load ptr, ptr @callee\n"
      "call void %indirect({ ptr, i64 } %descriptor)\n",
      "%again = call i1 @choose()\n"
      "br i1 %again, label %recurse, label %capture\n"
      "recurse:\n"
      "%recursive = call i8 @metadata({ ptr, i64 } %descriptor)\n"
      "ret i8 %recursive\n"
      "capture:\n"
      "call void @unknown({ ptr, i64 } %descriptor)\n",
      "call void @variadic(i64 0, { ptr, i64 } %descriptor)\n",
      "%weak = call i8 @replaceable({ ptr, i64 } %descriptor)\n",
      "call void @bundle() [ \"unknown\"({ ptr, i64 } %descriptor) ]\n"};
  for (auto *body : bodies) {
    SCOPED_TRACE(body);
    auto declarations = std::string(R"(
@escaped = global ptr null
@escaped_descriptor = global { ptr, i64 } zeroinitializer
@callee = external global ptr
declare void @seq_free(ptr)
declare void @unknown({ ptr, i64 })
declare void @variadic(i64, ...)
declare void @bundle()
declare i1 @choose()
declare i8 @read(ptr nocapture) nofree
define { ptr, i64 } @identity({ ptr, i64 } %descriptor) noinline optnone {
  ret { ptr, i64 } %descriptor
}
define weak i8 @replaceable({ ptr, i64 } %descriptor) noinline optnone {
  ret i8 0
}
define i8 @metadata({ ptr, i64 } %descriptor) noinline optnone {
)") + body + "ret i8 1\n}\n";
    auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(declarations, R"(
  %descriptor = insertvalue { ptr, i64 } zeroinitializer, ptr %allocation, 0
  %sized = insertvalue { ptr, i64 } %descriptor, i64 %index, 1
  %metadata = call i8 @metadata({ ptr, i64 } %sized)
  %byte = call i8 @read(ptr %allocation)
  %value = add i8 %metadata, %byte
)"));
    ASSERT_NE(nullptr, optimized.module);
    EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536,
                                    /*inLoopOnly=*/true),
              0);
    EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
  }
}

TEST(LLVMOptimizationTest, DoesNotHoistReadonlyCallWithoutNoCapture) {
  auto optimized = compileAndOptimizeIR(
      makeAllocationLoopIR("declare i8 @read_and_capture(ptr) nofree memory(read)\n",
                           "  %value = call i8 @read_and_capture(ptr %allocation)\n"));

  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536,
                                  /*inLoopOnly=*/true),
            0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistCallWithoutNoFree) {
  auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(
      "declare i8 @read_and_maybe_free(ptr nocapture)\n",
      "  %value = call i8 @read_and_maybe_free(ptr %allocation)\n"));

  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536,
                                  /*inLoopOnly=*/true),
            0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistPointerReturnedThroughAggregate) {
  auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(
      "@escaped = global ptr null\n"
      "declare { ptr, i8 } @return_and_read(ptr) nofree memory(read)\n",
      "  %result = call { ptr, i8 } @return_and_read(ptr %allocation)\n"
      "  %returned = extractvalue { ptr, i8 } %result, 0\n"
      "  store ptr %returned, ptr @escaped\n"
      "  %value = extractvalue { ptr, i8 } %result, 1\n"));

  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536,
                                  /*inLoopOnly=*/true),
            0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DoesNotHoistReallocatedPointer) {
  auto optimized = compileAndOptimizeIR(makeAllocationLoopIR(
      "declare ptr @seq_realloc(ptr, i64, i64)\n"
      "declare i8 @read(ptr nocapture) nofree memory(read)\n",
      "  %resized = call ptr @seq_realloc(ptr %allocation, i64 131072, i64 65536)\n"
      "  %value = call i8 @read(ptr %resized)\n"));

  ASSERT_NE(nullptr, optimized.module);
  EXPECT_GT(countFixedAllocations(optimized.module.get(), 65536,
                                  /*inLoopOnly=*/true),
            0);
  EXPECT_EQ(0, countLazyFixedAllocationCaches(optimized.module.get(), 65536));
}

TEST(LLVMOptimizationTest, DisablesExceptionPads) {
  ASSERT_EXIT(
      {
        for (bool debug : {false, true}) {
          auto options = Options::getDefault("build/codon_test");
          options->debug = debug;
          options->standalone = true;
          options->noexc = true;
          Compiler compiler(*options);
          llvm::cantFail(compiler.parseCode("no_exceptions.codon", R"(
@export
def no_exceptions(value: int):
    try:
        return 8 // value
    except ZeroDivisionError:
        return -1
    finally:
        value += 1
)"));
          llvm::cantFail(compiler.compile());
          auto *module = compiler.getLLVMVisitor()->getModule();
          EXPECT_FALSE(llvm::verifyModule(*module, &llvm::errs()));
          auto *function = module->getFunction("no_exceptions");
          ASSERT_NE(function, nullptr);
          EXPECT_FALSE(function->hasPersonalityFn());
          for (auto &block : *function)
            for (auto &instruction : block) {
              EXPECT_FALSE(instruction.isEHPad());
              EXPECT_FALSE(llvm::isa<llvm::InvokeInst>(instruction));
            }
        }
        std::_Exit(testing::Test::HasFailure() ? EXIT_FAILURE : EXIT_SUCCESS);
      },
      testing::ExitedWithCode(EXIT_SUCCESS), "");
}

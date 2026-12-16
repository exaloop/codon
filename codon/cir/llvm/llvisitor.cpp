// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "llvisitor.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fmt/args.h>
#include <utility>

#ifdef _WIN32
#include <process.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif


#include "codon/cir/dsl/codegen.h"
#include "codon/cir/llvm/optimize.h"
#include "codon/cir/module.h"
#include "codon/cir/util/irtools.h"
#include "codon/compiler/debug_listener.h"
#include "codon/compiler/memory_manager.h"
#include "codon/parser/common.h"
#include "codon/parser/cache.h"
#include "codon/runtime/lib.h"
#include "codon/util/compile_profile.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/IR/PassTimingInfo.h"
#include "llvm/Support/Timer.h"
#include "codon/runtime/rtti.h"
#include "codon/util/common.h"

namespace codon {
namespace ir {
namespace {
const std::string LLVM_MEMORY_NONE_ATTR =
    ast::getMangledFunc("std.internal.attributes", "llvm_memory_none");
const std::string LLVM_NO_CAPTURE_ATTR =
    ast::getMangledFunc("std.internal.attributes", "llvm_nocapture");
const std::string LLVM_NO_FREE_ATTR =
    ast::getMangledFunc("std.internal.attributes", "llvm_nofree");
const std::string LLVM_C_CALL_ATTR =
    ast::getMangledFunc("std.internal.attributes", "llvm_c_call");
const std::string LLVM_HEAP_ACCESS_ATTR =
    ast::getMangledFunc("std.internal.attributes", "llvm_heap_access");

const std::string MAIN_UNCLASH = ".main.unclash";
const std::string MAIN_CTOR = ".main.ctor";
} // namespace

llvm::DIFile *LLVMVisitor::DebugInfo::getFile(const std::string &path) {
  if (auto it = fileCache.find(path); it != fileCache.end())
    return it->second;
  std::string filename;
  std::string directory;
  auto pos = path.find_last_of("/");
  if (pos != std::string::npos) {
    filename = path.substr(pos + 1);
    directory = path.substr(0, pos);
  } else {
    filename = path;
    directory = ".";
  }
  auto *f = builder->createFile(filename, directory);
  fileCache.emplace(path, f);
  return f;
}

std::string LLVMVisitor::getGlobalCtorName() { return MAIN_CTOR; }

std::string LLVMVisitor::getNameForFunction(const Func *x) {
  if (isA<ExternalFunc>(x) || util::isExport(x)) {
    return x->getUnmangledName();
  } else if (util::isGPUKernel(x)) {
    return x->getName();
  } else {
    return x->referenceString();
  }
}

std::string LLVMVisitor::getNameForVar(const Var *x) {
  if (auto *f = cast<Func>(x))
    return getNameForFunction(f);

  auto name = x->getName();
  if (x->isExternal()) {
    return name;
  } else {
    // ".Lxxx" is a linker-local name, so add an underscore if needed
    return ((!name.empty() && name[0] == 'L') ? "._" : ".") + name;
  }
}

std::string LLVMVisitor::getLLVMNameForFunction(const Func *function) {
  if (options->jit && needsWinExportWrapper(function))
    return getNameForFunction(function) + ".codon";
  if (options->jit || isA<ExternalFunc>(function) || util::isExport(function) ||
      util::isGPUKernel(function))
    return getNameForFunction(function);
  auto existing = functionNames.find(function->getId());
  if (existing != functionNames.end())
    return existing->second;

  const auto &base = function->getName();
  auto name = base + "." + std::to_string(functionNameCounts[base]++);
  functionNames.emplace(function->getId(), name);
  return name;
}

LLVMVisitor::LLVMVisitor(Options *options)
    : util::ConstVisitor(), options(options),
      context(std::make_unique<llvm::LLVMContext>()), M(),
      B(std::make_unique<llvm::IRBuilder<>>(*context)), func(nullptr), block(nullptr),
      value(nullptr), vars(), funcs(), coro(), loops(), trycatch(), finally(),
      catches(), db(), plugins(nullptr) {
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();

  // Initialize passes
  auto &registry = *llvm::PassRegistry::getPassRegistry();
  llvm::initializeCore(registry);
  llvm::initializeScalarOpts(registry);
  llvm::initializeVectorization(registry);
  llvm::initializeIPO(registry);
  llvm::initializeAnalysis(registry);
  llvm::initializeTransformUtils(registry);
  llvm::initializeInstCombine(registry);
  llvm::initializeTarget(registry);

  llvm::initializeExpandLargeDivRemLegacyPassPass(registry);
  llvm::initializeExpandLargeFpConvertLegacyPassPass(registry);
  llvm::initializeExpandMemCmpLegacyPassPass(registry);
  llvm::initializeScalarizeMaskedMemIntrinLegacyPassPass(registry);
  llvm::initializeSelectOptimizePass(registry);
  llvm::initializeCallBrPreparePass(registry);
  llvm::initializeCodeGenPrepareLegacyPassPass(registry);
  llvm::initializeAtomicExpandLegacyPass(registry);
  llvm::initializeWinEHPreparePass(registry);
  llvm::initializeDwarfEHPrepareLegacyPassPass(registry);
  llvm::initializeSafeStackLegacyPassPass(registry);
  llvm::initializeSjLjEHPreparePass(registry);
  llvm::initializePreISelIntrinsicLoweringLegacyPassPass(registry);
  llvm::initializeGlobalMergePass(registry);
  llvm::initializeIndirectBrExpandLegacyPassPass(registry);
  llvm::initializeInterleavedLoadCombinePass(registry);
  llvm::initializeInterleavedAccessPass(registry);
  llvm::initializePostInlineEntryExitInstrumenterPass(registry);
  llvm::initializeUnreachableBlockElimLegacyPassPass(registry);
  llvm::initializeExpandReductionsPass(registry);
  llvm::initializeWasmEHPreparePass(registry);
  llvm::initializeWriteBitcodePassPass(registry);
  llvm::initializeReplaceWithVeclibLegacyPass(registry);
  llvm::initializeJMCInstrumenterPass(registry);
}

void LLVMVisitor::registerGlobal(const Var *var) {
  if (!var->isGlobal())
    return;

  if (auto *f = cast<Func>(var)) {
    if (auto *internal = cast<InternalFunc>(f); internal && internal->isTypeQuery())
      return;
    auto *function = makeLLVMFunction(f);
    insertFunc(f, function);
    if (auto *internal = cast<InternalFunc>(f)) {
      if (internal->getIntrinsic() == InternalFunc::Intrinsic::VIRTUAL_LOOKUP)
        virtualLookupTypes[function] = cast<RefType>(internal->getIntrinsicType());
    }
  } else {
    auto *llvmType = getLLVMType(var->getType());
    if (!isStorableType(llvmType)) {
      insertVar(var, getDummyValue(llvmType));
    } else {
      bool external = var->isExternal();
      bool tls = var->isThreadLocal();
      auto linkage = (options->jit || external) ? llvm::GlobalValue::ExternalLinkage
                                                : llvm::GlobalValue::PrivateLinkage;
      auto *storage = new llvm::GlobalVariable(
          *M, llvmType, /*isConstant=*/false, linkage,
          external ? nullptr : llvm::Constant::getNullValue(llvmType),
          getNameForVar(var));
      insertVar(var, storage);

      if (external) {
        if (options->jit) {
          storage->setDSOLocal(true);
        } else {
          storage->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Local);
          if (options->pyext &&
              llvm::Triple(M->getTargetTriple()).isWindowsMSVCEnvironment())
            storage->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
        }
      } else if (options->debug &&
                 !(tls && llvm::Triple(M->getTargetTriple()).isOSWindows())) {
        // debug info
        // CodeView cannot describe LLVM's emulated TLS storage. Referring to the
        // original TLS symbol leaves an undefined assembler label on COFF.
        auto *srcInfo = getSrcInfo(var);
        auto *file = db.getFile(srcInfo->file);
        auto *scope = db.unit;
        auto *debugVar = db.builder->createGlobalVariableExpression(
            scope, getDebugNameForVariable(var), var->getName(), file, srcInfo->line,
            getDIType(var->getType()), !var->isExternal());
        storage->addDebugInfo(debugVar);
      }

      if (tls)
        storage->setThreadLocal(true);
    }
  }
}

llvm::Value *LLVMVisitor::getVar(const Var *var) {
  auto it = vars.find(var->getId());
  if (options->jit && var->isGlobal()) {
    if (it != vars.end()) {
      if (!it->second) { // if value is null, it's from another module
        // see if it's in the module already
        auto name = var->getName();
        auto privName = getNameForVar(var);
        if (auto *global = M->getNamedValue(privName))
          return global;

        auto *llvmType = getLLVMType(var->getType());
        auto *storage = new llvm::GlobalVariable(*M, llvmType, /*isConstant=*/false,
                                                 llvm::GlobalValue::ExternalLinkage,
                                                 /*Initializer=*/nullptr, privName);
        storage->setExternallyInitialized(true);

        // debug info
        if (options->debug) {
          auto *srcInfo = getSrcInfo(var);
          auto *file = db.getFile(srcInfo->file);
          auto *scope = db.unit;
          auto *debugVar = db.builder->createGlobalVariableExpression(
              scope, getDebugNameForVariable(var), name, file, srcInfo->line,
              getDIType(var->getType()),
              /*IsLocalToUnit=*/true);
          storage->addDebugInfo(debugVar);
        }
        insertVar(var, storage);
        return storage;
      }
    } else {
      registerGlobal(var);
      it = vars.find(var->getId());
      return it->second;
    }
  }
  return (it != vars.end()) ? it->second : nullptr;
}

llvm::Function *LLVMVisitor::getFunc(const Func *func) {
  auto it = funcs.find(func->getId());
  if (auto *internal = cast<InternalFunc>(func);
      internal && internal->isTypeQuery() && (it == funcs.end() || !it->second)) {
    // Direct queries never need an LLVM function. Materialize a wrapper only
    // when its address is used, without changing the caller's insertion point.
    auto *wrapper = makeLLVMFunction(internal);
    wrapper->setLinkage(llvm::GlobalValue::PrivateLinkage);
    wrapper->addFnAttr(llvm::Attribute::AlwaysInline);
    wrapper->setDoesNotAccessMemory();
    wrapper->setDoesNotThrow();
    wrapper->setWillReturn();
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(*context, "entry", wrapper));
    builder.CreateRet(codegenTypeQuery(internal));
    funcs[func->getId()] = wrapper;
    return wrapper;
  }
  if (options->jit) {
    if (it != funcs.end()) {
      if (!it->second) { // if value is null, it's from another module
        // see if it's in the module already
        const std::string name = getLLVMNameForFunction(func);
        if (auto *g = M->getFunction(name))
          return g;

        // Reuse native import signatures, without re-emitting earlier LLVM
        // bodies or attaching their definition's debug metadata to a declaration.
        auto *g = makeLLVMFunction(func, /*declarationOnly=*/true);
        funcs[func->getId()] = g;
        return g;
      }
    } else {
      registerGlobal(func);
      it = funcs.find(func->getId());
      return it->second;
    }
  }
  return (it != funcs.end()) ? it->second : nullptr;
}

namespace {
void setModuleTarget(llvm::Module &module, const Options &options) {
  std::string err;
  auto builder = llvm::EngineBuilder();
  builder.setErrorStr(&err);
  builder.setMArch(options.march);
  builder.setMCPU(options.mcpu);
  builder.setMAttrs(options.mattrs);
  std::unique_ptr<llvm::TargetMachine> target(builder.selectTarget());
  if (!target) {
    compilationError(err.empty() ? "could not select LLVM target" : err);
  }
  module.setTargetTriple(target->getTargetTriple().str());
  module.setDataLayout(target->createDataLayout());
}
} // namespace

std::unique_ptr<llvm::Module> LLVMVisitor::makeModule(llvm::LLVMContext &context,
                                                      const SrcInfo *src) {
  auto M = std::make_unique<llvm::Module>("codon", context);
  setModuleTarget(*M, *options);
  B = std::make_unique<llvm::IRBuilder<>>(context);

  auto *srcInfo = src ? src : getDefaultSrcInfo();
  M->setSourceFileName(srcInfo->file.str());
  // debug info setup
  db.builder = std::make_unique<llvm::DIBuilder>(*M);
  auto *file = db.getFile(srcInfo->file);
  db.unit = db.builder->createCompileUnit(llvm::dwarf::DW_LANG_C, file,
                                          ("codon version " CODON_VERSION),
                                          !options->debug, "",
                                          /*RV=*/0);
  M->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                   llvm::DEBUG_METADATA_VERSION);
  // darwin only supports dwarf2
  if (llvm::Triple(M->getTargetTriple()).isOSDarwin()) {
    M->addModuleFlag(llvm::Module::Warning, "Dwarf Version", 2);
  }
  // Windows debuggers/PDBs use CodeView, not DWARF. Emitting CodeView lets the AOT
  // link step produce a PDB that the dbghelp-based runtime backtrace can read for
  // symbolized C-level frames (see writeToExecutable + runtime/exc.cpp).
  if (llvm::Triple(M->getTargetTriple()).isOSWindows()) {
    M->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
  }

  return M;
}

void LLVMVisitor::clearLLVMData() {
  B = {};
  func = nullptr;
  block = nullptr;
  value = nullptr;
  fieldOffsetResolvers.clear();
  virtualLookupTypes.clear();
  virtualTargets.clear();
  functionNames.clear();
  functionNameCounts.clear();
  winCallbacks.clear();

  for (auto it = funcs.begin(); it != funcs.end();) {
    if (it->second && it->second->hasPrivateLinkage()) {
      it = funcs.erase(it);
    } else {
      it->second = nullptr;
      ++it;
    }
  }

  for (auto it = vars.begin(); it != vars.end();) {
    if (it->second && !llvm::isa<llvm::GlobalValue>(it->second)) {
      it = vars.erase(it);
    } else {
      it->second = nullptr;
      ++it;
    }
  }

  coro.reset();
  loops.clear();
  trycatch.clear();
  finally.clear();
  catches.clear();
  aotTypeInfoLookup = nullptr;
  db.reset();
  context = {};
  M = {};
}

std::pair<std::unique_ptr<llvm::Module>, std::unique_ptr<llvm::LLVMContext>>
LLVMVisitor::takeModule(Module *module, const SrcInfo *src) {
  // process any new functions or globals
  if (module) {
    std::unordered_set<id_t> funcsToProcess;
    for (auto *var : *module) {
      auto id = var->getId();
      if (auto *func = cast<Func>(var)) {
        if (funcs.find(id) != funcs.end())
          continue;
        else
          funcsToProcess.insert(id);
      } else {
        if (vars.find(id) != vars.end())
          continue;
      }

      registerGlobal(var);
    }

    for (auto *var : *module) {
      if (auto *func = cast<Func>(var)) {
        if (funcsToProcess.find(func->getId()) != funcsToProcess.end()) {
          process(func);
        }
      }
    }
  }

  if (module && options->jit)
    prepareRuntimeTypeInfo(module);
  prepareWinExports();
  db.builder->finalize();
  auto currentContext = std::move(context);
  auto currentModule = std::move(M);

  // reset all LLVM fields/data -- they are owned by the context
  clearLLVMData();
  context = std::make_unique<llvm::LLVMContext>();
  M = makeModule(*context, src);
  return {std::move(currentModule), std::move(currentContext)};
}

void LLVMVisitor::setDebugInfoForNode(const Node *x) {
  if (options->debug && x && func && func->getSubprogram()) {
    auto *srcInfo = getSrcInfo(x);
    B->SetCurrentDebugLocation(llvm::DILocation::get(
        *context, srcInfo->line, srcInfo->col, func->getSubprogram()));
  } else {
    B->SetCurrentDebugLocation(llvm::DebugLoc());
  }
}

void LLVMVisitor::process(const Node *x) {
  setDebugInfoForNode(x);
  x->accept(*this);
}

void LLVMVisitor::dump(const std::string &filename) { writeToLLFile(filename, false); }

namespace {
struct CodeGenTimingState {
  const llvm::Function *activeFunc = nullptr;
  CompileProfiler::Clock::time_point activeStart;
};

struct CodeGenFuncStartPass : public llvm::MachineFunctionPass {
  static char ID;
  CodeGenTimingState *state;
  explicit CodeGenFuncStartPass(CodeGenTimingState *s)
      : llvm::MachineFunctionPass(ID), state(s) {}
  bool runOnMachineFunction(llvm::MachineFunction &MF) override {
    state->activeFunc = &MF.getFunction();
    state->activeStart = CompileProfiler::Clock::now();
    return false;
  }
  void getAnalysisUsage(llvm::AnalysisUsage &AU) const override {
    AU.setPreservesAll();
    llvm::MachineFunctionPass::getAnalysisUsage(AU);
  }
};
char CodeGenFuncStartPass::ID = 0;

struct CodeGenFuncEndPass : public llvm::MachineFunctionPass {
  static char ID;
  CodeGenTimingState *state;
  explicit CodeGenFuncEndPass(CodeGenTimingState *s)
      : llvm::MachineFunctionPass(ID), state(s) {}
  bool runOnMachineFunction(llvm::MachineFunction &MF) override {
    const llvm::Function &F = MF.getFunction();
    if (state->activeFunc == &F) {
      double ms = std::chrono::duration<double, std::milli>(
                      CompileProfiler::Clock::now() - state->activeStart)
                      .count();
      uint64_t bbs = 0, insts = 0;
      for (const auto &bb : F) {
        bbs++;
        insts += bb.size();
      }
      CompileProfiler::get().recordLLVMCodeGenFunc(F.getName().str(), ms, bbs, insts);
      state->activeFunc = nullptr;
    }
    return false;
  }
  void getAnalysisUsage(llvm::AnalysisUsage &AU) const override {
    AU.setPreservesAll();
    llvm::MachineFunctionPass::getAnalysisUsage(AU);
  }
};
char CodeGenFuncEndPass::ID = 0;

class TimingLegacyPassManager : public llvm::legacy::PassManager {
  CodeGenTimingState *state;
  bool inSegment = false;

public:
  explicit TimingLegacyPassManager(CodeGenTimingState *s) : state(s) {}

  void add(llvm::Pass *P) override {
    if (!P)
      return;
    llvm::StringRef pname = P->getPassName();
    bool isImmutable = (P->getAsImmutablePass() != nullptr);
    bool isModulePass = !isImmutable && P->getPassKind() == llvm::PT_Module;
    if (isModulePass && inSegment) {
      llvm::legacy::PassManager::add(new CodeGenFuncEndPass(state));
      inSegment = false;
    }
    if (!inSegment && (pname.contains("Instruction Selection") ||
                       pname.contains("Assembly Printer"))) {
      llvm::legacy::PassManager::add(new CodeGenFuncStartPass(state));
      inSegment = true;
    }
    llvm::legacy::PassManager::add(P);
    if (inSegment && pname.contains("Assembly Printer")) {
      llvm::legacy::PassManager::add(new CodeGenFuncEndPass(state));
      inSegment = false;
    }
  }

  void finalizeSegments() {
    if (inSegment) {
      llvm::legacy::PassManager::add(new CodeGenFuncEndPass(state));
      inSegment = false;
    }
  }
};
} // namespace

void LLVMVisitor::runLLVMPipeline() {
  prepareWinExports();
  {
    CompileProfiler::StageScope diFinScope("llvm_di_finalize");
    db.builder->finalize();
  }
  optimize(M.get(), options, plugins);
}

void LLVMVisitor::writeToObjectFile(const std::string &filename, bool pic,
                                    bool assembly) {
  if (options->ctor == Options::GlobalCTORMode::Yes)
    setupGlobalCtor();

  runLLVMPipeline();

  std::error_code err;
  auto out =
      std::make_unique<llvm::ToolOutputFile>(filename, err, llvm::sys::fs::OF_None);
  if (err)
    compilationError(err.message());
  auto *os = &out->os();

  bool profiling = CompileProfiler::get().enabled();
  bool prevTimePasses = llvm::TimePassesIsEnabled;
  if (profiling)
    llvm::TimePassesIsEnabled = true;

  std::unique_ptr<llvm::TargetMachine> machine;
  CodeGenTimingState cgState;
  std::unique_ptr<llvm::legacy::PassManager> pm;
  {
    CompileProfiler::StageScope setupScope("llvm_codegen_setup");
    machine =
        getTargetMachine(M.get(), options, /*setFunctionAttributes=*/false, pic);
    auto *mmiwp = new llvm::MachineModuleInfoWrapperPass(machine.get());
    if (profiling)
      pm = std::make_unique<TimingLegacyPassManager>(&cgState);
    else
      pm = std::make_unique<llvm::legacy::PassManager>();

    llvm::TargetLibraryInfoImpl tlii(llvm::Triple(M->getTargetTriple()));
    pm->add(new llvm::TargetLibraryInfoWrapperPass(tlii));
    if (machine->addPassesToEmitFile(*pm, *os, nullptr,
                                     assembly ? llvm::CodeGenFileType::AssemblyFile
                                              : llvm::CodeGenFileType::ObjectFile,
                                     /*DisableVerify=*/true, mmiwp))
      seqassertn(false, "could not add passes");
    if (profiling)
      static_cast<TimingLegacyPassManager *>(pm.get())->finalizeSegments();
    const_cast<llvm::TargetLoweringObjectFile *>(machine->getObjFileLowering())
        ->Initialize(mmiwp->getMMI().getContext(), *machine);
  }
  {
    CompileProfiler::StageScope emitScope("llvm_codegen_emit");
    TIME("llvm/codegen");
    pm->run(*M);
  }
  if (profiling) {
    std::string report;
    llvm::raw_string_ostream ros(report);
    llvm::reportAndResetTimings(&ros);
    ros.flush();
    CompileProfiler::get().setLLVMCodeGenPassesReport(std::move(report));
    llvm::TimePassesIsEnabled = prevTimePasses;
  }
  out->keep();
}

void LLVMVisitor::writeToBitcodeFile(const std::string &filename) {
  runLLVMPipeline();
  std::error_code err;
  llvm::raw_fd_ostream stream(filename, err, llvm::sys::fs::OF_None);
  llvm::WriteBitcodeToFile(*M, stream);
  if (err) {
    compilationError(err.message());
  }
}

void LLVMVisitor::writeToLLFile(const std::string &filename, bool optimize) {
  if (options->ctor == Options::GlobalCTORMode::Yes)
    setupGlobalCtor();
  if (optimize)
    runLLVMPipeline();
  auto fo = fopen(filename.c_str(), "w");
  llvm::raw_fd_ostream fout(fileno(fo), true);
  fout << *M;
  fout.close();
}

namespace {
void executeCommand(const std::vector<std::string> &args) {
  std::vector<const char *> cArgs;
  for (auto &arg : args) {
    cArgs.push_back(arg.c_str());
  }
  LOG_USER("Executing '{}'", fmt::join(cArgs, " "));
  cArgs.push_back(nullptr);

#ifdef _WIN32
  // LLVM quotes each Windows argument before CreateProcessW. _spawnvp joins
  // raw arguments, which loses spaces and embedded quotes in paths and flags.
  auto program = llvm::sys::findProgramByName(args.front());
  if (!program)
    compilationError("process for '" + args.front() +
                     "' could not be found: " + program.getError().message());
  std::vector<llvm::StringRef> arguments(args.begin(), args.end());
  std::string message;
  int status =
      llvm::sys::ExecuteAndWait(*program, arguments, std::nullopt, {}, 0, 0, &message);
  if (status < 0)
    compilationError("process for '" + args.front() + "' failed: " + message);
  if (status != 0) {
    compilationError("process for '" + args[0] + "' exited with status " +
                     std::to_string(status));
  }
#else
  if (fork() == 0) {
    int status = execvp(cArgs[0], (char *const *)&cArgs[0]);
    exit(status);
  } else {
    int status;
    if (wait(&status) < 0) {
      compilationError("process for '" + args[0] + "' encountered an error in wait");
    }

    if (WEXITSTATUS(status) != 0) {
      compilationError("process for '" + args[0] + "' exited with status " +
                       std::to_string(WEXITSTATUS(status)));
    }
  }
#endif
}
} // namespace

void LLVMVisitor::setupGlobalCtor() {
  const std::string llvmCtor = "llvm.global_ctors";
  if (M->getNamedValue(llvmCtor))
    return;

  auto *main = M->getFunction(MAIN_UNCLASH);
  if (!main) {
    main = M->getFunction("main");
    if (!main)
      return;
    main->setName(MAIN_UNCLASH); // avoid clash with other main
    main->setLinkage(llvm::GlobalValue::PrivateLinkage);
  }

  auto *ctorFuncTy = llvm::FunctionType::get(B->getVoidTy(), {}, /*isVarArg=*/false);
  auto *ctorEntryTy =
      llvm::StructType::get(B->getInt32Ty(), ctorFuncTy->getPointerTo(), B->getPtrTy());
  auto *ctorArrayTy = llvm::ArrayType::get(ctorEntryTy, 1);

  auto *ctor =
      cast<llvm::Function>(M->getOrInsertFunction(MAIN_CTOR, ctorFuncTy).getCallee());
  ctor->setLinkage(llvm::GlobalValue::PrivateLinkage);
  auto *entry = llvm::BasicBlock::Create(*context, "entry", ctor);
  B->SetInsertPoint(entry);
  B->CreateCall(
      {main->getFunctionType(), main},
      {B->getInt32(0), llvm::ConstantPointerNull::get(B->getPtrTy()->getPointerTo())});
  B->CreateRetVoid();

  const int priority = 65535; // default
  auto *ctorEntry = llvm::ConstantStruct::get(
      ctorEntryTy,
      {B->getInt32(priority), ctor, llvm::ConstantPointerNull::get(B->getPtrTy())});
  new llvm::GlobalVariable(*M, ctorArrayTy,
                           /*isConstant=*/true, llvm::GlobalValue::AppendingLinkage,
                           llvm::ConstantArray::get(ctorArrayTy, {ctorEntry}),
                           llvmCtor);
}

void LLVMVisitor::writeToExecutable(const std::string &filename,
                                    const std::string &argv0, bool library,
                                    const std::vector<std::string> &libs,
                                    const std::string &lflags) {
  llvm::SmallVector<llvm::StringRef> userFlags(16);
#ifdef _WIN32
  llvm::BumpPtrAllocator flagAllocator;
  llvm::StringSaver flagSaver(flagAllocator);
  llvm::SmallVector<const char *> flagTokens;
  llvm::cl::TokenizeWindowsCommandLine(lflags, flagSaver, flagTokens);
  for (auto *flag : flagTokens)
    userFlags.push_back(flag);
#else
  llvm::StringRef(lflags).split(userFlags, " ", /*MaxSplit=*/-1, /*KeepEmpty=*/false);
#endif
  bool pie = false;
  for (auto &flag : userFlags) {
    if (flag == "--pie")
      flag = "-pie";
    if (flag == "-pie")
      pie = true;
    else if (flag == "-no-pie")
      pie = false;
  }
  if (library && pie)
    compilationError("PIE is only supported for executables");

  if (library && options->ctor != Options::GlobalCTORMode::No)
    setupGlobalCtor();

  const std::string objFile = filename + ".o";
  writeToObjectFile(objFile, /*pic=*/library || pie);

  const std::string base = ast::Filesystem::executable_path(argv0.c_str()).string();
  auto path = llvm::SmallString<128>(llvm::sys::path::parent_path(base));

  std::vector<std::string> relatives = {"../lib", "../lib/codon"};
  std::vector<std::string> rpaths;
  for (const auto &rel : relatives) {
    auto newPath = path;
    llvm::sys::path::append(newPath, rel);
    llvm::sys::path::remove_dots(newPath, /*remove_dot_dot=*/true);
    if (llvm::sys::fs::exists(newPath)) {
      rpaths.push_back(std::string(newPath));
    }
  }

  if (rpaths.empty()) {
    rpaths.push_back(std::string(path));
  }

#ifdef _WIN32
  // codonrt uses /MD. Generated callers must share its CRT for FILE*, locale
  // state and memory ownership across the DLL boundary.
  // Clang's runtime flag affects frontend directives, but this input is an
  // LLVM-generated object. Override the link driver's libcmt default as well.
  std::vector<std::string> command = {"clang",
                                      "-fuse-ld=lld",
                                      "-fms-runtime-lib=dll",
                                      "-Wl,/nodefaultlib:libcmt",
                                      "-lmsvcrt",
                                      "-lvcruntime",
                                      "-lucrt"};
  if (!library) {
    for (const auto &rpath : rpaths) {
      llvm::SmallString<128> manifest(rpath);
      llvm::sys::path::append(manifest, "codon-utf8.manifest");
      if (llvm::sys::fs::exists(manifest)) {
        command.push_back("-Wl,/manifest:embed");
        command.push_back("-Wl,/manifestinput:" + std::string(manifest));
        break;
      }
    }
  }
#else
  std::vector<std::string> command = {"g++"};
#endif
  // Avoid "argument unused during compilation" warning
  command.push_back("-Wno-unused-command-line-argument");
  // MUST go before -llib to compile on Linux
  command.push_back(objFile);

  if (library)
    command.push_back("-shared");

  for (const auto &rpath : rpaths) {
    if (!rpath.empty()) {
      command.push_back("-L" + rpath);
#ifndef _WIN32
      command.push_back("-Wl,-rpath," + rpath);
#endif
    }
  }

  if (plugins) {
    for (auto *plugin : *plugins) {
      const auto &dylibPath = plugin->info.getRuntimeDylibPath();
      if (dylibPath.empty())
        continue;

      llvm::SmallString<128> rpath0 = llvm::sys::path::parent_path(dylibPath);
      llvm::sys::fs::make_absolute(rpath0);
      llvm::StringRef rpath = rpath0.str();
      if (!rpath.empty()) {
        command.push_back("-L" + rpath.str());
#ifndef _WIN32
        command.push_back("-Wl,-rpath," + rpath.str());
#endif
      }
    }
  }

  for (const auto &lib : libs) {
    command.push_back("-l" + lib);
  }

  if (plugins) {
    for (auto *plugin : *plugins) {
      if (plugin->info.linkArgs.empty()) {
        const auto &dylibPath = plugin->info.getRuntimeDylibPath();
        if (dylibPath.empty())
          continue;

#ifdef _WIN32
        // MSVC links the DLL's import library, not the DLL itself.
        llvm::SmallString<128> importLibrary(dylibPath);
        llvm::sys::path::replace_extension(importLibrary, "lib");
        command.push_back(std::string(importLibrary));
#else
        auto stem = llvm::sys::path::stem(dylibPath);
        if (stem.starts_with("lib"))
          stem = stem.substr(3);

        command.push_back("-l" + stem.str());
#endif
      } else {
        for (auto &l : plugin->info.linkArgs)
          command.push_back(l);
      }
    }
  }

#ifdef _WIN32
  // -llibomp -> libomp.lib (clang maps -l<name> to <name>.lib on MSVC), resolved via
  // the -L../lib/codon search path; needed for @par programs' __kmpc_* calls.
  // -llibopenblas -> libopenblas.lib for numpy.linalg (cblas_*/LAPACK).
  std::vector<std::string> extraArgs = {"-lcodonrt", "-llibomp", "-llibopenblas", "-o",
                                        filename};
#else
  std::vector<std::string> extraArgs = {
      "-lcodonrt", "-lomp", "-lpthread", "-ldl", "-lz", "-lm", "-lc", "-o", filename};
#endif

  for (const auto &arg : extraArgs) {
    command.push_back(arg);
  }

#if __APPLE__
  // Generated NumPy code calls Accelerate directly, not through libcodonrt.
  command.push_back("-framework");
  command.push_back("Accelerate");
#endif

  for (const auto &uflag : userFlags) {
    if (!uflag.empty())
      command.push_back(uflag.str());
  }

#ifdef _WIN32
  // With -g, have lld emit a PDB so the runtime's dbghelp backtrace can symbolize
  // C-level frames (function names + file:line). The object file carries CodeView
  // debug info because of the "CodeView" module flag set in makeModule().
  if (options->debug && !library) {
    command.push_back("-g");
    command.push_back("-Wl,/debug");
    llvm::SmallString<128> pdbFile(filename);
    llvm::sys::path::replace_extension(pdbFile, "pdb");
    command.push_back("-Wl,/pdb:" + std::string(pdbFile));
  }
#else
  // PIE links require the PIC object generated above. Otherwise retain -no-pie
  // for default-PIE GCC to avoid R_X86_64_32 relocations against .bss.
  if (!library)
    command.push_back(pie ? "-pie" : "-no-pie");
#endif

  {
    CompileProfiler::StageScope linkScope("link");
    TIME("llvm/link");
    executeCommand(command);
  }

#if __APPLE__
  if (options->debug) {
    CompileProfiler::StageScope dsymScope("dsymutil");
    TIME("llvm/dsymutil");
    executeCommand({"dsymutil", filename});
  }
#endif

  llvm::sys::fs::remove(objFile);
}

namespace {
// https://github.com/python/cpython/blob/main/Include/methodobject.h
constexpr int PYEXT_METH_VARARGS = 0x0001;
constexpr int PYEXT_METH_KEYWORDS = 0x0002;
constexpr int PYEXT_METH_NOARGS = 0x0004;
constexpr int PYEXT_METH_O = 0x0008;
constexpr int PYEXT_METH_CLASS = 0x0010;
constexpr int PYEXT_METH_STATIC = 0x0020;
constexpr int PYEXT_METH_COEXIST = 0x0040;
constexpr int PYEXT_METH_FASTCALL = 0x0080;
constexpr int PYEXT_METH_METHOD = 0x0200;
// https://github.com/python/cpython/blob/main/Include/modsupport.h
constexpr int PYEXT_PYTHON_ABI_VERSION = 1013;
// https://github.com/python/cpython/blob/main/Include/descrobject.h
constexpr int PYEXT_READONLY = 1;
} // namespace

llvm::Function *LLVMVisitor::createPyTryCatchWrapper(llvm::Function *func) {
  auto *wrap =
      cast<llvm::Function>(M->getOrInsertFunction((func->getName() + ".tc_wrap").str(),
                                                  func->getFunctionType())
                               .getCallee());
  wrap->setPersonalityFn(llvm::cast<llvm::Constant>(makePersonalityFunc().getCallee()));
  auto *entry = llvm::BasicBlock::Create(*context, "entry", wrap);
  auto *normal = llvm::BasicBlock::Create(*context, "normal", wrap);
  auto *unwind = llvm::BasicBlock::Create(*context, "unwind", wrap);

  B->SetInsertPoint(entry);
  const bool win = llvm::Triple(M->getTargetTriple()).isWindowsMSVCEnvironment();
  auto *exceptionStorage = win ? B->CreateAlloca(B->getPtrTy()) : nullptr;
  std::vector<llvm::Value *> args;
  for (auto &arg : wrap->args()) {
    args.push_back(&arg);
  }
  auto *result = B->CreateInvoke(func, normal, unwind, args);

  B->SetInsertPoint(normal);
  B->CreateRet(result);

  B->SetInsertPoint(unwind);
  llvm::Value *unwindException = nullptr;
  if (win) {
    auto *cs = B->CreateCatchSwitch(llvm::ConstantTokenNone::get(*context), nullptr, 1);
    auto *catchBlock = llvm::BasicBlock::Create(*context, "catch", wrap);
    auto *caught = llvm::BasicBlock::Create(*context, "caught", wrap);
    cs->addHandler(catchBlock);
    B->SetInsertPoint(catchBlock);
    auto *cp = B->CreateCatchPad(cs, {makeWinEHFilter().getCallee()});
    llvm::OperandBundleDef bundle("funclet", llvm::ArrayRef<llvm::Value *>(cp));
    auto current = M->getOrInsertFunction("seq_exc_current", B->getPtrTy());
    B->CreateStore(B->CreateCall(current, {}, {bundle}), exceptionStorage);
    B->CreateCatchRet(cp, caught);
    B->SetInsertPoint(caught);
    unwindException = B->CreateLoad(B->getPtrTy(), exceptionStorage);
  } else {
    auto *caughtResult = B->CreateLandingPad(getPadType(), 1);
    caughtResult->setCleanup(true);
    caughtResult->addClause(getTypeIdxVar(nullptr));
    unwindException = B->CreateExtractValue(caughtResult, 0);
  }
  auto *excVal = B->CreateConstGEP1_64(B->getInt8Ty(), unwindException,
                                       (uint64_t)seq_exc_offset());
  auto *loadedExc = B->CreateLoad(B->getPtrTy(), excVal);

  B->CreateCall(
      M->getOrInsertFunction("seq_set_python_exception", B->getVoidTy(), B->getPtrTy()),
      {loadedExc});

  auto *retType = wrap->getReturnType();
  if (retType == B->getInt32Ty()) {
    B->CreateRet(B->getInt32(-1));
  } else {
    B->CreateRet(llvm::Constant::getNullValue(retType));
  }

  return wrap;
}

void LLVMVisitor::writeToPythonExtension(const PyModule &pymod,
                                         const std::string &filename) {
  if (options->ctor == Options::GlobalCTORMode::Yes)
    compilationError("--global-ctor=yes is incompatible with --pyext: "
                     "module initialization must run in PyInit");

  // Setup LLVM types & constants
  auto *i64 = B->getInt64Ty();
  auto *i32 = B->getInt32Ty();
  auto *i8 = B->getInt8Ty();
  auto *ptr = B->getPtrTy();
  auto *pyMethodDefType = llvm::StructType::create("PyMethodDef", ptr, ptr, i32, ptr);
  auto *pyObjectType = llvm::StructType::create("PyObject", i64, ptr);
  auto *pyVarObjectType = llvm::StructType::create("PyVarObject", pyObjectType, i64);
  auto *pyModuleDefBaseType =
      llvm::StructType::create("PyMethodDefBase", pyObjectType, ptr, i64, ptr);
  auto *pyModuleDefType =
      llvm::StructType::create("PyModuleDef", pyModuleDefBaseType, ptr, ptr, i64,
                               pyMethodDefType->getPointerTo(), ptr, ptr, ptr, ptr);
  auto *pyMemberDefType =
      llvm::StructType::create("PyMemberDef", ptr, i32, i64, i32, ptr);
  auto *pyGetSetDefType =
      llvm::StructType::create("PyGetSetDef", ptr, ptr, ptr, ptr, ptr);
  std::vector<llvm::Type *> pyNumberMethodsFields(36, ptr);
  auto *pyNumberMethodsType =
      llvm::StructType::create(*context, pyNumberMethodsFields, "PyNumberMethods");
  std::vector<llvm::Type *> pySequenceMethodsFields(10, ptr);
  auto *pySequenceMethodsType =
      llvm::StructType::create(*context, pySequenceMethodsFields, "PySequenceMethods");
  std::vector<llvm::Type *> pyMappingMethodsFields(3, ptr);
  auto *pyMappingMethodsType =
      llvm::StructType::create(*context, pyMappingMethodsFields, "PyMappingMethods");
  std::vector<llvm::Type *> pyAsyncMethodsFields(4, ptr);
  auto *pyAsyncMethodsType =
      llvm::StructType::create(*context, pyAsyncMethodsFields, "PyAsyncMethods");
  auto *pyBufferProcsType = llvm::StructType::create("PyBufferProcs", ptr, ptr);
  auto *pyTypeObjectType = llvm::StructType::create(
      "PyTypeObject", pyVarObjectType, ptr, i64, i64, ptr, i64, ptr, ptr, ptr, ptr, ptr,
      ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr, i64, ptr, ptr, ptr, ptr, i64, ptr, ptr,
      ptr, ptr, ptr, ptr, ptr, ptr, ptr, i64, ptr, ptr, ptr, ptr, ptr, ptr, ptr, ptr,
      ptr, ptr, ptr, i32, ptr, ptr, i8);
  auto *zero64 = B->getInt64(0);
  auto *zero32 = B->getInt32(0);
  auto *zero8 = B->getInt8(0);
  auto *null = llvm::Constant::getNullValue(ptr);
  const bool importPythonData =
      llvm::Triple(M->getTargetTriple()).isWindowsMSVCEnvironment();
  auto pythonData = [&](llvm::StringRef name) {
    auto *var = llvm::cast<llvm::GlobalVariable>(M->getOrInsertGlobal(name, ptr));
    if (importPythonData)
      var->setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
    return var;
  };
  auto *pyTypeType = pythonData("PyType_Type");

  auto allocUncollectable = llvm::cast<llvm::Function>(
      makeAllocFunc(/*atomic=*/false, /*uncollectable=*/true).getCallee());
  auto free = llvm::cast<llvm::Function>(makeFreeFunc().getCallee());

  // Helpers
  auto pyFuncWrap = [&](Func *func, bool wrap) -> llvm::Constant * {
    if (!func)
      return null;
    auto llvmName = getLLVMNameForFunction(func);
    auto *llvmFunc = M->getFunction(llvmName);
    seqassertn(llvmFunc, "function {} not found in LLVM module", llvmName);
    if (wrap)
      llvmFunc = createPyTryCatchWrapper(llvmFunc);
    return llvmFunc;
  };

  auto pyFunc = [&](Func *func) -> llvm::Constant * { return pyFuncWrap(func, true); };

  auto pyString = [&](const std::string &str) -> llvm::Constant * {
    if (str.empty())
      return null;
    auto *var = new llvm::GlobalVariable(
        *M, llvm::ArrayType::get(i8, str.length() + 1),
        /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantDataArray::getString(*context, str), ".pyext_str");
    var->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    return var;
  };

  auto pyFunctions = [&](const std::vector<PyFunction> &functions) -> llvm::Constant * {
    if (functions.empty())
      return null;

    std::vector<llvm::Constant *> pyMethods;
    for (auto &pyfunc : functions) {
      int flag = 0;
      if (pyfunc.keywords) {
        flag = PYEXT_METH_FASTCALL | PYEXT_METH_KEYWORDS;
      } else {
        switch (pyfunc.nargs) {
        case 0:
          flag = PYEXT_METH_NOARGS;
          break;
        case 1:
          flag = PYEXT_METH_O;
          break;
        default:
          flag = PYEXT_METH_FASTCALL;
          break;
        }
      }

      switch (pyfunc.type) {
      case PyFunction::CLASS:
        flag |= PYEXT_METH_CLASS;
        break;
      case PyFunction::STATIC:
        flag |= PYEXT_METH_STATIC;
        break;
      default:
        break;
      }

      if (pyfunc.coexist)
        flag |= PYEXT_METH_COEXIST;

      pyMethods.push_back(llvm::ConstantStruct::get(
          pyMethodDefType, pyString(pyfunc.name), pyFunc(pyfunc.func),
          B->getInt32(flag), pyString(pyfunc.doc)));
    }
    pyMethods.push_back(
        llvm::ConstantStruct::get(pyMethodDefType, null, null, zero32, null));

    auto *pyMethodDefArrayType =
        llvm::ArrayType::get(pyMethodDefType, pyMethods.size());
    auto *pyMethodDefArray = new llvm::GlobalVariable(
        *M, pyMethodDefArrayType,
        /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(pyMethodDefArrayType, pyMethods), ".pyext_methods");
    return pyMethodDefArray;
  };

  auto pyMembers = [&](const std::vector<PyMember> &members,
                       llvm::StructType *type) -> llvm::Constant * {
    if (members.empty())
      return null;

    std::vector<llvm::Constant *> pyMemb;
    for (auto &memb : members) {
      // Calculate offset by creating const GEP into null ptr
      std::vector<llvm::Constant *> indexes = {zero64, B->getInt32(1)};
      for (auto idx : memb.indexes) {
        indexes.push_back(B->getInt32(idx));
      }
      auto offset = llvm::ConstantExpr::getPtrToInt(
          llvm::ConstantExpr::getGetElementPtr(type, null, indexes), i64);

      pyMemb.push_back(llvm::ConstantStruct::get(
          pyMemberDefType, pyString(memb.name), B->getInt32(memb.type), offset,
          B->getInt32(memb.readonly ? PYEXT_READONLY : 0), pyString(memb.doc)));
    }
    pyMemb.push_back(
        llvm::ConstantStruct::get(pyMemberDefType, null, zero32, zero64, zero32, null));

    auto *pyMemberDefArrayType = llvm::ArrayType::get(pyMemberDefType, pyMemb.size());
    auto *pyMemberDefArray = new llvm::GlobalVariable(
        *M, pyMemberDefArrayType,
        /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(pyMemberDefArrayType, pyMemb), ".pyext_members");
    return pyMemberDefArray;
  };

  auto pyGetSet = [&](const std::vector<PyGetSet> &getset) -> llvm::Constant * {
    if (getset.empty())
      return null;

    std::vector<llvm::Constant *> pyGS;
    for (auto &gs : getset) {
      pyGS.push_back(llvm::ConstantStruct::get(pyGetSetDefType, pyString(gs.name),
                                               pyFunc(gs.get), pyFunc(gs.set),
                                               pyString(gs.doc), null));
    }
    pyGS.push_back(
        llvm::ConstantStruct::get(pyGetSetDefType, null, null, null, null, null));

    auto *pyGetSetDefArrayType = llvm::ArrayType::get(pyGetSetDefType, pyGS.size());
    auto *pyGetSetDefArray = new llvm::GlobalVariable(
        *M, pyGetSetDefArrayType,
        /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(pyGetSetDefArrayType, pyGS), ".pyext_getset");
    return pyGetSetDefArray;
  };

  // Construct PyModuleDef array
  auto *pyObjectConst = llvm::ConstantStruct::get(pyObjectType, B->getInt64(1), null);
  auto *pyModuleDefBaseConst =
      llvm::ConstantStruct::get(pyModuleDefBaseType, pyObjectConst, null, zero64, null);

  auto *pyModuleDef = llvm::ConstantStruct::get(
      pyModuleDefType, pyModuleDefBaseConst, pyString(pymod.name), pyString(pymod.doc),
      B->getInt64(-1), pyFunctions(pymod.functions), null, null, null, null);
  auto *pyModuleVar =
      new llvm::GlobalVariable(*M, pyModuleDef->getType(),
                               /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
                               pyModuleDef, ".pyext_module");

  std::unordered_map<Type *, llvm::GlobalVariable *> typeVars;
  for (auto &pytype : pymod.types) {
    std::vector<llvm::Constant *> numberSlots = {
        pyFunc(pytype.add),       // nb_add
        pyFunc(pytype.sub),       // nb_subtract
        pyFunc(pytype.mul),       // nb_multiply
        pyFunc(pytype.mod),       // nb_remainder
        pyFunc(pytype.divmod),    // nb_divmod
        pyFunc(pytype.pow),       // nb_power
        pyFunc(pytype.neg),       // nb_negative
        pyFunc(pytype.pos),       // nb_positive
        pyFunc(pytype.abs),       // nb_absolute
        pyFunc(pytype.bool_),     // nb_bool
        pyFunc(pytype.invert),    // nb_invert
        pyFunc(pytype.lshift),    // nb_lshift
        pyFunc(pytype.rshift),    // nb_rshift
        pyFunc(pytype.and_),      // nb_and
        pyFunc(pytype.xor_),      // nb_xor
        pyFunc(pytype.or_),       // nb_or
        pyFunc(pytype.int_),      // nb_int
        null,                     // nb_reserved
        pyFunc(pytype.float_),    // nb_float
        pyFunc(pytype.iadd),      // nb_inplace_add
        pyFunc(pytype.isub),      // nb_inplace_subtract
        pyFunc(pytype.imul),      // nb_inplace_multiply
        pyFunc(pytype.imod),      // nb_inplace_remainder
        pyFunc(pytype.ipow),      // nb_inplace_power
        pyFunc(pytype.ilshift),   // nb_inplace_lshift
        pyFunc(pytype.irshift),   // nb_inplace_rshift
        pyFunc(pytype.iand),      // nb_inplace_and
        pyFunc(pytype.ixor),      // nb_inplace_xor
        pyFunc(pytype.ior),       // nb_inplace_or
        pyFunc(pytype.floordiv),  // nb_floor_divide
        pyFunc(pytype.truediv),   // nb_true_divide
        pyFunc(pytype.ifloordiv), // nb_inplace_floor_divide
        pyFunc(pytype.itruediv),  // nb_inplace_true_divide
        pyFunc(pytype.index),     // nb_index
        pyFunc(pytype.matmul),    // nb_matrix_multiply
        pyFunc(pytype.imatmul),   // nb_inplace_matrix_multiply
    };

    std::vector<llvm::Constant *> sequenceSlots = {
        pyFunc(pytype.len),      // sq_length
        null,                    // sq_concat
        null,                    // sq_repeat
        null,                    // sq_item
        null,                    // was_sq_slice
        null,                    // sq_ass_item
        null,                    // was_sq_ass_slice
        pyFunc(pytype.contains), // sq_contains
        null,                    // sq_inplace_concat
        null,                    // sq_inplace_repeat
    };

    std::vector<llvm::Constant *> mappingSlots = {
        null,                   // mp_length
        pyFunc(pytype.getitem), // mp_subscript
        pyFunc(pytype.setitem), // mp_ass_subscript
    };

    bool needNumberSlots =
        std::find_if(numberSlots.begin(), numberSlots.end(),
                     [&](auto *v) { return v != null; }) != numberSlots.end();
    bool needSequenceSlots =
        std::find_if(sequenceSlots.begin(), sequenceSlots.end(),
                     [&](auto *v) { return v != null; }) != sequenceSlots.end();
    bool needMappingSlots =
        std::find_if(mappingSlots.begin(), mappingSlots.end(),
                     [&](auto *v) { return v != null; }) != mappingSlots.end();

    auto *numberSlotsConst = null;
    auto *sequenceSlotsConst = null;
    auto *mappingSlotsConst = null;

    if (needNumberSlots) {
      auto *pyNumberSlotsVar = new llvm::GlobalVariable(
          *M, pyNumberMethodsType,
          /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantStruct::get(pyNumberMethodsType, numberSlots),
          ".pyext_number_slots." + pytype.name);
      numberSlotsConst = pyNumberSlotsVar;
    }

    if (needSequenceSlots) {
      auto *pySequenceSlotsVar = new llvm::GlobalVariable(
          *M, pySequenceMethodsType,
          /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantStruct::get(pySequenceMethodsType, sequenceSlots),
          ".pyext_sequence_slots." + pytype.name);
      sequenceSlotsConst = pySequenceSlotsVar;
    }

    if (needMappingSlots) {
      auto *pyMappingSlotsVar = new llvm::GlobalVariable(
          *M, pyMappingMethodsType,
          /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantStruct::get(pyMappingMethodsType, mappingSlots),
          ".pyext_mapping_slots." + pytype.name);
      mappingSlotsConst = pyMappingSlotsVar;
    }

    auto *refType = cast<RefType>(pytype.type);
    if (refType) {
      seqassertn(!refType->isPolymorphic(),
                 "Python extension types cannot be polymorphic");
    }
    auto *llvmType = getLLVMType(pytype.type);
    auto *objectType = llvm::StructType::get(pyObjectType, llvmType);
    auto codonSize =
        refType
            ? M->getDataLayout().getTypeAllocSize(getLLVMType(refType->getContents()))
            : 0;
    auto pySize = M->getDataLayout().getTypeAllocSize(objectType);

    auto *alloc = llvm::cast<llvm::Function>(
        M->getOrInsertFunction(pytype.name + ".py_alloc", ptr, ptr, i64).getCallee());
    {
      auto *entry = llvm::BasicBlock::Create(*context, "entry", alloc);
      B->SetInsertPoint(entry);
      auto *pythonObject = B->CreateCall(allocUncollectable, B->getInt64(pySize));
      auto *header = B->CreateInsertValue(
          llvm::ConstantStruct::get(pyObjectType, B->getInt64(1), null),
          alloc->arg_begin(), 1);
      B->CreateStore(header, pythonObject);
      if (refType) {
        auto *codonObject = B->CreateCall(
            makeAllocFunc(refType->getContents()->isAtomic()), B->getInt64(codonSize));
        B->CreateStore(codonObject, B->CreateGEP(objectType, pythonObject,
                                                 {zero64, B->getInt32(1)}));
      }
      B->CreateRet(pythonObject);
    }

    auto *delFn = pyFuncWrap(pytype.del, /*wrap=*/false);
    auto *dealloc = llvm::cast<llvm::Function>(
        M->getOrInsertFunction(pytype.name + ".py_dealloc", B->getVoidTy(), ptr)
            .getCallee());
    {
      auto *obj = dealloc->arg_begin();
      auto *entry = llvm::BasicBlock::Create(*context, "entry", dealloc);
      B->SetInsertPoint(entry);
      if (delFn != null)
        B->CreateCall(llvm::FunctionCallee(dealloc->getFunctionType(), delFn), obj);
      B->CreateCall(free, obj);
      B->CreateRetVoid();
    }

    auto *pyNew = llvm::cast<llvm::Function>(
        M->getOrInsertFunction("PyType_GenericNew", ptr, ptr, ptr, ptr).getCallee());

    std::vector<llvm::Constant *> typeSlots = {
        llvm::ConstantStruct::get(
            pyVarObjectType,
            llvm::ConstantStruct::get(pyObjectType, B->getInt64(1),
                                      importPythonData ? null : pyTypeType),
            zero64),                              // PyObject_VAR_HEAD
        pyString(pymod.name + "." + pytype.name), // tp_name
        B->getInt64(pySize),                      // tp_basicsize
        zero64,                                   // tp_itemsize
        dealloc,                                  // tp_dealloc
        zero64,                                   // tp_vectorcall_offset
        null,                                     // tp_getattr
        null,                                     // tp_setattr
        null,                                     // tp_as_async
        pyFunc(pytype.repr),                      // tp_repr
        numberSlotsConst,                         // tp_as_number
        sequenceSlotsConst,                       // tp_as_sequence
        mappingSlotsConst,                        // tp_as_mapping
        pyFunc(pytype.hash),                      // tp_hash
        pyFunc(pytype.call),                      // tp_call
        pyFunc(pytype.str),                       // tp_str
        null,                                     // tp_getattro
        null,                                     // tp_setattro
        null,                                     // tp_as_buffer
        zero64,                                   // tp_flags
        pyString(pytype.doc),                     // tp_doc
        null,                                     // tp_traverse
        null,                                     // tp_clear
        pyFunc(pytype.cmp),                       // tp_richcompare
        zero64,                                   // tp_weaklistoffset
        pyFunc(pytype.iter),                      // tp_iter
        pyFunc(pytype.iternext),                  // tp_iternext
        pyFunctions(pytype.methods),              // tp_methods
        pyMembers(pytype.members, objectType),    // tp_members
        pyGetSet(pytype.getset),                  // tp_getset
        null,                                     // tp_base
        null,                                     // tp_dict
        null,                                     // tp_descr_get
        null,                                     // tp_descr_set
        zero64,                                   // tp_dictoffset
        pyFunc(pytype.init),                      // tp_init
        alloc,                                    // tp_alloc
        pyNew,                                    // tp_new
        free,                                     // tp_free
        null,                                     // tp_is_gc
        null,                                     // tp_bases
        null,                                     // tp_mro
        null,                                     // tp_cache
        null,                                     // tp_subclasses
        null,                                     // tp_weaklist
        null,                                     // tp_del
        zero32,                                   // tp_version_tag
        free,                                     // tp_finalize
        null,                                     // tp_vectorcall
        B->getInt8(0),                            // tp_watched
    };

    auto *pyTypeObjectVar = new llvm::GlobalVariable(
        *M, pyTypeObjectType,
        /*isConstant=*/false, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantStruct::get(pyTypeObjectType, typeSlots),
        ".pyext_type." + pytype.name);

    if (pytype.typePtrHook) {
      auto *hook = llvm::cast<llvm::Function>(pyFuncWrap(pytype.typePtrHook, false));
      for (auto it = llvm::inst_begin(hook), end = llvm::inst_end(hook); it != end;
           ++it) {
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&*it))
          ret->setOperand(0, pyTypeObjectVar);
      }
    }

    typeVars.emplace(pytype.type, pyTypeObjectVar);
  }

  // Construct initialization hook
  auto pyIncRef = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("Py_IncRef", B->getVoidTy(), ptr).getCallee());
  pyIncRef->setDoesNotThrow();

  auto pyDecRef = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("Py_DecRef", B->getVoidTy(), ptr).getCallee());
  pyDecRef->setDoesNotThrow();

  auto *pyModuleCreate = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("PyModule_Create2", ptr, ptr, i32).getCallee());
  pyModuleCreate->setDoesNotThrow();

  auto *pyTypeReady = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("PyType_Ready", i32, ptr).getCallee());
  pyTypeReady->setDoesNotThrow();

  auto *pyModuleAddObject = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("PyModule_AddObject", i32, ptr, ptr, ptr).getCallee());
  pyModuleAddObject->setDoesNotThrow();

  auto *pyModuleInit = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("PyInit_" + pymod.name, ptr).getCallee());
  auto *block = llvm::BasicBlock::Create(*context, "entry", pyModuleInit);
  B->SetInsertPoint(block);

  // Check the interpreter's actual PyObject header before using any generated
  // layout or executing module code, even when a free-threaded build enables its GIL.
  auto *size =
      B->CreateCall(M->getOrInsertFunction("PyObject_GetAttrString", ptr, ptr, ptr),
                    {pythonData("PyBaseObject_Type"), pyString("__basicsize__")});
  auto *checkABI = llvm::BasicBlock::Create(*context, "check.abi", pyModuleInit);
  auto *badABI = llvm::BasicBlock::Create(*context, "incompatible.abi", pyModuleInit);
  auto *init = llvm::BasicBlock::Create(*context, "init", pyModuleInit);
  auto *error = llvm::BasicBlock::Create(*context, "error", pyModuleInit);
  B->CreateCondBr(B->CreateIsNull(size), error, checkABI);
  B->SetInsertPoint(checkABI);
  auto *headerSize =
      B->CreateCall(M->getOrInsertFunction("PyLong_AsSsize_t", i64, ptr), size);
  B->CreateCall(pyDecRef, size);
  B->CreateCondBr(
      B->CreateICmpEQ(headerSize, llvm::ConstantExpr::getSizeOf(pyObjectType)), init,
      badABI);
  B->SetInsertPoint(badABI);
  B->CreateCall(
      M->getOrInsertFunction("PyErr_SetString", B->getVoidTy(), ptr, ptr),
      {B->CreateLoad(ptr, pythonData("PyExc_ImportError")),
       pyString("Codon extensions require the standard CPython object layout; "
                "free-threaded CPython is not supported")});
  B->CreateBr(error);
  B->SetInsertPoint(error);
  B->CreateRet(null);
  B->SetInsertPoint(init);

  if (auto *main = M->getFunction("main")) {
    main->setName(MAIN_UNCLASH);
    B->CreateCall({main->getFunctionType(), main}, {zero32, null});
  }

  // Imported DLL data addresses cannot be resolved in static initializers.
  if (importPythonData) {
    for (auto &entry : typeVars)
      B->CreateStore(pyTypeType, B->CreateStructGEP(pyObjectType, entry.second, 1));
  }

  // Set base types
  for (auto &pytype : pymod.types) {
    if (pytype.base) {
      auto subcIt = typeVars.find(pytype.type);
      auto baseIt = typeVars.find(pytype.base->type);
      seqassertn(subcIt != typeVars.end() && baseIt != typeVars.end(),
                 "types not found");
      // 30 is the index of tp_base
      B->CreateStore(baseIt->second, B->CreateConstInBoundsGEP2_64(
                                         pyTypeObjectType, subcIt->second, 0, 30));
    }
  }

  // Call PyType_Ready
  for (auto &pytype : pymod.types) {
    auto it = typeVars.find(pytype.type);
    seqassertn(it != typeVars.end(), "type not found");
    auto *typeVar = it->second;

    auto *fail = llvm::BasicBlock::Create(*context, "failure", pyModuleInit);
    block = llvm::BasicBlock::Create(*context, "success", pyModuleInit);
    auto *status = B->CreateCall(pyTypeReady, typeVar);
    B->CreateCondBr(B->CreateICmpSLT(status, zero32), fail, block);

    B->SetInsertPoint(fail);
    B->CreateRet(null);

    B->SetInsertPoint(block);
  }

  // Create module
  auto *mod = B->CreateCall(pyModuleCreate,
                            {pyModuleVar, B->getInt32(PYEXT_PYTHON_ABI_VERSION)});
  auto *fail = llvm::BasicBlock::Create(*context, "failure", pyModuleInit);
  block = llvm::BasicBlock::Create(*context, "success", pyModuleInit);

  B->CreateCondBr(B->CreateICmpEQ(mod, null), fail, block);
  B->SetInsertPoint(fail);
  B->CreateRet(null);

  B->SetInsertPoint(block);

  // Add types
  for (auto &pytype : pymod.types) {
    auto it = typeVars.find(pytype.type);
    seqassertn(it != typeVars.end(), "type not found");
    auto *typeVar = it->second;

    B->CreateCall(pyIncRef, typeVar);
    auto *status =
        B->CreateCall(pyModuleAddObject, {mod, pyString(pytype.name), typeVar});
    fail = llvm::BasicBlock::Create(*context, "failure", pyModuleInit);
    block = llvm::BasicBlock::Create(*context, "success", pyModuleInit);
    B->CreateCondBr(B->CreateICmpSLT(status, zero32), fail, block);

    B->SetInsertPoint(fail);
    B->CreateCall(pyDecRef, typeVar);
    B->CreateCall(pyDecRef, mod);
    B->CreateRet(null);

    B->SetInsertPoint(block);
  }
  B->CreateRet(mod);

  writeToObjectFile(filename);
}

void LLVMVisitor::compile(const std::string &filename, const std::string &argv0,
                          const std::vector<std::string> &libs,
                          const std::string &lflags) {
  llvm::StringRef f(filename);
  if (f.ends_with(".ll")) {
    writeToLLFile(filename);
  } else if (f.ends_with(".bc")) {
    writeToBitcodeFile(filename);
  } else if (f.ends_with(".o") || f.ends_with(".obj")) {
    writeToObjectFile(filename);
  } else if (f.ends_with(".s") || f.ends_with(".S") || f.ends_with(".asm")) {
    writeToObjectFile(filename, /*pic=*/false, /*assembly=*/true);
  } else if (f.ends_with(".so") || f.ends_with(".dylib") ||
             f.ends_with_insensitive(".dll")) {
    writeToExecutable(filename, argv0, /*library=*/true, libs, lflags);
  } else {
    writeToExecutable(filename, argv0, /*library=*/false, libs, lflags);
  }
}

namespace {
void runLLVMModule(std::unique_ptr<llvm::Module> &M,
                   std::unique_ptr<llvm::LLVMContext> &context, const Options &options,
                   PluginManager *plugins, const std::vector<std::string> &args,
                   const std::vector<std::string> &libs,
                   llvm::function_ref<void()> afterTransfer,
                   llvm::function_ref<void()> beforeExecution = [] {}) {
  Timer t1("llvm/jitlink");
  if (plugins) {
    if (auto error = plugins->loadRuntimeLibraries())
      compilationError(llvm::toString(std::move(error)));
  }
  for (auto &lib : libs) {
    std::string err;
    if (llvm::sys::DynamicLibrary::LoadLibraryPermanently(lib.c_str(), &err)) {
      compilationError(err);
    }
  }

  DebugPlugin *dbp = nullptr;
  llvm::Triple triple(M->getTargetTriple());
  auto epc = llvm::cantFail(llvm::orc::SelfExecutorProcessControl::Create(
      std::make_shared<llvm::orc::SymbolStringPool>()));

  llvm::orc::LLJITBuilder builder;
  builder.setDataLayout(M->getDataLayout());
  builder.setObjectLinkingLayerCreator(
      [&epc, &dbp](llvm::orc::ExecutionSession &es, const llvm::Triple &triple)
          -> llvm::Expected<std::unique_ptr<llvm::orc::ObjectLayer>> {
        auto L = std::make_unique<llvm::orc::ObjectLinkingLayer>(
            es, llvm::cantFail(BoehmGCJITLinkMemoryManager::Create()));
#ifdef _WIN32
        addWin64SEHRegistration(*L);
#endif
#ifndef _WIN32
        // The GDB JIT-debug registrar needs llvm_orc_registerJITLoaderGDBWrapper
        // from the ORC runtime, which isn't available on Windows.
        L->addPlugin(std::make_unique<llvm::orc::DebugObjectManagerPlugin>(
            es, llvm::cantFail(llvm::orc::createJITLoaderGDBRegistrar(es))));
#endif
        auto dbPlugin = std::make_unique<DebugPlugin>();
        dbp = dbPlugin.get();
        L->addPlugin(std::move(dbPlugin));
        return L;
      });
  auto jtmb = llvm::orc::JITTargetMachineBuilder(triple);
  jtmb.setCodeGenOptLevel(options.debug ? llvm::CodeGenOptLevel::None
                                        : llvm::CodeGenOptLevel::Aggressive);
#ifdef _WIN32
  jtmb.setCodeModel(llvm::CodeModel::Large);
#endif
  builder.setJITTargetMachineBuilder(std::move(jtmb));

  auto jit = llvm::cantFail(builder.create());
#ifdef _WIN32
  // Same as engine.cpp: resolve CRT symbols against the UCRT before the process-wide
  // search, which can otherwise pick the legacy msvcrt.dll.
  jit->getMainJITDylib().addGenerator(
      llvm::cantFail(llvm::orc::DynamicLibrarySearchGenerator::Load(
          "ucrtbase.dll", jit->getDataLayout().getGlobalPrefix())));
#endif
  jit->getMainJITDylib().addGenerator(
      llvm::cantFail(llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
          jit->getDataLayout().getGlobalPrefix())));
#ifdef _WIN32
  {
    uintptr_t handler = 0;
    if (HMODULE crt = ::GetModuleHandleW(L"vcruntime140.dll"))
      handler =
          reinterpret_cast<uintptr_t>(::GetProcAddress(crt, "__C_specific_handler"));
    // 3.5GB below the handler — MUST match memory_manager.cpp + engine.cpp so the
    // JIT slab and __C_specific_handler share a 4GB window (.xdata Pointer32NB fits).
    uintptr_t imageBase =
        handler ? (handler - 0xE0000000ull)
                : reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
    auto base = llvm::orc::ExecutorAddr(imageBase);
    llvm::orc::SymbolMap winSymbols;
    winSymbols[jit->getExecutionSession().intern("__ImageBase")] = {
        base, llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Absolute};
    // Match the handler used by the allocator and unwind registration plugin.
    // UCRT's same-named export can lie outside this image base's 4GB window.
    if (handler)
      winSymbols[jit->getExecutionSession().intern("__C_specific_handler")] = {
          llvm::orc::ExecutorAddr(handler),
          llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Absolute};
    llvm::cantFail(jit->getMainJITDylib().define(
        llvm::orc::absoluteSymbols(std::move(winSymbols))));
  }
#endif

  llvm::cantFail(jit->addIRModule({std::move(M), std::move(context)}));
  afterTransfer();
  auto mainAddr = llvm::cantFail(jit->lookup("main"));

  if (options.debug) {
    runtime::setJITErrorCallback([dbp](const runtime::JITError &e) {
      fmt::print(stderr, "{}\n{}", e.getOutput(),
                 dbp->getPrettyBacktrace(e.getBacktrace()));
      std::abort();
    });
  } else {
    runtime::setJITErrorCallback([](const runtime::JITError &e) {
      fmt::print(stderr, "{}", e.getOutput());
      std::abort();
    });
  }
  t1.log();

  try {
    beforeExecution();
    llvm::cantFail(epc->runAsMain(mainAddr, args));
  } catch (const runtime::JITError &e) {
    fmt::print(stderr, "{}\n", e.getOutput());
    std::abort();
  }
}
} // namespace

void LLVMVisitor::run(const std::vector<std::string> &args,
                      const std::vector<std::string> &libs, const char *const *envp) {
  runLLVMPipeline();
  runLLVMModule(M, context, *options, plugins, args, libs, [this] { clearLLVMData(); });
}

#define ALLOC_FAMILY "seq_alloc"

llvm::FunctionCallee LLVMVisitor::makeAllocFunc(bool atomic, bool uncollectable) {
  const std::string name =
      atomic ? (uncollectable ? "seq_alloc_atomic_uncollectable" : "seq_alloc_atomic")
             : (uncollectable ? "seq_alloc_uncollectable" : "seq_alloc");
  auto f = M->getOrInsertFunction(name, B->getPtrTy(), B->getInt64Ty());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotThrow();
  g->setReturnDoesNotAlias();
  g->setOnlyAccessesInaccessibleMemory();
  g->addRetAttr(llvm::Attribute::AttrKind::NoUndef);
  g->addRetAttr(llvm::Attribute::AttrKind::NonNull);
  g->addFnAttrs(
      llvm::AttrBuilder(*context)
          .addAllocKindAttr(llvm::AllocFnKind::Alloc | llvm::AllocFnKind::Uninitialized)
          .addAllocSizeAttr(0, {})
          .addAttribute("alloc-family", ALLOC_FAMILY));
  return f;
}

llvm::FunctionCallee LLVMVisitor::makeReallocFunc() {
  // note that seq_realloc takes arguments (ptr, new_size, old_size)
  auto f = M->getOrInsertFunction("seq_realloc", B->getPtrTy(), B->getPtrTy(),
                                  B->getInt64Ty(), B->getInt64Ty());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotThrow();
  g->addRetAttr(llvm::Attribute::AttrKind::NoUndef);
  g->addRetAttr(llvm::Attribute::AttrKind::NonNull);
  g->addParamAttr(0, llvm::Attribute::AttrKind::AllocatedPointer);
  g->addFnAttrs(llvm::AttrBuilder(*context)
                    .addAllocKindAttr(llvm::AllocFnKind::Realloc |
                                      llvm::AllocFnKind::Uninitialized)
                    .addAllocSizeAttr(1, {})
                    .addAttribute("alloc-family", ALLOC_FAMILY));
  return f;
}

llvm::FunctionCallee LLVMVisitor::makeFreeFunc() {
  auto f = M->getOrInsertFunction("seq_free", B->getVoidTy(), B->getPtrTy());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotThrow();
  g->addParamAttr(0, llvm::Attribute::AttrKind::AllocatedPointer);
  g->addFnAttrs(llvm::AttrBuilder(*context)
                    .addAllocKindAttr(llvm::AllocFnKind::Free)
                    .addAttribute("alloc-family", ALLOC_FAMILY));
  return f;
}

#undef ALLOC_FAMILY

/// Returns true if the module targets the Windows MSVC (SEH) environment.
static bool isWinMSVC(llvm::Module *M) {
  return llvm::Triple(M->getTargetTriple()).isWindowsMSVCEnvironment();
}

// Win64 passes POD aggregates of 1, 2, 4 or 8 bytes in one integer register.
// Other nonempty aggregates use caller-owned, 16-byte-aligned memory. Keep the
// classification shared by declarations, direct/indirect calls and exports.
enum class WinABIKind { Direct, Empty, Integer, Bitcast, Indirect };

static WinABIKind winABIKind(llvm::Module *module, llvm::Type *type,
                             bool result = false) {
  if (type->isVoidTy())
    return WinABIKind::Empty;
  if (type->isIntegerTy() && type->getIntegerBitWidth() > 64) {
    if (result && type->isIntegerTy(128))
      return WinABIKind::Bitcast; // Clang/GCC return __int128 in XMM0.
    return WinABIKind::Indirect;
  }
  if (!type->isAggregateType())
    return WinABIKind::Direct;
  auto size = module->getDataLayout().getTypeAllocSize(type).getFixedValue();
  if (size == 0)
    return WinABIKind::Empty;
  if (size == 1 || size == 2 || size == 4 || size == 8)
    return WinABIKind::Integer;
  return WinABIKind::Indirect;
}

static llvm::Type *winABIType(llvm::Module *module, llvm::Type *type,
                              bool result = false) {
  switch (winABIKind(module, type, result)) {
  case WinABIKind::Empty:
    return llvm::Type::getVoidTy(module->getContext());
  case WinABIKind::Integer:
    return llvm::IntegerType::get(
        module->getContext(),
        module->getDataLayout().getTypeAllocSize(type).getFixedValue() * 8);
  case WinABIKind::Bitcast:
    return llvm::FixedVectorType::get(llvm::Type::getInt64Ty(module->getContext()), 2);
  case WinABIKind::Indirect:
    return llvm::PointerType::getUnqual(module->getContext());
  default:
    return type;
  }
}

static llvm::AllocaInst *winABISlot(llvm::IRBuilder<> &builder, llvm::Type *type) {
  // A call inside a loop must reuse a fixed frame slot, rather than subtracting
  // from RSP on every iteration. Stores/loads remain at the call site.
  auto *function = builder.GetInsertBlock()->getParent();
  auto &entry = function->getEntryBlock();
  llvm::IRBuilder<> allocation(&entry, entry.getFirstInsertionPt());
  auto *slot = allocation.CreateAlloca(type);
  auto alignment = function->getParent()->getDataLayout().getABITypeAlign(type);
  slot->setAlignment(llvm::Align(std::max<uint64_t>(16, alignment.value())));
  return slot;
}

static llvm::Value *winABIEncode(llvm::Module *module, llvm::IRBuilder<> &builder,
                                 llvm::Value *value, bool result = false) {
  auto *type = value->getType();
  switch (winABIKind(module, type, result)) {
  case WinABIKind::Empty:
    return nullptr;
  case WinABIKind::Bitcast:
    return builder.CreateBitCast(value, winABIType(module, type, result));
  case WinABIKind::Integer: {
    auto *slot = winABISlot(builder, type);
    builder.CreateStore(value, slot);
    return builder.CreateLoad(winABIType(module, type), slot);
  }
  case WinABIKind::Indirect: {
    auto *slot = winABISlot(builder, type);
    builder.CreateStore(value, slot);
    return slot;
  }
  default:
    return value;
  }
}

static llvm::Value *winABIDecode(llvm::Module *module, llvm::IRBuilder<> &builder,
                                 llvm::Type *type, llvm::Value *value,
                                 bool result = false) {
  switch (winABIKind(module, type, result)) {
  case WinABIKind::Empty:
    return type->isVoidTy() ? nullptr : llvm::Constant::getNullValue(type);
  case WinABIKind::Bitcast:
    return builder.CreateBitCast(value, type);
  case WinABIKind::Integer: {
    auto *slot = winABISlot(builder, type);
    builder.CreateStore(value, slot);
    return builder.CreateLoad(type, slot);
  }
  case WinABIKind::Indirect:
    return builder.CreateLoad(type, value);
  default:
    return value;
  }
}

static llvm::FunctionType *winABISignature(llvm::Module *module,
                                           llvm::FunctionType *signature) {
  auto *result = signature->getReturnType();
  bool indirect = winABIKind(module, result, true) == WinABIKind::Indirect;
  std::vector<llvm::Type *> arguments;
  if (indirect)
    arguments.push_back(llvm::PointerType::getUnqual(module->getContext()));
  for (auto *type : signature->params())
    if (winABIKind(module, type) != WinABIKind::Empty)
      arguments.push_back(winABIType(module, type));
  return llvm::FunctionType::get(indirect ? llvm::Type::getVoidTy(module->getContext())
                                          : winABIType(module, result, true),
                                 arguments, signature->isVarArg());
}

static llvm::Value *
winABICall(llvm::Module *module, llvm::IRBuilder<> &builder, llvm::Value *callee,
           llvm::FunctionType *signature, llvm::ArrayRef<llvm::Value *> arguments,
           llvm::function_ref<llvm::Value *(llvm::FunctionType *, llvm::Value *,
                                            llvm::ArrayRef<llvm::Value *>)>
               emit) {
  auto *resultType = signature->getReturnType();
  bool indirect = winABIKind(module, resultType, true) == WinABIKind::Indirect;
  std::vector<llvm::Value *> values;
  llvm::Value *returnSlot = nullptr;
  if (indirect) {
    returnSlot = winABISlot(builder, resultType);
    values.push_back(returnSlot);
  }
  for (auto *argument : arguments)
    if (auto *value = winABIEncode(module, builder, argument))
      values.push_back(value);
  auto *result = emit(winABISignature(module, signature), callee, values);
  if (indirect)
    llvm::cast<llvm::CallBase>(result)->addParamAttr(
        0, llvm::Attribute::get(module->getContext(), llvm::Attribute::StructRet,
                                resultType));
  return winABIDecode(module, builder, resultType, indirect ? returnSlot : result,
                      true);
}

bool LLVMVisitor::needsWinExportWrapper(const Func *function) {
  return M && isWinMSVC(M.get()) && util::isExport(function) &&
         !isA<ExternalFunc>(function) && !util::isGPUKernel(function);
}

llvm::Function *LLVMVisitor::makeWinExportWrapper(llvm::StringRef name,
                                                  llvm::Function *body, bool exported) {
  auto *signature = body->getFunctionType();
  auto *wrapper = llvm::cast<llvm::Function>(
      M->getOrInsertFunction(name, winABISignature(M.get(), signature)).getCallee());
  if (exported && !options->jit)
    wrapper->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
  if (!wrapper->empty())
    return wrapper;
  wrapper->addFnAttr("codon-abi-body", body->getName());
  auto *entry = llvm::BasicBlock::Create(*context, "entry", wrapper);
  llvm::IRBuilder<> builder(entry);
  auto *resultType = signature->getReturnType();
  bool indirect = winABIKind(M.get(), resultType, true) == WinABIKind::Indirect;
  auto argument = wrapper->arg_begin();
  llvm::Value *returnSlot = indirect ? &*argument++ : nullptr;
  if (indirect)
    wrapper->addParamAttr(
        0, llvm::Attribute::get(*context, llvm::Attribute::StructRet, resultType));
  std::vector<llvm::Value *> values;
  for (auto *type : signature->params()) {
    auto *native =
        winABIKind(M.get(), type) == WinABIKind::Empty ? nullptr : &*argument++;
    values.push_back(winABIDecode(M.get(), builder, type, native));
  }
  auto *result = builder.CreateCall(body, values);
  if (indirect) {
    builder.CreateStore(result, returnSlot);
    builder.CreateRetVoid();
  } else if (winABIKind(M.get(), resultType, true) == WinABIKind::Empty) {
    builder.CreateRetVoid();
  } else {
    builder.CreateRet(winABIEncode(M.get(), builder, result, true));
  }
  return wrapper;
}

llvm::Function *LLVMVisitor::getFunctionValue(const Func *function) {
  auto *body = getFunc(function);
  if (!body || !isWinMSVC(M.get()) || isA<ExternalFunc>(function) ||
      util::isGPUKernel(function))
    return body;
  bool exported = needsWinExportWrapper(function);
  if (!exported &&
      winABISignature(M.get(), body->getFunctionType()) == body->getFunctionType())
    return body;
  // An earlier JIT cell already emitted an exported function's native wrapper.
  if (options->jit && exported && body->isDeclaration())
    return llvm::cast<llvm::Function>(
        M->getOrInsertFunction(getNameForFunction(function),
                               winABISignature(M.get(), body->getFunctionType()))
            .getCallee());
  if (auto found = winCallbacks.find(body); found != winCallbacks.end())
    return found->second;
  auto *wrapper =
      makeWinExportWrapper((body->getName() + ".c_callback").str(), body, false);
  // JIT cells can take the same function's address repeatedly. Weak definitions
  // give it one stable native entry point without changing internal body calls.
  wrapper->setLinkage(options->jit ? llvm::GlobalValue::WeakODRLinkage
                                   : llvm::GlobalValue::PrivateLinkage);
  winCallbacks.emplace(body, wrapper);
  return wrapper;
}

void LLVMVisitor::prepareWinExports() {
  if (!isWinMSVC(M.get()))
    return;
  std::vector<std::pair<llvm::Function *, std::string>> exports;
  for (auto &function : *M)
    if (function.hasFnAttribute("codon-c-export") && !function.isDeclaration())
      exports.emplace_back(
          &function,
          function.getFnAttribute("codon-c-export").getValueAsString().str());
  for (auto &[body, name] : exports) {
    body->removeFnAttr("codon-c-export");
    body->setName(name + ".codon");
    body->setLinkage(options->jit ? llvm::GlobalValue::ExternalLinkage
                                  : llvm::GlobalValue::PrivateLinkage);
    body->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
    if (auto callback = winCallbacks.find(body); callback != winCallbacks.end()) {
      auto *wrapper = callback->second;
      wrapper->setName(name);
      wrapper->setLinkage(llvm::GlobalValue::ExternalLinkage);
      wrapper->addFnAttr("codon-abi-body", body->getName());
      if (!options->jit)
        wrapper->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
    } else {
      makeWinExportWrapper(name, body);
    }
  }
}

llvm::FunctionCallee LLVMVisitor::makePersonalityFunc() {
  if (isWinMSVC(&*M)) {
    return M->getOrInsertFunction(
        "__C_specific_handler",
        llvm::FunctionType::get(B->getInt32Ty(), /*isVarArg=*/true));
  }
  return M->getOrInsertFunction("seq_personality", B->getInt32Ty(), B->getInt32Ty(),
                                B->getInt32Ty(), B->getInt64Ty(), B->getPtrTy(),
                                B->getPtrTy());
}

llvm::FunctionCallee LLVMVisitor::makeWinEHFilter() {
  auto *filterTy =
      llvm::FunctionType::get(B->getInt32Ty(), {B->getPtrTy(), B->getPtrTy()}, false);
  // Real filter, resolved against codonrt (JIT: a far-loaded DLL; AOT: import thunk).
  auto realFilter = M->getOrInsertFunction("seq_exc_filter", filterTy);
  if (!isWinMSVC(&*M))
    return realFilter;

  static const char *thunkName = "seq_exc_filter.thunk";
  if (auto *existing = M->getFunction(thunkName))
    return llvm::FunctionCallee(filterTy, existing);

  // The catchpad scope table emits the filter as an `.xdata` image-relative
  // (Pointer32NB) reloc = filter - __ImageBase(anchor). codonrt's `seq_exc_filter`
  // can be >4GB from the anchor under ASLR → that 32-bit value overflows and JIT
  // materialization aborts. Reference an in-module thunk instead (compiled into the
  // JIT slab, which `allocateNearImage` keeps within the 4GB window, so its IMGREL
  // fits) and reach the real filter through a 64-bit pointer (a Pointer64 reloc,
  // which has no 4GB range limit). On AOT the pointer resolves to the in-image
  // import thunk, so the same code is correct there too.
  auto *ptrGlobal = new llvm::GlobalVariable(
      *M, B->getPtrTy(), /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
      llvm::cast<llvm::Constant>(realFilter.getCallee()), "seq_exc_filter.addr");

  auto *thunk = llvm::cast<llvm::Function>(
      M->getOrInsertFunction(thunkName, filterTy).getCallee());
  thunk->setLinkage(llvm::GlobalValue::PrivateLinkage);
  auto *saved = B->GetInsertBlock();
  auto savedPt = saved ? B->GetInsertPoint() : llvm::BasicBlock::iterator();
  auto *entry = llvm::BasicBlock::Create(*context, "entry", thunk);
  B->SetInsertPoint(entry);
  auto *fp = B->CreateLoad(B->getPtrTy(), ptrGlobal);
  auto *call = B->CreateCall(filterTy, fp, {thunk->getArg(0), thunk->getArg(1)});
  B->CreateRet(call);
  if (saved)
    B->SetInsertPoint(saved, savedPt);
  return llvm::FunctionCallee(filterTy, thunk);
}

llvm::FunctionCallee LLVMVisitor::makeExcAllocFunc() {
  auto f = M->getOrInsertFunction("seq_alloc_exc", B->getPtrTy(), B->getPtrTy());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotThrow();
  return f;
}

llvm::FunctionCallee LLVMVisitor::makeThrowFunc() {
  auto f = M->getOrInsertFunction("seq_throw", B->getVoidTy(), B->getPtrTy());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotReturn();
  return f;
}

llvm::FunctionCallee LLVMVisitor::makeTerminateFunc() {
  auto f = M->getOrInsertFunction("seq_terminate", B->getVoidTy(), B->getPtrTy());
  auto *g = cast<llvm::Function>(f.getCallee());
  g->setDoesNotReturn();
  return f;
}

llvm::StructType *LLVMVisitor::getTypeInfoType() {
  return llvm::StructType::get(B->getInt32Ty());
}

llvm::StructType *LLVMVisitor::getPadType() {
  return llvm::StructType::get(B->getPtrTy(), B->getInt32Ty());
}

namespace {
int typeIdxLookup(Type *type) {
  if (!type)
    return runtime::CATCH_ALL_SELECTOR;
  if (auto *info = type->getRuntimeInfo(); info && info->exceptionBase == type)
    return runtime::BASE_EXCEPTION_SELECTOR;
  auto *M = type->getModule();
  return M->getCache()->getRealizationId(type->getAstType()->getClass());
}
} // namespace

llvm::GlobalVariable *LLVMVisitor::getTypeIdxVar(Type *type) {
  auto *typeInfoType = getTypeInfoType();
  const std::string name = type ? type->getName() : "";
  const std::string typeVarName = "codon.typeidx." + (type ? name : "<all>");
  auto *tidx = M->getGlobalVariable(typeVarName);
  int idx = typeIdxLookup(type);
  if (!tidx) {
    tidx = new llvm::GlobalVariable(
        *M, typeInfoType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantStruct::get(typeInfoType, B->getInt32(idx)), typeVarName);
    tidx->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  }
  return tidx;
}

int LLVMVisitor::getTypeIdx(Type *catchType) { return typeIdxLookup(catchType); }

llvm::Value *LLVMVisitor::call(llvm::FunctionCallee callee,
                               llvm::ArrayRef<llvm::Value *> args) {
  B->SetInsertPoint(block);
  if ((trycatch.empty() && finally.empty()) || options->noexc) {
    auto *target = llvm::dyn_cast<llvm::Function>(callee.getCallee());
    if (!options->noexc && isWinMSVC(M.get()) &&
        func->hasFnAttribute("codon.seh.scopes") && target &&
        target->getName() == "seq_throw") {
      // Give a rethrow outside all local handlers an explicit unwind-to-caller
      // edge, so SEH scope ranges cannot absorb it into an earlier try region.
      auto *normal = llvm::BasicBlock::Create(*context, "throw.unreachable", func);
      auto *unwind = llvm::BasicBlock::Create(*context, "throw.unwind", func);
      auto *result = B->CreateInvoke(callee, normal, unwind, args);
      B->SetInsertPoint(unwind);
      auto *cleanup = B->CreateCleanupPad(llvm::ConstantTokenNone::get(*context));
      // Keep this boundary through optimization: erasing an empty cleanup can
      // make SEH range coalescing protect the rethrow with an earlier handler.
      llvm::OperandBundleDef bundle("funclet", llvm::ArrayRef<llvm::Value *>(cleanup));
      B->CreateCall(
          llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::sideeffect), {},
          {bundle});
      B->CreateCleanupRet(cleanup, nullptr);
      block = normal;
      B->SetInsertPoint(block);
      return result;
    }
    return B->CreateCall(callee, args);
  } else {
    auto *normalBlock = llvm::BasicBlock::Create(*context, "invoke.normal", func);
    // use non-empty of finally-stack and try-stack, or whichever is most recent if both
    // are non-empty
    auto *unwindBlock =
        finally.empty()
            ? trycatch.back().exceptionBlock
            : (trycatch.empty()
                   ? finally.back().finallyExceptionBlock
                   : (trycatch.back().sequenceNumber > finally.back().sequenceNumber
                          ? trycatch.back().exceptionBlock
                          : finally.back().finallyExceptionBlock));
    auto *result = B->CreateInvoke(callee, normalBlock, unwindBlock, args);
    block = normalBlock;
    B->SetInsertPoint(block);
    return result;
  }
}

static int nextSequenceNumber = 0;

void LLVMVisitor::enterLoop(LoopData data) {
  loops.push_back(std::move(data));
  loops.back().sequenceNumber = nextSequenceNumber++;
}

void LLVMVisitor::exitLoop() {
  seqassertn(!loops.empty(), "no loops present");
  loops.pop_back();
}

void LLVMVisitor::enterTry(TryCatchData data) {
  // Only functions with local SEH scopes need an explicit rethrow boundary.
  // Direct raises must inline into the caller's invoke edge without an extra
  // cleanup, so values live into the caller's catch are spilled on that edge.
  if (isWinMSVC(M.get()))
    func->addFnAttr("codon.seh.scopes");
  trycatch.push_back(std::move(data));
  trycatch.back().sequenceNumber = nextSequenceNumber++;
}

void LLVMVisitor::exitTry() {
  seqassertn(!trycatch.empty(), "no try catches present");
  trycatch.pop_back();
}

void LLVMVisitor::enterFinally(TryCatchData data) {
  finally.push_back(std::move(data));
  finally.back().sequenceNumber = nextSequenceNumber++;
}

void LLVMVisitor::exitFinally() {
  seqassertn(!finally.empty(), "no finally present");
  finally.pop_back();
}

void LLVMVisitor::enterCatch(CatchData data) {
  catches.push_back(std::move(data));
  catches.back().sequenceNumber = nextSequenceNumber++;
}

void LLVMVisitor::exitCatch() {
  seqassertn(!catches.empty(), "no catches present");
  catches.pop_back();
}

LLVMVisitor::TryCatchData *LLVMVisitor::getInnermostTryCatch() {
  if (trycatch.empty())
    return finally.empty() ? nullptr : &finally.back();
  if (finally.empty())
    return &trycatch.back();
  return trycatch.back().sequenceNumber > finally.back().sequenceNumber
             ? &trycatch.back()
             : &finally.back();
}

LLVMVisitor::TryCatchData *LLVMVisitor::getInnermostTryCatchBeforeLoop() {
  if (!trycatch.empty() &&
      (loops.empty() || trycatch.back().sequenceNumber > loops.back().sequenceNumber))
    return &trycatch.back();
  return nullptr;
}

/*
 * General values, module, functions, vars
 */

void LLVMVisitor::visit(const Module *x) {
  // initialize module
  M = makeModule(*context, getSrcInfo(x));

  // args variable
  seqassertn(x->getArgvVar()->isGlobal(), "argv var is not global");
  seqassertn(x->getArgcVar()->isGlobal(), "argc var is not global");
  registerGlobal(x->getArgvVar());
  registerGlobal(x->getArgcVar());

  // set up global variables and initialize functions
  bool profiling = CompileProfiler::get().enabled();
  {
    CompileProfiler::StageScope globScope("llvisitor_globals");
    auto snap0 = profiling ? CompileProfiler::get().snapshotIRToLLVM()
                           : CompileProfiler::IRToLLVMFuncSnapshot{};
    uint64_t gCount = 0;
    for (auto *var : *x) {
      registerGlobal(var);
      gCount++;
    }
    if (profiling) {
      auto snap1 = CompileProfiler::get().snapshotIRToLLVM();
      CompileProfiler::get().setCounter("ir_globals_count", gCount);
      CompileProfiler::get().setStageMs("llvisitor_globals_di",
                                        snap1.diMs - snap0.diMs);
      CompileProfiler::get().setCounter("globals_di_nodes",
                                        snap1.diNodes - snap0.diNodes);
    }
  }

  // process functions
  {
    CompileProfiler::StageScope funcsScope("llvisitor_funcs");
    uint64_t fCount = 0;
    for (auto *var : *x) {
      if (auto *f = cast<Func>(var)) {
        fCount++;
        if (profiling) {
          auto snap0 = CompileProfiler::get().snapshotIRToLLVM();
          auto t0 = CompileProfiler::Clock::now();
          process(f);
          double ms = std::chrono::duration<double, std::milli>(
                          CompileProfiler::Clock::now() - t0)
                          .count();
          auto snap1 = CompileProfiler::get().snapshotIRToLLVM();
          CompileProfiler::IRToLLVMFuncEntry entry;
          entry.name = f->getName();
          entry.llvmName = getLLVMNameForFunction(f);
          entry.tmpl = f->getUnmangledName();
          if (auto *parent = f->getParentType())
            entry.tmpl = parent->getName() + "." + entry.tmpl;
          entry.ms = ms;
          entry.diMs = snap1.diMs - snap0.diMs;
          entry.diCalls = snap1.diCalls - snap0.diCalls;
          entry.diNodes = snap1.diNodes - snap0.diNodes;
          entry.rttiMs = snap1.rttiMs - snap0.rttiMs;
          entry.rttiCalls = snap1.rttiCalls - snap0.rttiCalls;
          if (auto *bf = cast<BodiedFunc>(f)) {
            entry.args = std::distance(bf->arg_begin(), bf->arg_end());
            entry.locals = std::distance(bf->begin(), bf->end());
            entry.isGenerator = bf->isGenerator() || bf->isAsync();
          }
          if (auto *lf = M->getFunction(entry.llvmName)) {
            for (const auto &bb : *lf) {
              entry.bbs++;
              for (const auto &inst : bb) {
                entry.insts++;
                if (llvm::isa<llvm::AllocaInst>(&inst))
                  entry.allocas++;
                else if (llvm::isa<llvm::DbgInfoIntrinsic>(&inst))
                  entry.dbgInsts++;
              }
            }
          }
          CompileProfiler::get().recordIRToLLVMFunc(entry);
        } else {
          process(f);
        }
      }
    }
    if (profiling)
      CompileProfiler::get().setCounter("ir_funcs_count", fCount);
  }

  const Func *main = x->getMainFunc();
  llvm::FunctionCallee realMain = makeLLVMFunction(main);
  {
    CompileProfiler::StageScope mainScope("llvisitor_main");
    process(main);
  }
  if (!options->jit)
    finalizeAOTRuntimeTypeInfo(x);
  setDebugInfoForNode(nullptr);

  // build canonical main function
  auto *strType = llvm::StructType::get(*context, {B->getPtrTy(), B->getInt64Ty()});
  auto *initFunc = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("seq_init", B->getVoidTy(), B->getInt32Ty()).getCallee());
  auto *strlenFunc = llvm::cast<llvm::Function>(
      M->getOrInsertFunction("strlen", B->getInt64Ty(), B->getPtrTy()).getCallee());

  // check if main exists already as an exported function
  const std::string mainName = M->getFunction("main") ? MAIN_UNCLASH : "main";
  auto *canonicalMainFunc = llvm::cast<llvm::Function>(
      M->getOrInsertFunction(mainName, B->getInt32Ty(), B->getInt32Ty(),
                             B->getPtrTy()->getPointerTo())
          .getCallee());

  canonicalMainFunc->setPersonalityFn(
      llvm::cast<llvm::Constant>(makePersonalityFunc().getCallee()));
  auto argiter = canonicalMainFunc->arg_begin();
  auto *argc = argiter++;
  auto *argv = argiter;
  argc->setName("argc");
  argv->setName("argv");

  // The following generates code to put program arguments in an array, i.e.:
  //    for (int i = 0; i < argc; i++)
  //      array[i] = {strlen(argv[i]), argv[i]}
  auto *entryBlock = llvm::BasicBlock::Create(*context, "entry", canonicalMainFunc);
  auto *loopBlock = llvm::BasicBlock::Create(*context, "loop", canonicalMainFunc);
  auto *bodyBlock = llvm::BasicBlock::Create(*context, "body", canonicalMainFunc);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "exit", canonicalMainFunc);

  B->SetInsertPoint(entryBlock);
  auto allocFunc = makeAllocFunc(/*atomic=*/false);
  auto *len = B->CreateZExt(argc, B->getInt64Ty());
  auto *elemSize = B->getInt64(M->getDataLayout().getTypeAllocSize(strType));
  auto *allocSize = B->CreateMul(len, elemSize);
  auto *ptr = B->CreateCall(allocFunc, allocSize);
  B->CreateBr(loopBlock);

  B->SetInsertPoint(loopBlock);
  auto *control = B->CreatePHI(B->getInt32Ty(), 2, "i");
  auto *next = B->CreateAdd(control, B->getInt32(1), "next");
  auto *cond = B->CreateICmpSLT(control, argc);
  control->addIncoming(B->getInt32(0), entryBlock);
  control->addIncoming(next, bodyBlock);
  B->CreateCondBr(cond, bodyBlock, exitBlock);

  B->SetInsertPoint(bodyBlock);
  auto *arg = B->CreateLoad(B->getPtrTy(), B->CreateGEP(B->getPtrTy(), argv, control));
  auto *argLen = B->CreateZExtOrTrunc(B->CreateCall(strlenFunc, arg), B->getInt64Ty());
  llvm::Value *str = llvm::UndefValue::get(strType);
  str = B->CreateInsertValue(str, arg, 0);
  str = B->CreateInsertValue(str, argLen, 1);
  B->CreateStore(str, B->CreateGEP(strType, ptr, control));
  B->CreateBr(loopBlock);

  B->SetInsertPoint(exitBlock);
  auto *argvStorage = getVar(x->getArgvVar());
  seqassertn(argvStorage, "argv storage missing");
  B->CreateStore(ptr, argvStorage);

  auto *argcStorage = getVar(x->getArgcVar());
  seqassertn(argcStorage, "argc storage missing");
  B->CreateStore(len, argcStorage);

  const int flags = (options->debug ? SEQ_FLAG_DEBUG : 0) |
                    (options->capture ? SEQ_FLAG_CAPTURE_OUTPUT : 0) |
                    (options->standalone ? SEQ_FLAG_STANDALONE : 0);
  B->CreateCall(initFunc, B->getInt32(flags));

  // Put the entire program in a new function
  {
    auto *proxyMainTy = llvm::FunctionType::get(B->getVoidTy(), {}, false);
    auto *proxyMain = llvm::cast<llvm::Function>(
        M->getOrInsertFunction("codon.proxy_main", proxyMainTy).getCallee());
    proxyMain->setLinkage(llvm::GlobalValue::PrivateLinkage);
    proxyMain->setPersonalityFn(
        llvm::cast<llvm::Constant>(makePersonalityFunc().getCallee()));
    auto *proxyBlockEntry = llvm::BasicBlock::Create(*context, "entry", proxyMain);
    auto *proxyBlockMain = llvm::BasicBlock::Create(*context, "main", proxyMain);
    auto *proxyBlockExit = llvm::BasicBlock::Create(*context, "exit", proxyMain);
    B->SetInsertPoint(proxyBlockEntry);

    auto *shouldExit = B->getFalse();
    B->CreateCondBr(shouldExit, proxyBlockExit, proxyBlockMain);

    B->SetInsertPoint(proxyBlockExit);
    B->CreateRetVoid();

    // invoke real main
    auto *normal = llvm::BasicBlock::Create(*context, "normal", proxyMain);
    auto *unwind = llvm::BasicBlock::Create(*context, "unwind", proxyMain);
    B->SetInsertPoint(proxyBlockMain);
    B->CreateInvoke(realMain, normal, unwind);

    B->SetInsertPoint(unwind);
    if (isWinMSVC(&*M)) {
      // Win64 funclet form of the proxy-main catch-all: catchswitch -> catchpad
      // [seq_exc_filter]; recover the TLS-stashed Codon exception via
      // seq_exc_current() (carrying the required funclet operand bundle) and
      // terminate.
      auto *cs =
          B->CreateCatchSwitch(llvm::ConstantTokenNone::get(*context), nullptr, 1);
      auto *catchBlock = llvm::BasicBlock::Create(*context, "catch", proxyMain);
      cs->addHandler(catchBlock);
      B->SetInsertPoint(catchBlock);
      auto *filter = makeWinEHFilter().getCallee();
      auto *cp = B->CreateCatchPad(cs, {filter});
      llvm::OperandBundleDef bundle("funclet", llvm::ArrayRef<llvm::Value *>(cp));
      auto excCurrent = M->getOrInsertFunction("seq_exc_current", B->getPtrTy());
      auto *unwindException = B->CreateCall(excCurrent, {}, {bundle});
      B->CreateCall(makeTerminateFunc(), {unwindException}, {bundle});
      B->CreateUnreachable();
    } else {
      auto *caughtResult = B->CreateLandingPad(getPadType(), 1);
      caughtResult->setCleanup(true);
      caughtResult->addClause(getTypeIdxVar(nullptr));
      auto *unwindException = B->CreateExtractValue(caughtResult, 0);
      B->CreateCall(makeTerminateFunc(), unwindException);
      B->CreateUnreachable();
    }

    B->SetInsertPoint(normal);
    B->CreateRetVoid();

    // actually make the call
    B->SetInsertPoint(exitBlock);
    B->CreateCall(proxyMain);
  }

  B->SetInsertPoint(exitBlock);
  B->CreateRet(B->getInt32(0));

  // make sure allocation functions have the correct attributes
  if (M->getFunction("seq_alloc"))
    makeAllocFunc(/*atomic=*/false, /*uncollectable=*/false);
  if (M->getFunction("seq_alloc_atomic"))
    makeAllocFunc(/*atomic=*/true, /*uncollectable=*/false);
  if (M->getFunction("seq_alloc_uncollectable"))
    makeAllocFunc(/*atomic=*/false, /*uncollectable=*/true);
  if (M->getFunction("seq_alloc_atomic_uncollectable"))
    makeAllocFunc(/*atomic=*/true, /*uncollectable=*/true);
  if (M->getFunction("seq_realloc"))
    makeReallocFunc();
  if (M->getFunction("seq_free"))
    makeFreeFunc();
}

llvm::DISubprogram *LLVMVisitor::getDISubprogramForFunc(const Func *x) {
  auto *srcInfo = getSrcInfo(x);
  auto *file = db.getFile(srcInfo->file);
  auto *derivedType = llvm::cast<llvm::DIDerivedType>(getDIType(x->getType()));
  auto *subroutineType =
      llvm::cast<llvm::DISubroutineType>(derivedType->getRawBaseType());

  std::string baseName = x->getUnmangledName();
  if (auto *parent = x->getParentType())
    baseName = parent->getName() + "." + baseName;
  auto *subprogram = db.builder->createFunction(
      file, baseName, getLLVMNameForFunction(x), file, srcInfo->line, subroutineType,
      /*ScopeLine=*/0, llvm::DINode::FlagZero,
      llvm::DISubprogram::toSPFlags(/*IsLocalToUnit=*/true,
                                    /*IsDefinition=*/true,
                                    /*IsOptimized=*/!options->debug));
  return subprogram;
}

llvm::Function *LLVMVisitor::makeLLVMFunction(const Func *x, bool declarationOnly) {
  // process LLVM functions in full immediately
  if (auto *llvmFunc = cast<LLVMFunc>(x); llvmFunc && !declarationOnly) {
    auto *oldFunc = func;
    process(llvmFunc);
    setDebugInfoForNode(nullptr);
    auto *newFunc = func;
    if (needsWinExportWrapper(x))
      newFunc->addFnAttr("codon-c-export", getNameForFunction(x));
    func = oldFunc;
    return newFunc;
  }

  auto *funcType = cast<FuncType>(x->getType());
  auto *returnType = getLLVMType(funcType->getReturnType());
  std::vector<llvm::Type *> argTypes;
  for (const auto &argType : *funcType) {
    argTypes.push_back(getLLVMType(argType));
  }

  const std::string functionName = getLLVMNameForFunction(x);
  const bool isExternal = bool(cast<ExternalFunc>(x));
  const bool winABI = isExternal && isWinMSVC(M.get());
  auto *signature =
      llvm::FunctionType::get(returnType, argTypes, funcType->isVariadic());
  auto *llvmFuncType = winABI ? winABISignature(M.get(), signature) : signature;
  auto *f = llvm::cast<llvm::Function>(
      M->getOrInsertFunction(functionName, llvmFuncType).getCallee());
  if (winABI && winABIKind(M.get(), returnType, true) == WinABIKind::Indirect)
    f->addParamAttr(
        0, llvm::Attribute::get(*context, llvm::Attribute::StructRet, returnType));
  if (needsWinExportWrapper(x))
    f->addFnAttr("codon-c-export", getNameForFunction(x));
  if (options->debug && !isExternal && !declarationOnly) {
    f->setSubprogram(getDISubprogramForFunc(x));
  }
  return f;
}

void LLVMVisitor::makeYield(llvm::Value *value, bool finalYield) {
  B->SetInsertPoint(block);
  if (value) {
    seqassertn(coro.promise, "promise is null");
    B->CreateStore(value, coro.promise);
  }
  llvm::FunctionCallee coroSuspend =
      llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_suspend);
  auto *suspendResult = B->CreateCall(
      coroSuspend, {llvm::ConstantTokenNone::get(*context), B->getInt1(finalYield)});

  block = llvm::BasicBlock::Create(*context, "yield.new", func);

  seqassertn(coro.suspend && coro.cleanup, "suspend and/or cleanup is null");
  auto *inst = B->CreateSwitch(suspendResult, coro.suspend, 2);
  inst->addCase(B->getInt8(0), block);
  inst->addCase(B->getInt8(1), coro.cleanup);
}

void LLVMVisitor::visit(const ExternalFunc *x) {
  func = M->getFunction(getLLVMNameForFunction(x));
  if (!func) {
    func = makeLLVMFunction(x);
    insertFunc(x, func);
  }
  coro = {};
  func->setDoesNotThrow();
  func->setWillReturn();
  if (util::hasAttribute(x, LLVM_MEMORY_NONE_ATTR))
    func->setDoesNotAccessMemory();
  if (util::hasAttribute(x, LLVM_NO_FREE_ATTR))
    func->addFnAttr(llvm::Attribute::NoFree);
  if (util::hasAttribute(x, LLVM_NO_CAPTURE_ATTR)) {
    for (auto &argument : func->args()) {
      if (argument.getType()->isPointerTy())
        argument.addAttr(llvm::Attribute::NoCapture);
    }
  }
}

void LLVMVisitor::visit(const InternalFunc *x) {
  seqassertn(x->hasValidIntrinsicSignature(), "invalid intrinsic signature: {}",
             x->getIntrinsicName());
  if (x->isTypeQuery())
    return;
  func = M->getFunction(getLLVMNameForFunction(x));
  coro = {};
  seqassertn(func, "{} not inserted", *x);
  setDebugInfoForNode(x);

  func->setLinkage(llvm::GlobalValue::PrivateLinkage);
  if (!options->debug ||
      x->getIntrinsic() != InternalFunc::Intrinsic::TYPEINFO_LOOKUP)
    func->addFnAttr(llvm::Attribute::AttrKind::AlwaysInline);
  if (!options->jit &&
      x->getIntrinsic() == InternalFunc::Intrinsic::TYPEINFO_LOOKUP) {
    aotTypeInfoLookup = func;
    return;
  }
  std::vector<llvm::Value *> args;
  for (auto it = func->arg_begin(); it != func->arg_end(); ++it) {
    args.push_back(it);
  }
  block = llvm::BasicBlock::Create(*context, "entry", func);
  B->SetInsertPoint(block);
  auto *result = codegenIntrinsic(x, args);
  if (B->GetInsertBlock()->getTerminator())
    return;

  seqassertn(result, "internal function {} not found", *x);
  B->CreateRet(result);
}

std::string LLVMVisitor::buildLLVMCodeString(const LLVMFunc *x) {
  auto *funcType = cast<FuncType>(x->getType());
  seqassertn(funcType, "{} is not a function type", *x->getType());
  std::string bufStr;
  llvm::raw_string_ostream buf(bufStr);

  // build function signature
  buf << "define ";
  getLLVMType(funcType->getReturnType())->print(buf);
  buf << " @\"" << getLLVMNameForFunction(x) << "\"(";
  const int numArgs = std::distance(x->arg_begin(), x->arg_end());
  int argIndex = 0;
  for (auto it = x->arg_begin(); it != x->arg_end(); ++it) {
    getLLVMType((*it)->getType())->print(buf);
    buf << " %" << (*it)->getName();
    if (argIndex < numArgs - 1)
      buf << ", ";
    ++argIndex;
  }
  buf << ")";
  std::string signature = buf.str();
  bufStr.clear();

  // replace literal '{' and '}'
  std::string::size_type n = 0;
  while ((n = signature.find("{", n)) != std::string::npos) {
    signature.replace(n, 1, "{{");
    n += 2;
  }
  n = 0;
  while ((n = signature.find("}", n)) != std::string::npos) {
    signature.replace(n, 1, "}}");
    n += 2;
  }

  // build remaining code
  auto body = x->getLLVMBody();
  buf << x->getLLVMDeclarations() << "\n" << signature << " {{\n" << body << "\n}}";
  return buf.str();
}

void LLVMVisitor::visit(const LLVMFunc *x) {
  func = M->getFunction(getLLVMNameForFunction(x));
  coro = {};
  if (func)
    return;

  if (isWinMSVC(M.get()) && util::hasAttribute(x, LLVM_C_CALL_ATTR)) {
    // Function values and dlsym pointers use C-compatible entry points. Keep the
    // generated adapter's logical signature and marshal its indirect call just
    // like a direct ExternalFunc call.
    auto *signature = getLLVMFuncType(x->getType());
    func = llvm::Function::Create(signature, llvm::GlobalValue::PrivateLinkage,
                                  getLLVMNameForFunction(x), M.get());
    func->addFnAttr(llvm::Attribute::AlwaysInline);
    if (options->debug)
      func->setSubprogram(getDISubprogramForFunc(x));
    auto *entry = llvm::BasicBlock::Create(*context, "entry", func);
    llvm::IRBuilder<> builder(entry);
    if (options->debug && func->getSubprogram()) {
      auto *src = getSrcInfo(x);
      builder.SetCurrentDebugLocation(
          llvm::DILocation::get(*context, src->line, src->col, func->getSubprogram()));
    }

    std::vector<llvm::Value *> arguments;
    auto *tuple = func->getArg(1);
    auto *tupleType = llvm::cast<llvm::StructType>(tuple->getType());
    std::vector<llvm::Type *> argumentTypes;
    for (unsigned i = 0; i < tupleType->getNumElements(); ++i) {
      arguments.push_back(builder.CreateExtractValue(tuple, i));
      argumentTypes.push_back(tupleType->getElementType(i));
    }
    auto *nativeSignature =
        llvm::FunctionType::get(signature->getReturnType(), argumentTypes, false);
    auto *result = winABICall(M.get(), builder, func->getArg(0), nativeSignature,
                              arguments, [&](auto *type, auto *callee, auto args) {
                                return builder.CreateCall(type, callee, args);
                              });
    if (signature->getReturnType()->isVoidTy())
      builder.CreateRetVoid();
    else
      builder.CreateRet(result);
    return;
  }

  // build code
  std::string code = buildLLVMCodeString(x);

  // format code
  fmt::dynamic_format_arg_store<fmt::format_context> store;
  for (auto it = x->literal_begin(); it != x->literal_end(); ++it) {
    if (it->isStatic()) {
      store.push_back(it->getStaticValue());
    } else if (it->isStaticStr()) {
      store.push_back(it->getStaticStringValue());
    } else if (it->isType()) {
      auto *llvmType = getLLVMType(it->getTypeValue());
      std::string bufStr;
      llvm::raw_string_ostream buf(bufStr);
      llvmType->print(buf);
      store.push_back(buf.str());
    } else {
      seqassertn(0, "formatting failed");
    }
  }
  code = fmt::vformat(code, store);

  llvm::SMDiagnostic err;
  std::unique_ptr<llvm::MemoryBuffer> buf = llvm::MemoryBuffer::getMemBuffer(code);
  seqassertn(buf, "could not create buffer");
  std::unique_ptr<llvm::Module> sub =
      llvm::parseIR(buf->getMemBufferRef(), err, *context);
  if (!sub) {
    std::string bufStr;
    llvm::raw_string_ostream buf(bufStr);
    err.print("LLVM", buf);
    compilationError(fmt::format("{} ({})", buf.str(), x->getName()));
  }
  sub->setDataLayout(M->getDataLayout());

  llvm::Linker L(*M);
  const bool fail = L.linkInModule(std::move(sub));
  seqassertn(!fail, "linking failed");
  func = M->getFunction(getLLVMNameForFunction(x));
  seqassertn(func, "function not linked in");
  func->setLinkage(llvm::GlobalValue::PrivateLinkage);
  func->addFnAttr(llvm::Attribute::AttrKind::AlwaysInline);
  if (options->debug)
    func->setSubprogram(getDISubprogramForFunc(x));

  // set up debug info
  // for now we just set all to func's source location
  auto *srcInfo = getSrcInfo(x);
  const bool heapAccess = util::hasAttribute(x, LLVM_HEAP_ACCESS_ATTR);
  auto heapAlign = getHeapAlignment(M->getDataLayout());
  for (auto &block : *func) {
    for (auto &inst : block) {
      if (heapAccess) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst))
          load->setAlignment(std::min(load->getAlign(), heapAlign));
        else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst))
          store->setAlignment(std::min(store->getAlign(), heapAlign));
      }
      if (options->debug && !inst.getDebugLoc() && func->getSubprogram()) {
        inst.setDebugLoc(llvm::DebugLoc(llvm::DILocation::get(
            *context, srcInfo->line, srcInfo->col, func->getSubprogram())));
      }
    }
  }
}

void LLVMVisitor::visit(const BodiedFunc *x) {
  func = M->getFunction(getLLVMNameForFunction(x));
  coro = {};
  seqassertn(func, "{} not inserted", *x);
  setDebugInfoForNode(x);

  if (x->isJIT()) {
    func->addFnAttr(llvm::Attribute::get(*context, "jit"));
  }
  if (x->isJIT() || util::isExport(x)) {
    func->setLinkage(llvm::GlobalValue::ExternalLinkage);
  } else {
    func->setLinkage(llvm::GlobalValue::PrivateLinkage);
  }
  if (util::isInline(x)) {
    func->addFnAttr(llvm::Attribute::AttrKind::AlwaysInline);
  }
  if (util::isNoInline(x)) {
    func->addFnAttr(llvm::Attribute::AttrKind::NoInline);
  }
  if (util::isGPUKernel(x)) {
    func->addFnAttr(llvm::Attribute::AttrKind::NoInline);
    func->addFnAttr(llvm::Attribute::get(*context, "kernel"));
    func->setLinkage(llvm::GlobalValue::ExternalLinkage);
  }
  if (!options->noexc)
    func->setPersonalityFn(
        llvm::cast<llvm::Constant>(makePersonalityFunc().getCallee()));

  auto *funcType = cast<FuncType>(x->getType());
  seqassertn(funcType, "{} is not a function type", *x->getType());
  auto *returnType = funcType->getReturnType();
  auto *entryBlock = llvm::BasicBlock::Create(*context, "entry", func);
  B->SetInsertPoint(entryBlock);

  // set up arguments and other symbols
  seqassertn(std::distance(func->arg_begin(), func->arg_end()) ==
                 std::distance(x->arg_begin(), x->arg_end()),
             "argument length does not match");
  unsigned argIdx = 1;
  auto argIter = func->arg_begin();
  for (auto varIter = x->arg_begin(); varIter != x->arg_end(); ++varIter) {
    const Var *var = *varIter;
    auto *llvmType = getLLVMType(var->getType());
    llvm::Value *storage = nullptr;
    storage = B->CreateAlloca(llvmType);
    insertVar(var, storage);
    if (isStorableType(llvmType)) {
      B->CreateStore(argIter, storage);
    }

    // debug info
    if (options->debug && storage) {
      auto *srcInfo = getSrcInfo(var);
      auto *file = db.getFile(srcInfo->file);
      auto *scope = func->getSubprogram();
      auto *debugVar = db.builder->createParameterVariable(
          scope, getDebugNameForVariable(var), argIdx, file, srcInfo->line,
          getDIType(var->getType()), options->debug);
      db.builder->insertDeclare(
          storage, debugVar, db.builder->createExpression(),
          llvm::DILocation::get(*context, srcInfo->line, srcInfo->col, scope),
          entryBlock);
    }

    ++argIter;
    ++argIdx;
  }

  for (auto *var : *x) {
    auto *llvmType = getLLVMType(var->getType());
    if (llvmType->isVoidTy()) {
      insertVar(var, getDummyValue(llvmType));
    } else {
      auto *storage = B->CreateAlloca(llvmType);
      insertVar(var, storage);

      // debug info
      if (options->debug) {
        auto *srcInfo = getSrcInfo(var);
        auto *file = db.getFile(srcInfo->file);
        auto *scope = func->getSubprogram();
        auto *debugVar = db.builder->createAutoVariable(
            scope, getDebugNameForVariable(var), file, srcInfo->line,
            getDIType(var->getType()), options->debug);
        db.builder->insertDeclare(
            storage, debugVar, db.builder->createExpression(),
            llvm::DILocation::get(*context, srcInfo->line, srcInfo->col, scope),
            entryBlock);
      }
    }
  }

  auto *startBlock = llvm::BasicBlock::Create(*context, "start", func);
  const bool generator = x->isGenerator() || x->isAsync();

  if (generator) {
    // ElidesRepeatedGeneratorPulls: keep a frontend marker on coroutine clones
    // so the optimizer can identify generated resume functions without relying
    // on a user function merely having a name ending in ".resume".
    if (!x->isAsync())
      func->addFnAttr("codon.generator");
    func->setPresplitCoroutine();
    auto *generatorType = cast<GeneratorType>(returnType);
    seqassertn(generatorType, "{} is not a generator type", *returnType);

    llvm::FunctionCallee coroId =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_id);
    llvm::FunctionCallee coroBegin =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_begin);
    llvm::FunctionCallee coroSize = llvm::Intrinsic::getDeclaration(
        M.get(), llvm::Intrinsic::coro_size, {B->getInt64Ty()});
    llvm::FunctionCallee coroAlign = llvm::Intrinsic::getDeclaration(
        M.get(), llvm::Intrinsic::coro_align, {B->getInt64Ty()});
    llvm::FunctionCallee coroEnd =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_end);
    llvm::FunctionCallee coroAlloc =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_alloc);
    llvm::FunctionCallee coroFree =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_free);

    coro.cleanup = llvm::BasicBlock::Create(*context, "coro.cleanup", func);
    coro.suspend = llvm::BasicBlock::Create(*context, "coro.suspend", func);
    coro.exit = llvm::BasicBlock::Create(*context, "coro.exit", func);
    coro.async = x->isAsync();
    auto *allocBlock = llvm::BasicBlock::Create(*context, "coro.alloc", func);
    auto *freeBlock = llvm::BasicBlock::Create(*context, "coro.free", func);

    // coro ID and promise
    llvm::Value *id = nullptr;
    auto *nullPtr = llvm::ConstantPointerNull::get(B->getPtrTy());
    coro.promise = B->CreateAlloca(getLLVMType(generatorType->getBase()));
    coro.promise->setName("coro.promise");
    id = B->CreateCall(coroId, {B->getInt32(0), coro.promise, nullPtr, nullPtr});
    id->setName("coro.id");
    auto *needAlloc = B->CreateCall(coroAlloc, id);
    B->CreateCondBr(needAlloc, allocBlock, startBlock);

    // coro alloc
    B->SetInsertPoint(allocBlock);
    auto *size = B->CreateCall(coroSize);
    // Both the promise and spills across suspension can over-align a frame.
    // coro.align folds to the actual frame requirement after splitting. For
    // ordinary frames the padding and pointer adjustment fold away entirely.
    auto *align = B->CreateCall(coroAlign);
    auto *overAligned = B->CreateICmpUGT(
        align, B->getInt64(getHeapAlignment(M->getDataLayout()).value()));
    auto *padding = B->CreateSelect(overAligned, B->CreateSub(align, B->getInt64(1)),
                                    B->getInt64(0));
    auto *raw =
        B->CreateCall(makeAllocFunc(/*atomic=*/false), B->CreateAdd(size, padding));
    // The GC traces interior pointers; frames are not explicitly freed.
    auto *indexType = M->getDataLayout().getIndexType(raw->getType());
    auto *offset = B->CreateZExtOrTrunc(padding, indexType);
    auto *alloc = B->CreateIntrinsic(
        llvm::Intrinsic::ptrmask, {B->getPtrTy(), indexType},
        {B->CreateGEP(B->getInt8Ty(), raw, offset), B->CreateNot(offset)});
    B->CreateBr(startBlock);

    // coro start
    B->SetInsertPoint(startBlock);
    auto *phi = B->CreatePHI(B->getPtrTy(), 2);
    phi->addIncoming(nullPtr, entryBlock);
    phi->addIncoming(alloc, allocBlock);
    coro.handle = B->CreateCall(coroBegin, {id, phi});
    coro.handle->setName("coro.handle");

    // coro cleanup
    B->SetInsertPoint(coro.cleanup);
    auto *mem = B->CreateCall(coroFree, {id, coro.handle});
    auto *needFree = B->CreateIsNotNull(mem);
    B->CreateCondBr(needFree, freeBlock, coro.suspend);

    // coro free
    B->SetInsertPoint(freeBlock); // no-op: GC will free automatically
    B->CreateBr(coro.suspend);

    // coro suspend
    B->SetInsertPoint(coro.suspend);
    B->CreateCall(coroEnd,
                  {coro.handle, B->getFalse(), llvm::ConstantTokenNone::get(*context)});
    B->CreateRet(coro.handle);

    // coro exit
    block = coro.exit;
    makeYield(nullptr, /*finalYield=*/true);
    B->SetInsertPoint(block);
    B->CreateUnreachable();

    // initial yield
    block = startBlock;
    makeYield(); // coroutine will be initially suspended
  } else {
    B->CreateBr(startBlock);
    block = startBlock;
  }

  seqassertn(x->getBody(), "{} has no body [{}]", x->getName(), x->getSrcInfo());
  process(x->getBody());
  B->SetInsertPoint(block);

  if (generator) {
    B->CreateBr(coro.exit);
  } else {
    B->CreateRet(llvm::Constant::getNullValue(getLLVMType(returnType)));
  }
}

void LLVMVisitor::visit(const Var *x) { seqassertn(0, "cannot visit var"); }

void LLVMVisitor::visit(const VarValue *x) {
  if (auto *f = cast<Func>(x->getVar())) {
    value = getFunctionValue(f);
    seqassertn(value, "{} value not found", *x);
  } else {
    auto *llvmType = getLLVMType(x->getType());
    if (!isStorableType(llvmType)) {
      value = getDummyValue(llvmType);
      return;
    }
    auto *varPtr = getVar(x->getVar());
    seqassertn(varPtr, "{} value not found", *x);
    B->SetInsertPoint(block);
    if (x->getVar()->isThreadLocal())
      varPtr = B->CreateThreadLocalAddress(varPtr);
    value = B->CreateLoad(llvmType, varPtr);
  }
}

void LLVMVisitor::visit(const PointerValue *x) {
  const auto &fields = x->getFields();
  auto *var = getVar(x->getVar());
  seqassertn(var, "{} variable not found", *x);
  B->SetInsertPoint(block);

  if (x->getVar()->isThreadLocal())
    var = B->CreateThreadLocalAddress(var);

  if (fields.empty()) {
    value = var; // note: we don't load the pointer
    return;
  }

  auto *type = x->getVar()->getType();
  for (auto &field : x->getFields()) {
    if (auto *ref = cast<RefType>(type)) {
      auto membType = ref->getMemberType(field);
      seqassertn(membType, "field {} not found in reference type", field);
      auto *object = B->CreateLoad(getLLVMType(ref), var);
      var = getFieldAddress(object, ref, field);
      type = membType;
    } else if (auto *rec = cast<RecordType>(type)) {
      auto membIndex = rec->getMemberIndex(field);
      auto membType = rec->getMemberType(field);
      seqassertn(membIndex >= 0 && membType, "field {} not found in record type",
                 field);
      var = B->CreateStructGEP(getLLVMType(rec), var, membIndex);
      type = membType;
    } else {
      seqassertn(false, "type in pointer value was not a record or reference type");
    }
  }

  value = var;
}

bool LLVMVisitor::isStorableType(llvm::Type *type) {
  return !type->isVoidTy() && M->getDataLayout().getTypeAllocSize(type) != 0;
}

llvm::Value *LLVMVisitor::getDummyValue(llvm::Type *type) {
  if (type->isVoidTy())
    return getDummyVoidValue();
  return llvm::UndefValue::get(type);
}

/*
 * Types
 */

llvm::Type *LLVMVisitor::getLLVMType(Type *t) {
  if (auto *x = cast<IntType>(t)) {
    return B->getIntNTy(x->getLen());
  }

  if (auto *x = cast<FloatType>(t)) {
    return B->getDoubleTy();
  }

  if (auto *x = cast<Float32Type>(t)) {
    return B->getFloatTy();
  }

  if (auto *x = cast<Float16Type>(t)) {
    return B->getHalfTy();
  }

  if (auto *x = cast<BFloat16Type>(t)) {
    return B->getBFloatTy();
  }

  if (auto *x = cast<Float128Type>(t)) {
    return llvm::Type::getFP128Ty(*context);
  }

  if (auto *x = cast<BoolType>(t)) {
    return B->getInt8Ty();
  }

  if (auto *x = cast<RecordType>(t)) {
    std::vector<llvm::Type *> body;
    for (const auto &field : *x) {
      body.push_back(getLLVMType(field.getType()));
    }
    return llvm::StructType::get(*context, body);
  }

  if (auto *x = cast<RefType>(t)) {
    return B->getPtrTy();
  }

  if (auto *x = cast<FuncType>(t)) {
    return getLLVMFuncType(x)->getPointerTo();
  }

  if (auto *x = cast<OptionalType>(t)) {
    if (cast<RefType>(x->getBase())) {
      return getLLVMType(x->getBase());
    } else {
      return llvm::StructType::get(B->getInt1Ty(), getLLVMType(x->getBase()));
    }
  }

  if (auto *x = cast<PointerType>(t)) {
    return getLLVMType(x->getBase())->getPointerTo();
  }

  if (auto *x = cast<GeneratorType>(t)) {
    return B->getPtrTy();
  }

  if (auto *x = cast<VectorType>(t)) {
    return llvm::VectorType::get(getLLVMType(x->getBase()), x->getCount(),
                                 /*Scalable=*/false);
  }

  if (auto *x = cast<UnionType>(t)) {
    auto &layout = M->getDataLayout();
    llvm::Type *alignmentType = B->getInt8Ty();
    size_t maxSize = 0;

    for (auto *member : *x) {
      auto *llvmType = getLLVMType(member);
      maxSize = std::max(maxSize, size_t(layout.getTypeAllocSize(llvmType)));
      if (layout.getABITypeAlign(llvmType) > layout.getABITypeAlign(alignmentType))
        alignmentType = llvmType;
    }

    auto *storage = llvm::StructType::get(
        *context, {llvm::ArrayType::get(alignmentType, 0),
                   llvm::ArrayType::get(B->getInt8Ty(), maxSize)});
    return llvm::StructType::get(*context, {B->getInt8Ty(), storage});
  }

  if (auto *x = cast<dsl::CustomType>(t)) {
    return x->getBuilder()->buildType(this);
  }

  seqassertn(0, "unknown type: {}", *t);
  return nullptr;
}

llvm::FunctionType *LLVMVisitor::getLLVMFuncType(Type *t) {
  auto *x = cast<FuncType>(t);
  seqassertn(x, "input type was not a func type");
  auto *returnType = getLLVMType(x->getReturnType());
  std::vector<llvm::Type *> argTypes;
  for (auto *argType : *x) {
    argTypes.push_back(getLLVMType(argType));
  }
  return llvm::FunctionType::get(returnType, argTypes, x->isVariadic());
}

llvm::DIType *LLVMVisitor::getDITypeHelper(Type *t) {
  auto *actual = t->getActual();
  if (auto it = db.typeCache.find(actual); it != db.typeCache.end())
    return it->second;

  auto *type = getLLVMType(actual);
  auto &layout = M->getDataLayout();
  llvm::DIType *result = nullptr;

  if (auto *x = cast<IntType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type),
        x->isSigned() ? llvm::dwarf::DW_ATE_signed : llvm::dwarf::DW_ATE_unsigned);
  } else if (auto *x = cast<FloatType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_float);
  } else if (auto *x = cast<Float32Type>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_float);
  } else if (auto *x = cast<Float16Type>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_float);
  } else if (auto *x = cast<BFloat16Type>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_float);
  } else if (auto *x = cast<Float128Type>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(x->getName(),
                                         layout.getTypeAllocSizeInBits(type),
                                         llvm::dwarf::DW_ATE_HP_float128);
  } else if (auto *x = cast<BoolType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_boolean);
  } else if (auto *x = cast<RecordType>(actual)) {
    auto it = db.compositeCache.find(x->getName());
    if (it != db.compositeCache.end()) {
      result = it->second;
    } else {
      auto *structType = llvm::cast<llvm::StructType>(type);
      auto *structLayout = layout.getStructLayout(structType);
      auto *srcInfo = getSrcInfo(x);
      auto *memberInfo = x->getAttribute<MemberAttribute>();
      auto *file = db.getFile(srcInfo->file);
      std::vector<llvm::Metadata *> members;

      CompileProfiler::get().recordDINodeCreated("struct");
      auto *diType = db.builder->createStructType(
          file, x->getName(), file, srcInfo->line, structLayout->getSizeInBits(),
          /*AlignInBits=*/0, llvm::DINode::FlagZero, /*DerivedFrom=*/nullptr,
          db.builder->getOrCreateArray(members));

      // prevent infinite recursion on recursive types
      db.compositeCache.emplace(x->getName(), diType);
      db.typeCache.emplace(actual, diType);

      unsigned memberIdx = 0;
      for (const auto &field : *x) {
        auto *subSrcInfo = srcInfo;
        auto *subFile = file;
        if (memberInfo) {
          auto mit = memberInfo->memberSrcInfo.find(field.getName());
          if (mit != memberInfo->memberSrcInfo.end()) {
            subSrcInfo = &mit->second;
            subFile = db.getFile(subSrcInfo->file);
          }
        }
        CompileProfiler::get().recordDINodeCreated("member");
        members.push_back(db.builder->createMemberType(
            diType, field.getName(), subFile, subSrcInfo->line,
            layout.getTypeAllocSizeInBits(getLLVMType(field.getType())),
            /*AlignInBits=*/0, structLayout->getElementOffsetInBits(memberIdx),
            llvm::DINode::FlagZero, getDITypeHelper(field.getType())));
        ++memberIdx;
      }

      db.builder->replaceArrays(diType, db.builder->getOrCreateArray(members));
      return diType;
    }
  } else if (auto *x = cast<RefType>(actual)) {
    if (x->isPolymorphic()) {
      auto position = db.compositeCache.find(x->getName());
      llvm::DICompositeType *object = nullptr;
      if (position != db.compositeCache.end()) {
        object = position->second;
      } else {
        auto *source = getSrcInfo(x);
        auto *file = db.getFile(source->file);
        auto *objectLayout = layout.getStructLayout(getObjectLayout(x));
        std::vector<llvm::Metadata *> members;
        CompileProfiler::get().recordDINodeCreated("struct");
        object = db.builder->createStructType(
            file, x->getName(), file, source->line, objectLayout->getSizeInBits(), 0,
            llvm::DINode::FlagZero, nullptr, db.builder->getOrCreateArray(members));
        db.compositeCache.emplace(x->getName(), object);
        CompileProfiler::get().recordDINodeCreated("ref");
        auto *ref = db.builder->createReferenceType(llvm::dwarf::DW_TAG_reference_type,
                                                    object);
        db.typeCache.emplace(actual, ref);
        auto pointerBits = layout.getPointerSizeInBits();
        CompileProfiler::get().recordDINodeCreated("member");
        members.push_back(db.builder->createMemberType(
            object, "typeinfo", file, source->line, pointerBits, 0, 0,
            llvm::DINode::FlagArtificial,
            db.builder->createPointerType(nullptr, pointerBits)));
        size_t index = 0;
        for (const auto &field : *x) {
          CompileProfiler::get().recordDINodeCreated("member");
          members.push_back(db.builder->createMemberType(
              object, field.getName(), file, source->line,
              layout.getTypeAllocSizeInBits(getLLVMType(field.getType())), 0,
              getObjectFieldOffset(x, index++) * 8, llvm::DINode::FlagZero,
              getDITypeHelper(field.getType())));
        }
        db.builder->replaceArrays(object, db.builder->getOrCreateArray(members));
        return ref;
      }
      CompileProfiler::get().recordDINodeCreated("ref");
      result = db.builder->createReferenceType(llvm::dwarf::DW_TAG_reference_type,
                                               object);
    } else {
      CompileProfiler::get().recordDINodeCreated("ref");
      result = db.builder->createReferenceType(
          llvm::dwarf::DW_TAG_reference_type, getDITypeHelper(x->getContents()));
    }
  } else if (auto *x = cast<FuncType>(actual)) {
    std::vector<llvm::Metadata *> argTypes = {getDITypeHelper(x->getReturnType())};
    for (auto *argType : *x) {
      argTypes.push_back(getDITypeHelper(argType));
    }
    CompileProfiler::get().recordDINodeCreated("subroutine");
    result = db.builder->createPointerType(
        db.builder->createSubroutineType(llvm::MDTuple::get(*context, argTypes)),
        layout.getTypeAllocSizeInBits(type));
  } else if (auto *x = cast<OptionalType>(actual)) {
    if (cast<RefType>(x->getBase())) {
      result = getDITypeHelper(x->getBase());
    } else {
      auto *baseType = getLLVMType(x->getBase());
      auto *structType = llvm::StructType::get(B->getInt1Ty(), baseType);
      auto *structLayout = layout.getStructLayout(structType);
      auto *srcInfo = getSrcInfo(x);
      auto i1SizeInBits = layout.getTypeAllocSizeInBits(B->getInt1Ty());
      auto *i1DebugType =
          db.builder->createBasicType("i1", i1SizeInBits, llvm::dwarf::DW_ATE_boolean);
      auto *file = db.getFile(srcInfo->file);
      std::vector<llvm::Metadata *> members;

      CompileProfiler::get().recordDINodeCreated("struct");
      auto *diType = db.builder->createStructType(
          file, x->getName(), file, srcInfo->line, structLayout->getSizeInBits(),
          /*AlignInBits=*/0, llvm::DINode::FlagZero, /*DerivedFrom=*/nullptr,
          db.builder->getOrCreateArray(members));
      db.typeCache.emplace(actual, diType);

      CompileProfiler::get().recordDINodeCreated("member");
      members.push_back(db.builder->createMemberType(
          diType, "has", file, srcInfo->line, i1SizeInBits,
          /*AlignInBits=*/0, structLayout->getElementOffsetInBits(0),
          llvm::DINode::FlagZero, i1DebugType));

      CompileProfiler::get().recordDINodeCreated("member");
      members.push_back(db.builder->createMemberType(
          diType, "val", file, srcInfo->line, layout.getTypeAllocSizeInBits(baseType),
          /*AlignInBits=*/0, structLayout->getElementOffsetInBits(1),
          llvm::DINode::FlagZero, getDITypeHelper(x->getBase())));

      db.builder->replaceArrays(diType, db.builder->getOrCreateArray(members));
      return diType;
    }
  } else if (auto *x = cast<PointerType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("pointer");
    result = db.builder->createPointerType(getDITypeHelper(x->getBase()),
                                           layout.getTypeAllocSizeInBits(type));
  } else if (auto *x = cast<GeneratorType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(
        x->getName(), layout.getTypeAllocSizeInBits(type), llvm::dwarf::DW_ATE_address);
  } else if (auto *x = cast<VectorType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(x->getName(),
                                         layout.getTypeAllocSizeInBits(type),
                                         llvm::dwarf::DW_ATE_unsigned);
  } else if (auto *x = cast<UnionType>(actual)) {
    CompileProfiler::get().recordDINodeCreated("basic");
    result = db.builder->createBasicType(x->getName(),
                                         layout.getTypeAllocSizeInBits(type),
                                         llvm::dwarf::DW_ATE_unsigned);
  } else if (auto *x = cast<dsl::CustomType>(actual)) {
    result = x->getBuilder()->buildDebugType(this);
  } else {
    seqassertn(0, "unknown type");
    return nullptr;
  }

  db.typeCache.emplace(actual, result);
  return result;
}

llvm::DIType *LLVMVisitor::getDIType(Type *t) {
  CompileProfiler::DIScope diScope;
  return getDITypeHelper(t);
}

LLVMVisitor::LoopData *LLVMVisitor::getLoopData(id_t loopId) {
  for (auto &d : loops) {
    if (d.loopId == loopId)
      return &d;
  }
  return nullptr;
}

/*
 * Constants
 */

void LLVMVisitor::visit(const IntConst *x) {
  B->SetInsertPoint(block);
  value = B->getInt64(x->getVal());
}

void LLVMVisitor::visit(const FloatConst *x) {
  B->SetInsertPoint(block);
  value = llvm::ConstantFP::get(B->getDoubleTy(), x->getVal());
}

void LLVMVisitor::visit(const BoolConst *x) {
  B->SetInsertPoint(block);
  value = B->getInt8(x->getVal() ? 1 : 0);
}

void LLVMVisitor::visit(const StringConst *x) {
  B->SetInsertPoint(block);
  const auto &utf8 = x->getVal();
  std::vector<uint32_t> codepoints;
  codepoints.reserve(utf8.size());
  uint32_t maxchar = 0;

  for (size_t pos = 0; pos < utf8.size();) {
    auto byte = static_cast<uint8_t>(utf8[pos]);
    uint32_t codepoint = 0;
    size_t width = 0;

    if (byte < 0x80) {
      codepoint = byte;
      width = 1;
    } else if (byte >= 0xC2 && byte <= 0xDF) {
      codepoint = byte & 0x1F;
      width = 2;
    } else if (byte >= 0xE0 && byte <= 0xEF) {
      codepoint = byte & 0x0F;
      width = 3;
    } else if (byte >= 0xF0 && byte <= 0xF4) {
      codepoint = byte & 0x07;
      width = 4;
    } else {
      seqassertn(false, "invalid UTF-8 string constant: {:x}", byte);
    }

    seqassertn(pos + width <= utf8.size(), "truncated UTF-8 string constant");
    for (size_t i = 1; i < width; ++i) {
      auto continuation = static_cast<uint8_t>(utf8[pos + i]);
      seqassertn((continuation & 0xC0) == 0x80, "invalid UTF-8 string constant");
      codepoint = (codepoint << 6) | (continuation & 0x3F);
    }

    seqassertn((width == 1 || codepoint >= 0x80) &&
                   (width != 3 || codepoint >= 0x800) &&
                   (width != 4 || codepoint >= 0x10000) && codepoint <= 0x10FFFF,
               "invalid UTF-8 string constant");

    codepoints.push_back(codepoint);
    maxchar = std::max(maxchar, codepoint);
    pos += width;
  }

  unsigned kind = 0;
  llvm::IntegerType *elementType = B->getInt8Ty();
  if (maxchar > 0xFFFF) {
    kind = 3;
    elementType = B->getInt32Ty();
  } else if (maxchar > 0xFF) {
    kind = 2;
    elementType = B->getInt16Ty();
  } else if (maxchar > 0x7F) {
    kind = 1;
  }

  std::vector<llvm::Constant *> elements;
  elements.reserve(codepoints.size() + 1);
  for (auto codepoint : codepoints)
    elements.push_back(llvm::ConstantInt::get(elementType, codepoint));
  elements.push_back(llvm::ConstantInt::get(elementType, 0));

  auto *arrayType = llvm::ArrayType::get(elementType, elements.size());
  auto *strVar = new llvm::GlobalVariable(
      *M, arrayType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
      llvm::ConstantArray::get(arrayType, elements), ".str");
  strVar->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  auto *strType = llvm::StructType::get(B->getPtrTy(), B->getInt64Ty());
  auto *ptr = B->CreateBitCast(strVar, B->getPtrTy());

  constexpr int LENGTH_BITS = 56;
  seqassertn(codepoints.size() < (1ULL << LENGTH_BITS), "string constant too large");

  auto *meta = B->getInt64(codepoints.size() | (uint64_t(kind) << LENGTH_BITS));
  llvm::Value *str = llvm::UndefValue::get(strType);
  str = B->CreateInsertValue(str, ptr, 0);
  str = B->CreateInsertValue(str, meta, 1);
  value = str;
}

void LLVMVisitor::visit(const BytesConst *x) {
  B->SetInsertPoint(block);
  const auto &bytes = x->getVal();
  std::vector<llvm::Constant *> elements;
  elements.reserve(bytes.size() + 1);
  for (auto byte : bytes)
    elements.push_back(B->getInt8(static_cast<uint8_t>(byte)));
  elements.push_back(B->getInt8(0));

  auto *arrayType = llvm::ArrayType::get(B->getInt8Ty(), elements.size());
  auto *bytesVar = new llvm::GlobalVariable(
      *M, arrayType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
      llvm::ConstantArray::get(arrayType, elements), ".bytes");
  bytesVar->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);

  auto *bytesType = llvm::StructType::get(B->getPtrTy(), B->getInt64Ty());
  auto *ptr = B->CreateBitCast(bytesVar, B->getPtrTy());
  llvm::Value *bytesValue = llvm::UndefValue::get(bytesType);
  bytesValue = B->CreateInsertValue(bytesValue, ptr, 0);
  bytesValue = B->CreateInsertValue(bytesValue, B->getInt64(bytes.size()), 1);
  value = bytesValue;
}

void LLVMVisitor::visit(const dsl::CustomConst *x) {
  x->getBuilder()->buildValue(this);
}

/*
 * Control flow
 */

void LLVMVisitor::visit(const SeriesFlow *x) {
  for (auto *value : *x) {
    process(value);
  }
}

void LLVMVisitor::visit(const IfFlow *x) {
  auto *trueBlock = llvm::BasicBlock::Create(*context, "if.true", func);
  auto *falseBlock = llvm::BasicBlock::Create(*context, "if.false", func);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "if.exit", func);

  process(x->getCond());
  auto *cond = value;
  B->SetInsertPoint(block);
  cond = B->CreateTrunc(cond, B->getInt1Ty());
  B->CreateCondBr(cond, trueBlock, falseBlock);

  block = trueBlock;
  if (x->getTrueBranch()) {
    process(x->getTrueBranch());
  }
  B->SetInsertPoint(block);
  B->CreateBr(exitBlock);

  block = falseBlock;
  if (x->getFalseBranch()) {
    process(x->getFalseBranch());
  }
  B->SetInsertPoint(block);
  B->CreateBr(exitBlock);

  block = exitBlock;
}

void LLVMVisitor::visit(const WhileFlow *x) {
  auto *condBlock = llvm::BasicBlock::Create(*context, "while.cond", func);
  auto *bodyBlock = llvm::BasicBlock::Create(*context, "while.body", func);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "while.exit", func);

  B->SetInsertPoint(block);
  B->CreateBr(condBlock);

  block = condBlock;
  process(x->getCond());
  auto *cond = value;
  B->SetInsertPoint(block);
  cond = B->CreateTrunc(cond, B->getInt1Ty());
  B->CreateCondBr(cond, bodyBlock, exitBlock);

  block = bodyBlock;
  enterLoop(
      {/*breakBlock=*/exitBlock, /*continueBlock=*/condBlock, /*loopId=*/x->getId()});
  process(x->getBody());
  exitLoop();
  B->SetInsertPoint(block);
  B->CreateBr(condBlock);

  block = exitBlock;
}

void LLVMVisitor::visit(const ForFlow *x) {
  seqassertn(!x->isParallel(), "parallel for-loop not lowered");
  auto *loopVarType = getLLVMType(x->getVar()->getType());
  auto *loopVar = getVar(x->getVar());
  seqassertn(loopVar, "{} loop variable not found", *x);

  auto *condBlock = llvm::BasicBlock::Create(*context, "for.cond", func);
  auto *bodyBlock = llvm::BasicBlock::Create(*context, "for.body", func);
  auto *checkBlock = llvm::BasicBlock::Create(*context, "for.check", func);
  auto *cleanupBlock = llvm::BasicBlock::Create(*context, "for.cleanup", func);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "for.exit", func);

  // LLVM coroutine intrinsics
  // https://prereleases.llvm.org/6.0.0/rc3/docs/Coroutines.html
  llvm::FunctionCallee coroResume =
      llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_resume);
  llvm::FunctionCallee coroDone =
      llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_done);
  llvm::FunctionCallee coroPromise =
      llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_promise);
  llvm::FunctionCallee coroDestroy =
      llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_destroy);

  process(x->getIter());
  auto *iter = value;
  B->SetInsertPoint(block);
  B->CreateCondBr(B->CreateCall(coroDone, iter), exitBlock, condBlock);

  B->SetInsertPoint(checkBlock);
  B->CreateCondBr(B->CreateCall(coroDone, iter), exitBlock, condBlock);

  block = condBlock;
  call(coroResume, {iter});
  B->SetInsertPoint(block);
  auto *done = B->CreateCall(coroDone, iter);
  B->CreateCondBr(done, cleanupBlock, bodyBlock);

  if (isStorableType(loopVarType)) {
    B->SetInsertPoint(bodyBlock);
    auto *alignment =
        B->getInt32(M->getDataLayout().getPrefTypeAlign(loopVarType).value());
    auto *from = B->getFalse();
    auto *promise = B->CreateCall(coroPromise, {iter, alignment, from});
    auto *generatedValue = B->CreateLoad(loopVarType, promise);
    B->CreateStore(generatedValue, loopVar);
  }

  block = bodyBlock;
  enterLoop(
      {/*breakBlock=*/exitBlock, /*continueBlock=*/checkBlock, /*loopId=*/x->getId()});
  process(x->getBody());
  exitLoop();
  B->SetInsertPoint(block);
  B->CreateBr(checkBlock);

  B->SetInsertPoint(cleanupBlock);
  B->CreateCall(coroDestroy, iter);
  B->CreateBr(exitBlock);

  block = exitBlock;
}

void LLVMVisitor::visit(const ImperativeForFlow *x) {
  seqassertn(!x->isParallel(), "parallel for-loop not lowered");
  auto *loopVar = getVar(x->getVar());
  seqassertn(loopVar, "{} loop variable not found", *x);
  seqassertn(x->getStep() != 0, "step cannot be 0");

  auto *condBlock = llvm::BasicBlock::Create(*context, "imp_for.cond", func);
  auto *bodyBlock = llvm::BasicBlock::Create(*context, "imp_for.body", func);
  auto *updateBlock = llvm::BasicBlock::Create(*context, "imp_for.update", func);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "imp_for.exit", func);

  process(x->getStart());
  auto *start = value;

  process(x->getEnd());
  auto *end = value;

  B->SetInsertPoint(block);
  B->CreateBr(condBlock);
  B->SetInsertPoint(condBlock);

  auto *phi = B->CreatePHI(B->getInt64Ty(), 2);
  phi->addIncoming(start, block);

  auto *done =
      (x->getStep() > 0) ? B->CreateICmpSGE(phi, end) : B->CreateICmpSLE(phi, end);
  B->CreateCondBr(done, exitBlock, bodyBlock);

  B->SetInsertPoint(bodyBlock);
  B->CreateStore(phi, loopVar);
  block = bodyBlock;

  enterLoop(
      {/*breakBlock=*/exitBlock, /*continueBlock=*/updateBlock, /*loopId=*/x->getId()});
  process(x->getBody());
  exitLoop();
  B->SetInsertPoint(block);
  B->CreateBr(updateBlock);

  B->SetInsertPoint(updateBlock);
  phi->addIncoming(B->CreateAdd(phi, B->getInt64(x->getStep())), updateBlock);
  B->CreateBr(condBlock);

  block = exitBlock;
}

namespace {
bool anyMatch(Type *type, std::vector<Type *> types) {
  if (type) {
    for (auto *t : types) {
      if (t && t->getName() == type->getName())
        return true;
    }
  } else {
    for (auto *t : types) {
      if (!t)
        return true;
    }
  }
  return false;
}
} // namespace

void LLVMVisitor::visit(const TryCatchFlow *x) {
  const bool isRoot = !getInnermostTryCatch();
  const int parentFinallySequence =
      finally.empty() ? -1 : finally.back().sequenceNumber;
  const bool supportBreakAndContinue = !loops.empty();
  auto *finallyFlow = cast<SeriesFlow>(x->getFinally());
  const bool haveFinally = (finallyFlow && finallyFlow->begin() != finallyFlow->end());
  B->SetInsertPoint(block);
  auto *entryBlock = llvm::BasicBlock::Create(*context, "trycatch.entry", func);
  B->CreateBr(entryBlock);

  TryCatchData tc;
  tc.exceptionBlock = llvm::BasicBlock::Create(*context, "trycatch.exception", func);
  tc.exceptionRouteBlock =
      llvm::BasicBlock::Create(*context, "trycatch.exception_route", func);
  tc.finallyBlock = llvm::BasicBlock::Create(*context, "trycatch.finally", func);
  tc.finallyExceptionBlock =
      llvm::BasicBlock::Create(*context, "trycatch.finally.exception", func);

  auto *externalExcBlock =
      llvm::BasicBlock::Create(*context, "trycatch.exception_external", func);
  auto *unwindResumeBlock =
      llvm::BasicBlock::Create(*context, "trycatch.unwind_resume", func);
  auto *rethrowBlock = llvm::BasicBlock::Create(*context, "trycatch.rethrow", func);
  auto *endBlock = llvm::BasicBlock::Create(*context, "trycatch.end", func);

  B->SetInsertPoint(func->getEntryBlock().getTerminator());
  auto *excStateNotThrown = B->getInt8(TryCatchData::State::NOT_THROWN);
  auto *excStateThrown = B->getInt8(TryCatchData::State::THROWN);
  auto *excStateCaught = B->getInt8(TryCatchData::State::CAUGHT);
  auto *excStateReturn = B->getInt8(TryCatchData::State::RETURN);
  auto *excStateBreak = B->getInt8(TryCatchData::State::BREAK);
  auto *excStateContinue = B->getInt8(TryCatchData::State::CONTINUE);
  auto *excStateRethrow = B->getInt8(TryCatchData::State::RETHROW);

  auto *padType = getPadType();
  auto *unwindType = llvm::StructType::get(B->getInt64Ty()); // header only

  if (isRoot) {
    tc.excFlag = B->CreateAlloca(B->getInt8Ty());
    tc.catchStore = B->CreateAlloca(padType);
    tc.delegateDepth = B->CreateAlloca(B->getInt64Ty());
    tc.retStore = (coro.exit || func->getReturnType()->isVoidTy())
                      ? nullptr
                      : B->CreateAlloca(func->getReturnType());
    tc.loopSequence = B->CreateAlloca(B->getInt64Ty());
    B->CreateStore(excStateNotThrown, tc.excFlag);
    B->CreateStore(llvm::ConstantAggregateZero::get(padType), tc.catchStore);
    B->CreateStore(B->getInt64(0), tc.delegateDepth);
    B->CreateStore(B->getInt64(-1), tc.loopSequence);
  } else {
    auto *parent = getInnermostTryCatch();
    tc.excFlag = parent->excFlag;
    tc.catchStore = parent->catchStore;
    tc.delegateDepth = parent->delegateDepth;
    tc.retStore = parent->retStore;
    tc.loopSequence = parent->loopSequence;
  }

  // translate finally
  block = tc.finallyBlock;
  B->SetInsertPoint(block);
  std::vector<std::pair<llvm::Value *, llvm::Value *>> savedState;
  if (haveFinally) {
    auto save = [&](llvm::Value *storage, llvm::Type *type) {
      auto *saved = B->CreateLoad(type, storage);
      savedState.emplace_back(storage, saved);
      return saved;
    };
    auto *pendingState = save(tc.excFlag, B->getInt8Ty());
    auto *pendingException = save(tc.catchStore, padType);
    save(tc.delegateDepth, B->getInt64Ty());
    save(tc.loopSequence, B->getInt64Ty());
    if (tc.retStore)
      save(tc.retStore, func->getReturnType());
    B->CreateStore(excStateNotThrown, tc.excFlag);
    B->CreateStore(B->getInt64(0), tc.delegateDepth);

    auto *exceptionActive =
        llvm::BasicBlock::Create(*context, "trycatch.finally.active", func);
    auto *finallyBody =
        llvm::BasicBlock::Create(*context, "trycatch.finally.body", func);
    auto *hasException = B->CreateOr(B->CreateICmpEQ(pendingState, excStateThrown),
                                     B->CreateICmpEQ(pendingState, excStateRethrow));
    B->CreateCondBr(hasException, exceptionActive, finallyBody);
    B->SetInsertPoint(exceptionActive);
    auto *unwindException = B->CreateExtractValue(pendingException, 0);
    auto *exceptionPtr = B->CreateConstGEP1_64(B->getInt8Ty(), unwindException,
                                               (uint64_t)seq_exc_offset());
    auto *exception = B->CreateLoad(B->getPtrTy(), exceptionPtr);
    B->CreateBr(finallyBody);
    B->SetInsertPoint(finallyBody);
    auto *activeException = B->CreatePHI(B->getPtrTy(), 2);
    activeException->addIncoming(exception, exceptionActive);
    activeException->addIncoming(catches.empty()
                                     ? llvm::ConstantPointerNull::get(B->getPtrTy())
                                     : catches.back().exception,
                                 tc.finallyBlock);
    CatchData active;
    active.exception = activeException;
    active.typeId = nullptr;
    enterCatch(active);
    block = finallyBody;
  }
  process(x->getFinally());
  if (haveFinally)
    exitCatch();
  auto *finallyBlock = block;
  B->SetInsertPoint(finallyBlock);
  for (auto &saved : savedState)
    B->CreateStore(saved.second, saved.first);
  auto *excFlagRead = B->CreateLoad(B->getInt8Ty(), tc.excFlag);

  if (!trycatch.empty()) {
    auto *depthRead = B->CreateLoad(B->getInt64Ty(), tc.delegateDepth);
    auto *delegate = B->CreateICmpSGT(depthRead, B->getInt64(0));
    auto *finallyNormal =
        llvm::BasicBlock::Create(*context, "trycatch.finally.normal", func);
    auto *finallyDelegate =
        llvm::BasicBlock::Create(*context, "trycatch.finally.delegate", func);
    B->CreateCondBr(delegate, finallyDelegate, finallyNormal);

    B->SetInsertPoint(finallyDelegate);
    auto *depthNew = B->CreateSub(depthRead, B->getInt64(1));
    auto *delegateNew = B->CreateICmpSGT(depthNew, B->getInt64(0));
    B->CreateStore(depthNew, tc.delegateDepth);
    B->CreateCondBr(delegateNew, trycatch.back().finallyBlock,
                    trycatch.back().exceptionRouteBlock);

    finallyBlock = finallyNormal;
    B->SetInsertPoint(finallyNormal);
  }

  // handle exceptions that must route through 'finally'
  B->SetInsertPoint(tc.finallyExceptionBlock);
  if (!options->noexc) {
    if (isWinMSVC(&*M)) {
      // Win64 funclet form of the finally-routing pad (mirrors the main catch pad
      // above): every invoke unwind target must be an EH pad under WinEH, so this
      // cleanup-routing block is a catchpad too. Recover the exc, mark rethrow, and
      // catchret into the (normal-code) finally block.
      auto *cs =
          B->CreateCatchSwitch(llvm::ConstantTokenNone::get(*context), nullptr, 1);
      auto *catchBlock =
          llvm::BasicBlock::Create(*context, "trycatch.finally.catchpad", func);
      cs->addHandler(catchBlock);
      B->SetInsertPoint(catchBlock);
      auto *filter = makeWinEHFilter().getCallee();
      auto *cp = B->CreateCatchPad(cs, {filter});
      llvm::OperandBundleDef bundle("funclet", llvm::ArrayRef<llvm::Value *>(cp));
      auto excCurrent = M->getOrInsertFunction("seq_exc_current", B->getPtrTy());
      auto *exc = B->CreateCall(excCurrent, {}, {bundle});
      llvm::Value *padVal = llvm::UndefValue::get(padType);
      padVal = B->CreateInsertValue(padVal, exc, 0);
      padVal = B->CreateInsertValue(padVal, B->getInt32(0), 1);
      B->CreateStore(padVal, tc.catchStore);
      B->CreateStore(excStateRethrow, tc.excFlag);
      // The cleanup pad has no type selector. Rethrow after finally so the
      // enclosing catch pad selects a handler for this exception.
      B->CreateStore(B->getInt64(0), tc.delegateDepth);
      auto *cont =
          llvm::BasicBlock::Create(*context, "trycatch.finally.catchret", func);
      B->CreateCatchRet(llvm::cast<llvm::CatchPadInst>(cp), cont);
      B->SetInsertPoint(cont);
      B->CreateBr(tc.finallyBlock);
    } else {
      auto *finallyCaughtResult = B->CreateLandingPad(padType, 1);
      finallyCaughtResult->setCleanup(true);
      finallyCaughtResult->addClause(getTypeIdxVar(nullptr));
      B->CreateStore(finallyCaughtResult, tc.catchStore);
      B->CreateStore(excStateRethrow, tc.excFlag);
      B->CreateStore(B->getInt64(0), tc.delegateDepth);
      B->CreateBr(tc.finallyBlock);
    }
  } else {
    B->CreateUnreachable();
  }

  B->SetInsertPoint(finallyBlock);
  auto *theSwitch =
      B->CreateSwitch(excFlagRead, endBlock, supportBreakAndContinue ? 6 : 4);
  theSwitch->addCase(excStateCaught, endBlock);
  theSwitch->addCase(excStateThrown, unwindResumeBlock);
  theSwitch->addCase(excStateRethrow, rethrowBlock);

  if (isRoot) {
    auto *finallyReturn =
        llvm::BasicBlock::Create(*context, "trycatch.finally.return", func);
    theSwitch->addCase(excStateReturn, finallyReturn);
    B->SetInsertPoint(finallyReturn);
    if (coro.exit) {
      B->CreateBr(coro.exit);
    } else if (tc.retStore) {
      auto *retVal = B->CreateLoad(func->getReturnType(), tc.retStore);
      B->CreateRet(retVal);
    } else {
      B->CreateRetVoid();
    }
  } else {
    theSwitch->addCase(excStateReturn, getInnermostTryCatch()->finallyBlock);
  }

  if (supportBreakAndContinue) {
    auto prevSeq = isRoot ? -1 : getInnermostTryCatch()->sequenceNumber;

    auto *finallyBreak =
        llvm::BasicBlock::Create(*context, "trycatch.finally.break", func);
    auto *finallyBreakDone =
        llvm::BasicBlock::Create(*context, "trycatch.finally.break.done", func);
    auto *finallyContinue =
        llvm::BasicBlock::Create(*context, "trycatch.finally.continue", func);
    auto *finallyContinueDone =
        llvm::BasicBlock::Create(*context, "trycatch.finally.continue.done", func);

    B->SetInsertPoint(finallyBreak);
    auto *breakSwitch =
        B->CreateSwitch(B->CreateLoad(B->getInt64Ty(), tc.loopSequence), endBlock, 0);
    B->SetInsertPoint(finallyBreakDone);
    B->CreateStore(excStateNotThrown, tc.excFlag);
    auto *breakDoneSwitch =
        B->CreateSwitch(B->CreateLoad(B->getInt64Ty(), tc.loopSequence), endBlock, 0);

    B->SetInsertPoint(finallyContinue);
    auto *continueSwitch =
        B->CreateSwitch(B->CreateLoad(B->getInt64Ty(), tc.loopSequence), endBlock, 0);
    B->SetInsertPoint(finallyContinueDone);
    B->CreateStore(excStateNotThrown, tc.excFlag);
    auto *continueDoneSwitch =
        B->CreateSwitch(B->CreateLoad(B->getInt64Ty(), tc.loopSequence), endBlock, 0);

    for (auto &l : loops) {
      if (!isRoot && l.sequenceNumber < prevSeq) {
        breakSwitch->addCase(B->getInt64(l.sequenceNumber),
                             getInnermostTryCatch()->finallyBlock);
        continueSwitch->addCase(B->getInt64(l.sequenceNumber),
                                getInnermostTryCatch()->finallyBlock);
      } else {
        breakSwitch->addCase(B->getInt64(l.sequenceNumber), finallyBreakDone);
        breakDoneSwitch->addCase(B->getInt64(l.sequenceNumber), l.breakBlock);
        continueSwitch->addCase(B->getInt64(l.sequenceNumber), finallyContinueDone);
        continueDoneSwitch->addCase(B->getInt64(l.sequenceNumber), l.continueBlock);
      }
    }
    theSwitch->addCase(excStateBreak, finallyBreak);
    theSwitch->addCase(excStateContinue, finallyContinue);
  }

  // try and catch translate
  std::vector<const TryCatchFlow::Catch *> catches;
  for (auto &c : *x) {
    catches.push_back(&c);
  }
  llvm::BasicBlock *catchAll = nullptr;

  for (auto *c : catches) {
    auto *catchBlock = llvm::BasicBlock::Create(*context, "trycatch.catch", func);
    tc.catchTypes.push_back(c->getType());
    tc.handlers.push_back(catchBlock);

    if (!c->getType()) {
      seqassertn(!catchAll, "cannot be catch all");
      catchAll = catchBlock;
    }
  }

  // translate try
  if (!loops.empty()) {
    // make sure we reset the state to avoid issues with 'break'/'continue'
    B->SetInsertPoint(entryBlock);
    B->CreateStore(excStateNotThrown, tc.excFlag);
  }
  block = entryBlock;
  if (haveFinally)
    enterFinally(tc);
  enterTry(tc); // this is last so as to have larger sequence number
  process(x->getBody());
  exitTry();

  // translate else
  if (x->getElse()) {
    B->SetInsertPoint(block);
    auto *elseBlock = llvm::BasicBlock::Create(*context, "trycatch.else", func);
    B->CreateBr(elseBlock);
    block = elseBlock;
    process(x->getElse());
  }

  // make sure we always get to finally block
  B->SetInsertPoint(block);
  B->CreateBr(tc.finallyBlock);

  // resume if uncaught
  B->SetInsertPoint(unwindResumeBlock);
  if (options->noexc) {
    B->CreateUnreachable();
  } else if (!isRoot) {
    B->CreateBr(rethrowBlock);
  } else if (isWinMSVC(&*M)) {
    // `resume` is invalid under WinEH. This tc was already popped off the *try* stack
    // (exitTry, above), so re-raise the stored unwind exception via seq_throw; call()
    // routes it to the enclosing try-catch's catchswitch (or the proxy-main catch-all
    // at root). NOTE: this tc's *finally* entry is still on the finally-stack here
    // (exitFinally runs later, after the catch handlers), and call() also considers the
    // finally-stack when picking the unwind target. If we leave it, the re-raise
    // unwinds back into THIS tc's own finally-routing pad and the finally body runs a
    // second time (only on WinEH — the Itanium path below uses `resume`, which ignores
    // these stacks). Temporarily drop our finally entry so the re-raise propagates to
    // the *enclosing* handler/caller, matching rethrowBlock (which is emitted after
    // exitFinally).
    block = unwindResumeBlock;
    llvm::Value *exc = B->CreateExtractValue(B->CreateLoad(padType, tc.catchStore), 0);
    const bool popFinally = haveFinally && !finally.empty();
    TryCatchData savedFinally;
    if (popFinally) {
      savedFinally = finally.back();
      finally.pop_back();
    }
    call(makeThrowFunc(), {exc});
    if (popFinally)
      finally.push_back(savedFinally);
    B->SetInsertPoint(block);
    B->CreateUnreachable();
  } else {
    B->CreateResume(B->CreateLoad(padType, tc.catchStore));
  }

  // make sure we delegate to parent try-catch if necessary
  std::vector<Type *> catchTypesFull(tc.catchTypes);
  std::vector<llvm::BasicBlock *> handlersFull(tc.handlers);
  std::vector<unsigned> depths(tc.catchTypes.size(), 0);
  unsigned depth = 1;

  unsigned catchAllDepth = 0;
  for (auto it = trycatch.rbegin(); it != trycatch.rend(); ++it) {
    if (it->sequenceNumber < parentFinallySequence)
      break;
    if (catchAll) // can't ever delegate past catch-all
      break;

    seqassertn(it->catchTypes.size() == it->handlers.size(), "handler mismatch");
    for (unsigned i = 0; i < it->catchTypes.size(); i++) {
      if (!anyMatch(it->catchTypes[i], catchTypesFull)) {
        catchTypesFull.push_back(it->catchTypes[i]);
        depths.push_back(depth);

        if (!it->catchTypes[i] && !catchAll) {
          // catch-all is in parent; set finally depth
          catchAll =
              llvm::BasicBlock::Create(*context, "trycatch.fdepth_catchall", func);
          B->SetInsertPoint(catchAll);
          B->CreateStore(B->getInt64(depth), tc.delegateDepth);
          B->CreateBr(it->handlers[i]);
          handlersFull.push_back(catchAll);
          catchAllDepth = depth;
        } else {
          handlersFull.push_back(it->handlers[i]);
        }
      }
    }
    ++depth;
  }

  // exception handling
  B->SetInsertPoint(tc.exceptionBlock);
  llvm::Value *unwindException = nullptr;
  if (isWinMSVC(&*M) && !options->noexc) {
    // Win64 SEH/funclet form: the try-body invokes here to a catchswitch. A single
    // catchpad with the Codon SEH filter (seq_exc_filter) recovers the TLS-stashed
    // exception via seq_exc_current() (carrying the required funclet bundle), stores
    // it into catchStore mirroring the Itanium { i8* exc, i32 0 } layout, then
    // catchrets into normal code where Codon's own type-id dispatch / finally /
    // nesting runs as ordinary (non-funclet) code.
    auto *cs = B->CreateCatchSwitch(llvm::ConstantTokenNone::get(*context), nullptr, 1);
    auto *catchBlock = llvm::BasicBlock::Create(*context, "trycatch.catchpad", func);
    cs->addHandler(catchBlock);
    B->SetInsertPoint(catchBlock);
    auto *filter = makeWinEHFilter().getCallee();
    auto *cp = B->CreateCatchPad(cs, {filter});
    llvm::OperandBundleDef bundle("funclet", llvm::ArrayRef<llvm::Value *>(cp));
    auto excCurrent = M->getOrInsertFunction("seq_exc_current", B->getPtrTy());
    auto *exc = B->CreateCall(excCurrent, {}, {bundle});
    llvm::Value *padVal = llvm::UndefValue::get(padType);
    padVal = B->CreateInsertValue(padVal, exc, 0);
    padVal = B->CreateInsertValue(padVal, B->getInt32(0), 1);
    B->CreateStore(padVal, tc.catchStore);
    auto *routeContinue = llvm::BasicBlock::Create(*context, "trycatch.catchret", func);
    B->CreateCatchRet(llvm::cast<llvm::CatchPadInst>(cp), routeContinue);
    B->SetInsertPoint(routeContinue);
    // funclet-local SSA can't escape the funclet; reload from catchStore.
    unwindException = B->CreateExtractValue(B->CreateLoad(padType, tc.catchStore), 0);
    // Compute the type selector the Itanium personality would set: the type-id of
    // the first catch clause the thrown exception is-an-instance-of. Stored into
    // catchStore's index-1 field so the type-id dispatch switch below matches.
    std::vector<llvm::Constant *> idConsts;
    for (auto *ct : catchTypesFull)
      if (ct)
        idConsts.push_back(B->getInt32((uint64_t)getTypeIdx(ct)));
    llvm::Value *selector = B->getInt32(0);
    if (!idConsts.empty()) {
      auto *arrTy = llvm::ArrayType::get(B->getInt32Ty(), idConsts.size());
      auto *gv = new llvm::GlobalVariable(
          *M, arrTy, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
          llvm::ConstantArray::get(arrTy, idConsts), "codon.win.catchids");
      auto matchFn =
          M->getOrInsertFunction("seq_exc_match", B->getInt32Ty(), B->getPtrTy(),
                                 B->getPtrTy(), B->getInt32Ty());
      selector = B->CreateCall(
          matchFn, {unwindException, gv, B->getInt32((uint64_t)idConsts.size())});
    }
    llvm::Value *pad2 = B->CreateLoad(padType, tc.catchStore);
    pad2 = B->CreateInsertValue(pad2, selector, 1);
    B->CreateStore(pad2, tc.catchStore);
  } else {
    llvm::LandingPadInst *caughtResult = nullptr;
    if (!options->noexc) {
      caughtResult = B->CreateLandingPad(padType, catches.size());
      caughtResult->setCleanup(true);
    }
    std::vector<llvm::Value *> typeIndices;

    for (auto *catchType : catchTypesFull) {
      seqassertn(!catchType || cast<RefType>(catchType), "invalid catch type");
      const std::string typeVarName =
          "codon.typeidx." + (catchType ? catchType->getName() : "<all>");
      auto *tidx = getTypeIdxVar(catchType);
      typeIndices.push_back(tidx);
      if (caughtResult)
        caughtResult->addClause(tidx);
    }

    auto *caughtResultOrUndef = caughtResult ? llvm::cast<llvm::Value>(caughtResult)
                                             : llvm::UndefValue::get(padType);
    unwindException = B->CreateExtractValue(caughtResultOrUndef, 0);
    B->CreateStore(caughtResultOrUndef, tc.catchStore);
  }
  B->CreateStore(excStateThrown, tc.excFlag);
  B->CreateStore(B->getInt64(0), tc.delegateDepth);

  auto *unwindExceptionClass = B->CreateLoad(
      B->getInt64Ty(), B->CreateStructGEP(unwindType, unwindException, 0));

  // check for foreign exceptions
  B->CreateCondBr(
      B->CreateICmpEQ(unwindExceptionClass, B->getInt64(SEQ_EXCEPTION_CLASS)),
      tc.exceptionRouteBlock, externalExcBlock);

  // external exception (currently assumed to be unreachable)
  B->SetInsertPoint(externalExcBlock);
  B->CreateUnreachable();

  // reroute Codon exceptions
  B->SetInsertPoint(tc.exceptionRouteBlock);
  unwindException = B->CreateExtractValue(B->CreateLoad(padType, tc.catchStore), 0);
  auto *excVal = B->CreateConstGEP1_64(B->getInt8Ty(), unwindException,
                                       (uint64_t)seq_exc_offset());
  auto *loadedExc = B->CreateLoad(B->getPtrTy(), excVal);

  // set depth when catch-all entered
  auto *defaultRouteBlock = llvm::BasicBlock::Create(*context, "trycatch.fdepth", func);
  B->SetInsertPoint(defaultRouteBlock);
  if (catchAll)
    B->CreateStore(B->getInt64(catchAllDepth), tc.delegateDepth);
  B->CreateBr(catchAll ? (catchAllDepth > 0 ? tc.finallyBlock : catchAll)
                       : tc.finallyBlock);

  B->SetInsertPoint(tc.exceptionRouteBlock);
  auto *objType = B->CreateExtractValue(B->CreateLoad(padType, tc.catchStore), 1);
  auto *switchToCatchBlock =
      B->CreateSwitch(objType, defaultRouteBlock, (unsigned)handlersFull.size());
  for (unsigned i = 0; i < handlersFull.size(); i++) {
    // set finally depth
    auto *depthSet = llvm::BasicBlock::Create(*context, "trycatch.fdepth", func);
    B->SetInsertPoint(depthSet);
    B->CreateStore(B->getInt64(depths[i]), tc.delegateDepth);
    B->CreateBr((i < tc.handlers.size()) ? handlersFull[i] : tc.finallyBlock);

    if (catchTypesFull[i]) {
      switchToCatchBlock->addCase(B->getInt32((uint64_t)getTypeIdx(catchTypesFull[i])),
                                  depthSet);
    }

    // translate catch body if this block is ours (vs. a parent's)
    if (i < catches.size()) {
      block = handlersFull[i];
      B->SetInsertPoint(block);
      const Var *var = catches[i]->getVar();

      if (var) {
        auto *varPtr = getVar(var);
        seqassertn(varPtr, "could not get catch var");
        B->CreateStore(loadedExc, varPtr);
      }

      B->CreateStore(excStateCaught, tc.excFlag);
      CatchData cd;
      cd.exception = loadedExc;
      cd.typeId = objType;
      enterCatch(cd);
      process(catches[i]->getHandler());
      exitCatch();
      B->SetInsertPoint(block);
      B->CreateBr(tc.finallyBlock);
    }
  }

  if (haveFinally)
    exitFinally();

  // rethrow if handling 'finally' after exception raised from 'except'/'else'
  B->SetInsertPoint(rethrowBlock);
  if ((!haveFinally && isRoot) || options->noexc) {
    B->CreateUnreachable();
  } else {
    auto throwFunc = makeThrowFunc();
    unwindException = B->CreateExtractValue(B->CreateLoad(padType, tc.catchStore), 0);
    block = rethrowBlock;
    call(throwFunc, unwindException);
    B->SetInsertPoint(block);
    B->CreateUnreachable();
  }

  block = endBlock;
}

void LLVMVisitor::callStage(const PipelineFlow::Stage *stage) {
  auto *output = value;
  process(stage->getCallee());
  auto *f = value;
  std::vector<llvm::Value *> args;
  for (const auto *arg : *stage) {
    if (arg) {
      process(arg);
      args.push_back(value);
    } else {
      args.push_back(output);
    }
  }

  auto *funcType = getLLVMFuncType(stage->getCallee()->getType());
  value = call({funcType, f}, args);
}

void LLVMVisitor::codegenPipeline(
    const std::vector<const PipelineFlow::Stage *> &stages, unsigned where) {
  if (where >= stages.size()) {
    return;
  }

  auto *stage = stages[where];

  if (where == 0) {
    process(stage->getCallee());
    codegenPipeline(stages, where + 1);
    return;
  }

  auto *prevStage = stages[where - 1];
  const bool generator = prevStage->isGenerator();

  if (generator) {
    auto *generatorType = cast<GeneratorType>(prevStage->getOutputType());
    seqassertn(generatorType, "{} is not a generator type",
               *prevStage->getOutputType());
    auto *baseType = getLLVMType(generatorType->getBase());

    auto *condBlock = llvm::BasicBlock::Create(*context, "pipeline.cond", func);
    auto *bodyBlock = llvm::BasicBlock::Create(*context, "pipeline.body", func);
    auto *checkBlock = llvm::BasicBlock::Create(*context, "pipeline.check", func);
    auto *cleanupBlock = llvm::BasicBlock::Create(*context, "pipeline.cleanup", func);
    auto *exitBlock = llvm::BasicBlock::Create(*context, "pipeline.exit", func);

    // LLVM coroutine intrinsics
    // https://prereleases.llvm.org/6.0.0/rc3/docs/Coroutines.html
    llvm::FunctionCallee coroResume =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_resume);
    llvm::FunctionCallee coroDone =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_done);
    llvm::FunctionCallee coroPromise =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_promise);
    llvm::FunctionCallee coroDestroy =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_destroy);

    auto *iter = value;
    B->SetInsertPoint(block);
    B->CreateCondBr(B->CreateCall(coroDone, iter), exitBlock, condBlock);

    B->SetInsertPoint(checkBlock);
    B->CreateCondBr(B->CreateCall(coroDone, iter), exitBlock, condBlock);

    block = condBlock;
    call(coroResume, {iter});
    B->SetInsertPoint(block);
    auto *done = B->CreateCall(coroDone, iter);
    B->CreateCondBr(done, cleanupBlock, bodyBlock);

    B->SetInsertPoint(bodyBlock);
    auto *alignment =
        B->getInt32(M->getDataLayout().getPrefTypeAlign(baseType).value());
    auto *from = B->getFalse();
    auto *promise = B->CreateCall(coroPromise, {iter, alignment, from});
    value = B->CreateLoad(baseType, promise);

    block = bodyBlock;
    callStage(stage);
    codegenPipeline(stages, where + 1);

    B->SetInsertPoint(block);
    B->CreateBr(checkBlock);

    B->SetInsertPoint(cleanupBlock);
    B->CreateCall(coroDestroy, iter);
    B->CreateBr(exitBlock);

    block = exitBlock;
  } else {
    callStage(stage);
    codegenPipeline(stages, where + 1);
  }
}

void LLVMVisitor::visit(const PipelineFlow *x) {
  std::vector<const PipelineFlow::Stage *> stages;
  for (const auto &stage : *x) {
    stages.push_back(&stage);
  }
  codegenPipeline(stages);
}

void LLVMVisitor::visit(const dsl::CustomFlow *x) {
  B->SetInsertPoint(block);
  value = x->getBuilder()->buildValue(this);
}

/*
 * Instructions
 */

void LLVMVisitor::visit(const AssignInstr *x) {
  auto *var = getVar(x->getLhs());
  seqassertn(var, "could not find {} var", *x->getLhs());
  process(x->getRhs());
  if (isStorableType(getLLVMType(x->getLhs()->getType()))) {
    B->SetInsertPoint(block);
    if (x->getLhs()->isThreadLocal())
      var = B->CreateThreadLocalAddress(var);
    B->CreateStore(value, var);
  }
}

void LLVMVisitor::visit(const ExtractInstr *x) {
  auto *memberedType = cast<MemberedType>(x->getVal()->getType());
  seqassertn(memberedType, "{} is not a membered type", *x->getVal()->getType());
  const int index = memberedType->getMemberIndex(x->getField());
  seqassertn(index >= 0, "invalid index");

  process(x->getVal());
  B->SetInsertPoint(block);
  if (auto *refType = cast<RefType>(memberedType)) {
    auto *exact = x->getAttribute<ExactTypeAttribute>();
    auto *address =
        getFieldAddress(value, refType, x->getField(), exact ? exact->type : nullptr);
    auto *type = getLLVMType(x->getType());
    const auto &layout = M->getDataLayout();
    value = B->CreateAlignedLoad(
        type, address,
        std::min(layout.getABITypeAlign(type), getHeapAlignment(layout)));
    return;
  }
  value = B->CreateExtractValue(value, index);
}

void LLVMVisitor::visit(const InsertInstr *x) {
  auto *refType = cast<RefType>(x->getLhs()->getType());
  seqassertn(refType, "{} is not a reference type", *x->getLhs()->getType());
  const int index = refType->getMemberIndex(x->getField());
  seqassertn(index >= 0, "invalid index");

  process(x->getLhs());
  auto *lhs = value;
  process(x->getRhs());
  auto *rhs = value;

  B->SetInsertPoint(block);
  auto *exact = x->getAttribute<ExactTypeAttribute>();
  auto *address =
      getFieldAddress(lhs, refType, x->getField(), exact ? exact->type : nullptr);
  const auto &layout = M->getDataLayout();
  B->CreateAlignedStore(
      rhs, address,
      std::min(layout.getABITypeAlign(rhs->getType()), getHeapAlignment(layout)));
  value = lhs;
}

void LLVMVisitor::visit(const CallInstr *x) {
  B->SetInsertPoint(block);
  if (auto *callee = cast<VarValue>(x->getCallee())) {
    if (auto *internal = cast<InternalFunc>(callee->getVar());
        internal && internal->isTypeQuery()) {
      seqassertn(x->numArgs() == 0, "type query cannot have runtime arguments");
      value = codegenTypeQuery(internal);
      return;
    }
  }
  // Function values use native entry points on Win64. A direct Codon call keeps
  // the logical signature, so do not lower its callee as a first-class value.
  auto *direct = util::getFunc(x->getCallee());
  llvm::Value *f;
  if (direct) {
    f = getFunc(direct);
  } else {
    process(x->getCallee());
    f = value;
  }
  bool nativeIndirect = !direct;
  auto *funcType = getLLVMFuncType(x->getCallee()->getType());
  std::vector<std::pair<int64_t, llvm::Function *>> targets;
  llvm::Value *dynamicId = nullptr;
  // Virtual dispatch represents obj.method(args) as lookup(obj, thunk)(args). The
  // helper's recorded receiver type distinguishes this from an arbitrary indirect
  // call. Specialize only in AOT: later JIT cells can add types or refresh targets.
  if (!options->jit) {
    if (auto *lookup = llvm::dyn_cast<llvm::CallInst>(f)) {
      auto receiver = virtualLookupTypes.find(lookup->getCalledFunction());
      auto *thunk = lookup->arg_size() == 2
                        ? llvm::dyn_cast<llvm::ConstantInt>(lookup->getArgOperand(1))
                        : nullptr;
      if (receiver != virtualLookupTypes.end() && receiver->second && thunk &&
          lookup->use_empty()) {
        auto *type = receiver->second;
        auto key = std::make_pair(type->getRuntimeInfo()->id, thunk->getSExtValue());
        auto cached = virtualTargets.find(key);
        if (cached == virtualTargets.end()) {
          // Cover every compatible subtype, not just observed allocations. An
          // incomplete target set or ABI mismatch must retain the original lookup.
          // Bound the receiver-selection code, not just distinct method bodies.
          // Keep the existing four-receiver expansion limit at every call site;
          // larger sets are worthwhile only when they need no selection at all.
          // The separate proof limit bounds work/storage for that singleton case.
          constexpr size_t MAX_DIRECT_TYPES = 4;
          constexpr size_t MAX_SINGLETON_TYPES = 64;
          std::vector<std::pair<int64_t, llvm::Function *>> candidates;
          bool singleton = true;
          for (auto iterator = type->getModule()->types_begin();
               iterator != type->getModule()->types_end(); ++iterator) {
            auto *info = (*iterator)->getRuntimeInfo();
            if (!info ||
                std::find(info->mro.begin(), info->mro.end(), type) == info->mro.end())
              continue;
            auto target = info->methods.find(key.second);
            if (target == info->methods.end()) {
              candidates.clear();
              break;
            }
            auto *function = getFunc(target->second);
            if (!function || function->getFunctionType() != funcType ||
                candidates.size() == MAX_SINGLETON_TYPES) {
              candidates.clear();
              break;
            }
            candidates.emplace_back(info->id, function);
            singleton &= function == candidates.front().second;
            if (!singleton && candidates.size() > MAX_DIRECT_TYPES) {
              // Reject as soon as expansion is too large. Do not inspect method
              // bodies or substitute another unproven lookup strategy: the
              // original general lookup remains the fallback.
              candidates.clear();
              break;
            }
          }
          cached = virtualTargets.emplace(key, std::move(candidates)).first;
        }
        targets = cached->second;
        if (!targets.empty()) {
          bool singleton =
              std::all_of(targets.begin(), targets.end(), [&](const auto &target) {
                return target.second == targets.front().second;
              });
          if (singleton) {
            // Different concrete classes can share one implementation.
            f = targets.front().second;
            nativeIndirect = false;
            targets.clear();
          } else {
            // For make_obj().method(side_effect()), the callee flow has already
            // evaluated make_obj(). Keep receiver validation before side_effect();
            // the second switch below selects the call after evaluating args once.
            auto *header = B->CreateLoad(B->getPtrTy(), lookup->getArgOperand(0));
            dynamicId = loadRuntimeField(header, runtime::TYPE_ID);
            auto *valid = llvm::BasicBlock::Create(*context, "dispatch.valid", func);
            auto *missing =
                llvm::BasicBlock::Create(*context, "dispatch.missing", func);
            auto *selection = B->CreateSwitch(dynamicId, missing);
            for (auto [id, target] : targets)
              selection->addCase(B->getInt64(id), valid);
            B->SetInsertPoint(missing);
            B->CreateCall(
                llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
            B->CreateUnreachable();
            B->SetInsertPoint(valid);
            block = valid;
          }
          lookup->eraseFromParent();
        }
      }
    }
  }

  std::vector<llvm::Value *> args;
  for (auto *arg : *x) {
    B->SetInsertPoint(block);
    process(arg);
    args.push_back(value);
  }

  if (!targets.empty()) {
    auto *resultType = getLLVMType(x->getType());
    auto *done = llvm::BasicBlock::Create(*context, "dispatch.done", func);
    auto *missing = llvm::BasicBlock::Create(*context, "dispatch.unreachable", func);
    auto *selection = B->CreateSwitch(dynamicId, missing);
    std::vector<std::pair<llvm::Value *, llvm::BasicBlock *>> results;
    for (auto [id, target] : targets) {
      auto *destination = llvm::BasicBlock::Create(*context, "dispatch.call", func);
      selection->addCase(B->getInt64(id), destination);
      B->SetInsertPoint(destination);
      block = destination;
      auto *result = call({funcType, target}, args);
      // call() can emit an invoke and move block to its normal continuation. That
      // continuation, rather than destination, is the result's PHI predecessor.
      results.emplace_back(result, block);
      B->CreateBr(done);
    }
    B->SetInsertPoint(missing);
    B->CreateUnreachable();
    B->SetInsertPoint(done);
    block = done;
    if (isStorableType(resultType)) {
      auto *result = B->CreatePHI(resultType, results.size());
      for (auto [incoming, predecessor] : results)
        result->addIncoming(incoming, predecessor);
      value = result;
    } else {
      value = getDummyValue(resultType);
    }
    return;
  }

  auto *callee = util::getFunc(x->getCallee());
  const bool winABI =
      isWinMSVC(M.get()) && (nativeIndirect || (callee && isA<ExternalFunc>(callee)));
  if (winABI) {
    B->SetInsertPoint(block);
    auto *result = winABICall(M.get(), *B, f, funcType, args,
                              [&](auto *type, auto *target, auto values) {
                                return call({type, target}, values);
                              });
    auto *resultType = getLLVMType(x->getType());
    value = isStorableType(resultType) ? result : getDummyValue(resultType);
    return;
  }

  B->SetInsertPoint(block);
  auto *callResult = call({funcType, f}, args);
  auto *resultType = getLLVMType(x->getType());
  if (!isStorableType(resultType)) {
    value = getDummyValue(resultType);
    return;
  }

  value = callResult;
}

void LLVMVisitor::visit(const YieldInInstr *x) {
  B->SetInsertPoint(block);
  if (x->isSuspending()) {
    llvm::FunctionCallee coroSuspend =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_suspend);
    auto *tok = llvm::ConstantTokenNone::get(*context);
    auto *final = B->getFalse();
    auto *susp = B->CreateCall(coroSuspend, {tok, final});

    block = llvm::BasicBlock::Create(*context, "yieldin.new", func);
    auto *inst = B->CreateSwitch(susp, coro.suspend, 2);
    inst->addCase(B->getInt8(0), block);
    inst->addCase(B->getInt8(1), coro.cleanup);
    B->SetInsertPoint(block);
  }
  value = B->CreateLoad(getLLVMType(x->getType()), coro.promise);
}

void LLVMVisitor::visit(const StackAllocInstr *x) {
  auto *ptrType = cast<PointerType>(x->getType());
  seqassertn(ptrType, "stack alloc did not have ptr type");
  B->SetInsertPoint(func->getEntryBlock().getTerminator());
  value = B->CreateAlloca(getLLVMType(ptrType->getBase()), B->getInt64(x->getCount()));
}

void LLVMVisitor::visit(const TernaryInstr *x) {
  auto *trueBlock = llvm::BasicBlock::Create(*context, "ternary.true", func);
  auto *falseBlock = llvm::BasicBlock::Create(*context, "ternary.false", func);
  auto *exitBlock = llvm::BasicBlock::Create(*context, "ternary.exit", func);

  auto *valueType = getLLVMType(x->getType());
  process(x->getCond());
  auto *cond = value;

  B->SetInsertPoint(block);
  cond = B->CreateTrunc(cond, B->getInt1Ty());
  B->CreateCondBr(cond, trueBlock, falseBlock);

  block = trueBlock;
  process(x->getTrueValue());
  auto *trueValue = value;
  trueBlock = block;
  B->SetInsertPoint(trueBlock);
  B->CreateBr(exitBlock);

  block = falseBlock;
  process(x->getFalseValue());
  auto *falseValue = value;
  falseBlock = block;
  B->SetInsertPoint(falseBlock);
  B->CreateBr(exitBlock);

  B->SetInsertPoint(exitBlock);
  auto *phi = B->CreatePHI(valueType, 2);
  phi->addIncoming(trueValue, trueBlock);
  phi->addIncoming(falseValue, falseBlock);
  value = phi;
  block = exitBlock;
}

void LLVMVisitor::visit(const BreakInstr *x) {
  seqassertn(!loops.empty(), "not in a loop");
  B->SetInsertPoint(block);

  auto *loop = !x->getLoop() ? &loops.back() : getLoopData(x->getLoop()->getId());

  if (finally.empty() || finally.back().sequenceNumber < loop->sequenceNumber) {
    B->CreateBr(loop->breakBlock);
  } else {
    auto *tc = &finally.back();
    auto *excStateBreak = B->getInt8(TryCatchData::State::BREAK);
    B->CreateStore(excStateBreak, tc->excFlag);
    B->CreateStore(B->getInt64(loop->sequenceNumber), tc->loopSequence);
    B->CreateBr(tc->finallyBlock);
  }

  block = llvm::BasicBlock::Create(*context, "break.new", func);
}

void LLVMVisitor::visit(const ContinueInstr *x) {
  seqassertn(!loops.empty(), "not in a loop");
  B->SetInsertPoint(block);
  auto *loop = !x->getLoop() ? &loops.back() : getLoopData(x->getLoop()->getId());

  if (finally.empty() || finally.back().sequenceNumber < loop->sequenceNumber) {
    B->CreateBr(loop->continueBlock);
  } else {
    auto *tc = &finally.back();
    auto *excStateContinue = B->getInt8(TryCatchData::State::CONTINUE);
    B->CreateStore(excStateContinue, tc->excFlag);
    B->CreateStore(B->getInt64(loop->sequenceNumber), tc->loopSequence);
    B->CreateBr(tc->finallyBlock);
  }

  block = llvm::BasicBlock::Create(*context, "continue.new", func);
}

void LLVMVisitor::visit(const ReturnInstr *x) {
  if (x->getValue()) {
    process(x->getValue());
  }
  B->SetInsertPoint(block);
  if (coro.exit) {
    if (coro.async)
      B->CreateStore(value, coro.promise);

    if (auto *tc = getInnermostTryCatch()) {
      auto *excStateReturn = B->getInt8(TryCatchData::State::RETURN);
      B->CreateStore(excStateReturn, tc->excFlag);
      B->CreateBr(tc->finallyBlock);
    } else {
      B->CreateBr(coro.exit);
    }
  } else {
    if (auto *tc = getInnermostTryCatch()) {
      auto *excStateReturn = B->getInt8(TryCatchData::State::RETURN);
      B->CreateStore(excStateReturn, tc->excFlag);
      if (tc->retStore) {
        seqassertn(value, "no return value storage");
        B->CreateStore(value, tc->retStore);
      }
      B->CreateBr(tc->finallyBlock);
    } else {
      if (x->getValue()) {
        B->CreateRet(value);
      } else {
        B->CreateRetVoid();
      }
    }
  }
  block = llvm::BasicBlock::Create(*context, "return.new", func);
}

void LLVMVisitor::visit(const YieldInstr *x) {
  if (x->isFinal()) {
    if (x->getValue()) {
      seqassertn(coro.promise, "no coroutine promise");
      process(x->getValue());
      B->SetInsertPoint(block);
      B->CreateStore(value, coro.promise);
    }
    B->SetInsertPoint(block);
    if (auto *tc = getInnermostTryCatch()) {
      auto *excStateReturn = B->getInt8(TryCatchData::State::RETURN);
      B->CreateStore(excStateReturn, tc->excFlag);
      B->CreateBr(tc->finallyBlock);
    } else {
      B->CreateBr(coro.exit);
    }
    block = llvm::BasicBlock::Create(*context, "yield.new", func);
  } else {
    if (x->getValue()) {
      process(x->getValue());
      makeYield(value);
    } else {
      makeYield(nullptr);
    }
  }
}

void LLVMVisitor::visit(const AwaitInstr *x) {
  seqassertn(false, "await instruction not lowered");
}

void LLVMVisitor::visit(const ThrowInstr *x) {
  if (options->noexc) {
    B->SetInsertPoint(block);
    B->CreateUnreachable();
    block = llvm::BasicBlock::Create(*context, "throw_unreachable.new", func);
    return;
  }

  // note: exception header should be set in the frontend
  auto excAllocFunc = makeExcAllocFunc();
  auto throwFunc = makeThrowFunc();
  llvm::Value *obj = nullptr;

  if (x->getValue()) {
    process(x->getValue());
    obj = value;
  } else {
    obj = catches.empty() ? llvm::ConstantPointerNull::get(B->getPtrTy())
                          : catches.back().exception;
    B->SetInsertPoint(block);
    auto *noException = llvm::BasicBlock::Create(*context, "raise.empty", func);
    auto *raiseException = llvm::BasicBlock::Create(*context, "raise.active", func);
    B->CreateCondBr(B->CreateIsNull(obj), noException, raiseException);
    block = noException;
    seqassertn(x->getFallback(), "empty raise instruction not lowered");
    process(x->getFallback());
    B->SetInsertPoint(block);
    B->CreateUnreachable();
    block = raiseException;
  }

  B->SetInsertPoint(block);
  auto *exc = B->CreateCall(excAllocFunc, {obj});
  call(throwFunc, exc);
}

void LLVMVisitor::visit(const FlowInstr *x) {
  process(x->getFlow());
  process(x->getValue());
}

void LLVMVisitor::visit(const dsl::CustomInstr *x) {
  B->SetInsertPoint(block);
  value = x->getBuilder()->buildValue(this);
}

llvm::StructType *LLVMVisitor::getRuntimeTypeInfoType() {
  auto *integer = B->getInt64Ty();
  auto *pointer = B->getPtrTy();
  auto *string = llvm::StructType::get(*context, {pointer, integer});
  return llvm::StructType::get(
      *context,
      {integer, integer, pointer,        pointer,        pointer, integer, pointer,
       integer, pointer, B->getInt8Ty(), string,         string,  string,  integer,
       pointer, integer, B->getInt8Ty(), B->getInt8Ty(), integer, integer});
}

llvm::StructType *LLVMVisitor::getOwnLayout(RefType *type) {
  auto *info = type->getRuntimeInfo();
  seqassertn(info, "missing runtime metadata for {}", type->getName());
  std::vector<llvm::Type *> fields;
  size_t index = 0;
  for (const auto &field : *type) {
    if (info->fieldOwners.at(index++) == type)
      fields.push_back(getLLVMType(field.getType()));
  }
  return llvm::StructType::get(*context, fields);
}

llvm::StructType *LLVMVisitor::getObjectLayout(RefType *type) {
  if (!type->isPolymorphic())
    return llvm::cast<llvm::StructType>(getLLVMType(type->getContents()));
  auto *info = type->getRuntimeInfo();
  seqassertn(info, "missing runtime metadata for {}", type->getName());
  // For MRO [Leaf, Left, Right, Root, object], the allocation is
  // {TypeInfo*, object-own, Root-own, Right-own, Left-own, Leaf-own}.
  // LLVM supplies padding between/within segments. Leaf-own excludes inherited
  // fields, and upcasts keep pointing at the header, not at a base segment.
  std::vector<llvm::Type *> fields{B->getPtrTy()};
  for (auto base = info->mro.rbegin(); base != info->mro.rend(); ++base)
    fields.push_back(getOwnLayout(cast<RefType>(*base)));
  return llvm::StructType::get(*context, fields);
}

uint64_t LLVMVisitor::getObjectOwnerOffset(RefType *type, RefType *owner) {
  auto *info = type->getRuntimeInfo();
  seqassertn(info, "missing runtime metadata for {}", type->getName());
  auto position = std::find(info->mro.begin(), info->mro.end(), owner);
  seqassertn(position != info->mro.end(), "field owner missing from MRO");
  return M->getDataLayout()
      .getStructLayout(getObjectLayout(type))
      ->getElementOffset(std::distance(position, info->mro.end()));
}

uint64_t LLVMVisitor::getObjectFieldOffset(RefType *type, size_t index) {
  const auto &layout = M->getDataLayout();
  if (!type->isPolymorphic())
    return layout.getStructLayout(getObjectLayout(type))->getElementOffset(index);
  auto *info = type->getRuntimeInfo();
  auto *owner = cast<RefType>(info->fieldOwners.at(index));
  // index is source-visible, including inherited fields. Convert it to an index
  // within the owner's own-field struct, then add that segment's allocation offset.
  size_t localIndex = 0;
  for (size_t previous = 0; previous < index; ++previous)
    localIndex += info->fieldOwners[previous] == owner;
  return getObjectOwnerOffset(type, owner) +
         layout.getStructLayout(getOwnLayout(owner))->getElementOffset(localIndex);
}

llvm::GlobalVariable *LLVMVisitor::getRuntimeTypeInfo(Type *type) {
  CompileProfiler::RTTIScope rttiScope;
  auto *info = type->getRuntimeInfo();
  seqassertn(info, "missing runtime metadata for {}", type->getName());
  auto name = fmt::format(".codon.typeinfo.{}", info->id);
  if (auto *existing = M->getNamedGlobal(name))
    return existing;
  CompileProfiler::get().addCounter("rtti_emitted", 1);
  // AOT descriptors are constants. A JIT descriptor keeps its symbol/address
  // and immutable layout across cells; only its dispatch fields are refreshed.
  // Existing objects must not keep a stale descriptor address.
  auto *result =
      new llvm::GlobalVariable(*M, getRuntimeTypeInfoType(), !options->jit,
                               options->jit ? llvm::GlobalValue::ExternalLinkage
                                            : llvm::GlobalValue::PrivateLinkage,
                               nullptr, name);
  bool previouslyEmitted = emittedTypeInfo.count(info->id);
  std::map<size_t, id_t> methodIds;
  for (const auto &[id, target] : info->methods)
    methodIds[id] = target->getId();
  // An unchanged old JIT descriptor needs only an external declaration here.
  // Compare CIR identities because LLVM function objects are recreated per module.
  if (options->jit && previouslyEmitted && emittedTypeMethods[info->id] == methodIds)
    return result;

  auto array = [&](llvm::Type *element, const std::vector<llvm::Constant *> &values,
                   const std::string &suffix) -> llvm::Constant * {
    if (values.empty())
      return llvm::ConstantPointerNull::get(B->getPtrTy());
    auto *arrayType = llvm::ArrayType::get(element, values.size());
    return new llvm::GlobalVariable(
        *M, arrayType, true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(arrayType, values), name + suffix);
  };
  auto string = [&](const std::string &text) {
    visit(cast<StringConst>(type->getModule()->getString(text)));
    return llvm::cast<llvm::Constant>(value);
  };
  auto *reference = cast<RefType>(type);
  auto *members = cast<MemberedType>(type);
  auto polymorphic = reference && reference->isPolymorphic();
  int64_t exceptionOffset = -1, systemExitOffset = -1;
  std::vector<llvm::Constant *> mro, offsets, sortedMro, slots, parameters;
  for (size_t index = 0; index < info->mro.size(); ++index) {
    mro.push_back(B->getInt64(info->mro[index]->getRuntimeInfo()->id));
    auto offset = polymorphic
                      ? getObjectOwnerOffset(reference, cast<RefType>(info->mro[index]))
                      : 0;
    offsets.push_back(B->getInt64(offset));
    if (info->mro[index] == info->exceptionBase)
      exceptionOffset = offset;
    if (info->mro[index] == info->systemExitBase)
      systemExitOffset = offset;
  }
  // Offsets are indexed in MRO order; ancestry membership uses a separate sorted
  // copy so binary search does not disturb field layout or super() ordering.
  sortedMro = mro;
  std::sort(sortedMro.begin(), sortedMro.end(), [](auto *first, auto *second) {
    return llvm::cast<llvm::ConstantInt>(first)->getZExtValue() <
           llvm::cast<llvm::ConstantInt>(second)->getZExtValue();
  });
  if (polymorphic) {
    // Keep the public offsets[0:n_mro] prefix in MRO order. The immutable tail
    // holds a mask followed by keyed {owner ID, offset} slots, using the same
    // bounded-probing hash as method tables. This avoids a depth-dependent scan
    // without a dense table indexed by program-global type IDs or an ABI field.
    // Offset zero is empty: every real segment follows the object header.
    size_t capacity = 1;
    while (capacity < 2 * mro.size())
      capacity *= 2;
    std::vector<llvm::Constant *> index(2 * capacity, B->getInt64(0));
    for (size_t position = 0; position < mro.size(); ++position) {
      auto id = llvm::cast<llvm::ConstantInt>(mro[position])->getZExtValue();
      auto slot = runtime::methodHash(id) & (capacity - 1);
      while (!llvm::cast<llvm::ConstantInt>(index[2 * slot + 1])->isZero())
        slot = (slot + 1) & (capacity - 1);
      index[2 * slot] = mro[position];
      index[2 * slot + 1] = offsets[position];
    }
    offsets.push_back(B->getInt64(capacity - 1));
    offsets.insert(offsets.end(), index.begin(), index.end());
  }
  auto *stringType = llvm::StructType::get(*context, {B->getPtrTy(), B->getInt64Ty()});
  auto *slotType =
      llvm::StructType::get(*context, {stringType, B->getInt64Ty(), B->getInt64Ty()});
  if (members) {
    size_t index = 0;
    for (const auto &field : *members) {
      auto *fieldInfo = field.getType()->getRuntimeInfo();
      seqassertn(fieldInfo, "missing field metadata for {}",
                 field.getType()->getName());
      auto offset =
          reference
              ? getObjectFieldOffset(reference, index)
              : M->getDataLayout()
                    .getStructLayout(llvm::cast<llvm::StructType>(getLLVMType(type)))
                    ->getElementOffset(index);
      slots.push_back(llvm::ConstantStruct::get(slotType, string(field.getName()),
                                                B->getInt64(fieldInfo->id),
                                                B->getInt64(offset)));
      ++index;
    }
  }
  if (auto *optional = cast<OptionalType>(type)) {
    auto *base = optional->getBase();
    auto *baseInfo = base->getRuntimeInfo();
    seqassertn(baseInfo, "missing optional element metadata");
    auto *representation = getLLVMType(type);
    auto offset =
        llvm::isa<llvm::StructType>(representation)
            ? M->getDataLayout()
                  .getStructLayout(llvm::cast<llvm::StructType>(representation))
                  ->getElementOffset(1)
            : 0;
    slots.push_back(llvm::ConstantStruct::get(
        slotType, string("value"), B->getInt64(baseInfo->id), B->getInt64(offset)));
  }
  for (auto *parameter : info->parameters) {
    auto *parameterInfo = parameter->getRuntimeInfo();
    seqassertn(parameterInfo, "missing generic metadata for {}", parameter->getName());
    parameters.push_back(B->getInt64(parameterInfo->id));
  }
  // Thunk IDs identify methods, not physical slots. IDs {17, 4096}, for example,
  // need four keyed slots instead of 4097 pointers. Power-of-two capacity and a
  // load factor <= 1/2 leave empty sentinels for the matching lookup below.
  // METHOD_COUNT is this capacity, not the number of live methods.
  size_t methodCount = info->methods.empty() ? 0 : 1;
  while (methodCount < 2 * info->methods.size())
    methodCount *= 2;
  auto *methodSlotType =
      llvm::StructType::get(*context, {B->getInt64Ty(), B->getPtrTy()});
  std::vector<llvm::Constant *> methods(methodCount,
                                        llvm::Constant::getNullValue(methodSlotType));
  std::vector<bool> occupied(methodCount);
  for (const auto &[id, target] : info->methods) {
    // These pointers can be called both by virtual CallInstrs and by Function
    // values (the erased Any adapters). Keep one ABI for both lookup paths.
    auto *function = getFunctionValue(target);
    seqassertn(function, "missing dispatch target {}", target->getName());
    seqassertn(id, "zero is reserved for empty method slots");
    auto position = runtime::methodHash(id) & (methodCount - 1);
    while (occupied[position])
      position = (position + 1) & (methodCount - 1);
    occupied[position] = true;
    methods[position] =
        llvm::ConstantStruct::get(methodSlotType, B->getInt64(id), function);
  }
  auto valueSize = M->getDataLayout().getTypeAllocSize(getLLVMType(type));
  bool inlineValue =
      M->getDataLayout().getPointerSize() == runtime::ANY_INLINE_BYTES &&
      valueSize <= runtime::ANY_INLINE_BYTES &&
      (cast<IntType>(type) || cast<BoolType>(type) || cast<FloatType>(type) ||
       cast<Float32Type>(type) || cast<Float16Type>(type) || cast<BFloat16Type>(type) ||
       info->baseName == ast::StdlibTypes::NoneType);
  auto *initializer = llvm::ConstantStruct::get(
      getRuntimeTypeInfoType(), {B->getInt64(info->id),
                                 B->getInt64(mro.size()),
                                 array(B->getInt64Ty(), mro, ".mro"),
                                 array(B->getInt64Ty(), offsets, ".offsets"),
                                 array(B->getInt64Ty(), sortedMro, ".sorted"),
                                 B->getInt64(slots.size()),
                                 array(slotType, slots, ".slots"),
                                 B->getInt64(methodCount),
                                 array(methodSlotType, methods, ".methods"),
                                 B->getInt8(polymorphic),
                                 string(info->rawName),
                                 string(info->niceName),
                                 string(info->baseName),
                                 B->getInt64(parameters.size()),
                                 array(B->getInt64Ty(), parameters, ".params"),
                                 B->getInt64(valueSize),
                                 B->getInt8(reference != nullptr),
                                 B->getInt8(inlineValue),
                                 B->getInt64(exceptionOffset),
                                 B->getInt64(systemExitOffset)});
  // Refresh an old descriptor in place when the cell initializes; do not define
  // a second global and strand existing objects on the old method table.
  if (options->jit && previouslyEmitted)
    typeInfoUpdates.emplace_back(result, initializer);
  else
    result->setInitializer(initializer);
  emittedTypeInfo.insert(info->id);
  emittedTypeMethods[info->id] = std::move(methodIds);
  return result;
}

llvm::GlobalVariable *LLVMVisitor::getRuntimeTypeRegistry() {
  const std::string name = ".codon.typeinfo.registry";
  if (auto *existing = M->getNamedGlobal(name))
    return existing;
  auto *type = llvm::StructType::get(*context, {B->getInt64Ty(), B->getPtrTy()});
  auto *result = new llvm::GlobalVariable(
      *M, type, false, llvm::GlobalValue::ExternalLinkage,
      emittedTypeRegistry ? nullptr : llvm::Constant::getNullValue(type), name);
  emittedTypeRegistry = true;
  return result;
}

/// Emits the body of AOT `TypeInfo._lookup(id)` and its backing `.codon.typeinfo.table`
/// constant array at the end of `LLVMVisitor::visit(const Module *)`.
///
/// Why this is deferred until after all functions and `main` have been visited:
///   1. Instead of emitting a huge `switch` with one basic block per realized type
///      (which caused O(N^2) blowups in LLVM's SimplifyCFG and BlockPlacement), AOT
///      lookup uses a 3-block bounds-checked load from a constant `[N x ptr]` global
///      array (still constant-foldable by LLVM when `id` is constant).
///   2. Waiting until the end of module lowering lets us see the exact set of types
///      whose `TypeInfo` descriptor was actually referenced (`emittedTypeInfo`),
///      rather than emitting descriptors for every realized type in the module.
///
/// Reachability closure:
///   Seeds with every type that can produce a runtime type ID (`emittedTypeInfo` from
///   `TypeInfo.cache(T)` or polymorphic allocation, `valueAccessed` from `T.__id__`,
///   types with value-adapter `methods`, exception types, and polymorphic classes),
///   then transitively includes their MRO bases, generic `parameters`, and used/field
///   types (since runtime code can look up IDs stored in `mro`, `params`, or `slots`).
void LLVMVisitor::finalizeAOTRuntimeTypeInfo(const Module *module) {
  if (!aotTypeInfoLookup)
    return;
  auto *lookupFunc = aotTypeInfoLookup;
  aotTypeInfoLookup = nullptr;

  // Compute the transitive closure of types whose TypeInfo can be queried at
  // runtime (via TypeInfo.cache(T), polymorphic allocation, T.__id__,
  // value callbacks, or traversing MRO / slots / generic params of those).
  std::vector<Type *> pending;
  for (auto iterator = module->types_begin(); iterator != module->types_end();
       ++iterator) {
    auto *type = const_cast<Type *>(*iterator);
    auto *info = type->getRuntimeInfo();
    if (!info)
      continue;
    auto *ref = cast<RefType>(type);
    if (emittedTypeInfo.count(info->id) || info->valueAccessed ||
        !info->methods.empty() || info->exceptionBase || (ref && ref->isPolymorphic())) {
      pending.push_back(type);
    }
  }

  std::unordered_set<Type *> reachable;
  while (!pending.empty()) {
    auto *type = pending.back();
    pending.pop_back();
    if (!type)
      continue;
    type = type->getActual();
    if (!reachable.insert(type).second)
      continue;
    auto *info = type->getRuntimeInfo();
    if (info) {
      for (auto *base : info->mro)
        pending.push_back(base);
      for (auto *param : info->parameters)
        pending.push_back(param);
    }
    for (auto *used : type->getUsedTypes())
      pending.push_back(used);
  }

  std::vector<llvm::Constant *> entries;
  for (auto *type : reachable) {
    auto *info = type->getRuntimeInfo();
    if (!info)
      continue;
    if (entries.size() <= static_cast<size_t>(info->id))
      entries.resize(static_cast<size_t>(info->id) + 1,
                     llvm::ConstantPointerNull::get(B->getPtrTy()));
    entries[static_cast<size_t>(info->id)] = getRuntimeTypeInfo(type);
  }

  func = lookupFunc;
  setDebugInfoForNode(nullptr);
  auto *entry = llvm::BasicBlock::Create(*context, "entry", lookupFunc);
  auto *missing = llvm::BasicBlock::Create(*context, "typeinfo.missing", lookupFunc);
  B->SetInsertPoint(entry);
  if (entries.empty()) {
    B->CreateBr(missing);
  } else {
    auto *arrayType = llvm::ArrayType::get(B->getPtrTy(), entries.size());
    auto *table = new llvm::GlobalVariable(
        *M, arrayType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantArray::get(arrayType, entries), ".codon.typeinfo.table");
    table->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);

    auto *valid = llvm::BasicBlock::Create(*context, "typeinfo.valid", lookupFunc);
    auto *found = llvm::BasicBlock::Create(*context, "typeinfo.found", lookupFunc);
    auto *idArg = lookupFunc->getArg(0);
    B->CreateCondBr(B->CreateICmpULT(idArg, B->getInt64(entries.size())), valid,
                    missing);
    B->SetInsertPoint(valid);
    auto *slot = B->CreateInBoundsGEP(arrayType, table, {B->getInt64(0), idArg});
    auto *infoPtr = B->CreateLoad(B->getPtrTy(), slot);
    B->CreateCondBr(B->CreateIsNotNull(infoPtr), found, missing);
    B->SetInsertPoint(found);
    B->CreateRet(infoPtr);
  }
  B->SetInsertPoint(missing);
  B->CreateCall(llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
  B->CreateUnreachable();
}

void LLVMVisitor::prepareRuntimeTypeInfo(Module *module) {
  // Each cell can replace the backing table. Previously compiled type-ID lookups
  // load the shared {count, table} registry rather than capturing one cell's array.
  std::vector<llvm::Constant *> entries;
  for (auto iterator = module->types_begin(); iterator != module->types_end();
       ++iterator) {
    auto *type = const_cast<Type *>(*iterator);
    auto *info = type->getRuntimeInfo();
    if (!info)
      continue;
    if (entries.size() <= info->id)
      entries.resize(info->id + 1, llvm::ConstantPointerNull::get(B->getPtrTy()));
    entries[info->id] = getRuntimeTypeInfo(type);
  }
  auto *arrayType = llvm::ArrayType::get(B->getPtrTy(), entries.size());
  auto *table = new llvm::GlobalVariable(
      *M, arrayType, true, llvm::GlobalValue::PrivateLinkage,
      llvm::ConstantArray::get(arrayType, entries), ".codon.typeinfo.table");
  auto *registry = getRuntimeTypeRegistry();
  runtimeInitializerName =
      fmt::format(".codon.typeinfo.initialize.{}", runtimeInitializerCount++);
  auto *initializer = llvm::Function::Create(
      llvm::FunctionType::get(B->getVoidTy(), false),
      llvm::GlobalValue::ExternalLinkage, runtimeInitializerName, M.get());
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(*context, "entry", initializer));
  // Layout and ancestry are fixed once a JIT type is published. Preserve their
  // original backing arrays so field accesses can safely reuse invariant loads
  // even when a later cell realizes more methods on an existing type. Dispatch
  // remains mutable and is refreshed before publishing the registry. Cell
  // initialization is serial, not a concurrent-reader publication protocol.
  for (const auto &[destination, contents] : typeInfoUpdates) {
    for (auto field : {runtime::METHOD_COUNT, runtime::METHODS})
      builder.CreateStore(
          contents->getAggregateElement(unsigned(field)),
          builder.CreateStructGEP(getRuntimeTypeInfoType(), destination, field));
  }
  builder.CreateStore(
      llvm::ConstantStruct::get(llvm::cast<llvm::StructType>(registry->getValueType()),
                                B->getInt64(entries.size()), table),
      registry);
  builder.CreateRetVoid();
  typeInfoUpdates.clear();
}

llvm::Value *LLVMVisitor::loadRuntimeField(llvm::Value *info, unsigned field) {
  auto *type = getRuntimeTypeInfoType();
  return B->CreateLoad(type->getElementType(field),
                       B->CreateStructGEP(type, info, field));
}

llvm::Value *LLVMVisitor::getFieldAddress(llvm::Value *object, RefType *type,
                                          const std::string &field,
                                          RefType *exactType) {
  auto index = type->getMemberIndex(field);
  seqassertn(index >= 0, "unknown field {} of {}", field, type->getName());
  if (!type->isPolymorphic())
    return B->CreateStructGEP(getObjectLayout(type), object, index);
  auto *metadata = type->getRuntimeInfo();
  auto *owner = cast<RefType>(metadata->fieldOwners.at(index));
  size_t localIndex = 0;
  for (int previous = 0; previous < index; ++previous)
    localIndex += metadata->fieldOwners[previous] == owner;
  auto localOffset = M->getDataLayout()
                         .getStructLayout(getOwnLayout(owner))
                         ->getElementOffset(localIndex);
  if (exactType) {
    auto offset = getObjectOwnerOffset(exactType, owner);
    return B->CreateGEP(B->getInt8Ty(), object, B->getInt64(offset + localOffset));
  }
  // Address = canonical object + owner's segment offset + field's local offset.
  // Base-first segments preserve offsets through single inheritance. Multiple
  // inheritance can insert other segments before the owner, so AOT still checks
  // all known subtypes and JIT retains the open-world lookup.
  if (!options->jit) {
    auto key = std::make_pair(metadata->id, owner->getRuntimeInfo()->id);
    auto cached = fieldOffsetResolvers.find(key);
    if (cached == fieldOffsetResolvers.end()) {
      std::vector<std::pair<int64_t, uint64_t>> offsets;
      for (auto iterator = type->getModule()->types_begin();
           iterator != type->getModule()->types_end(); ++iterator) {
        auto *candidate = cast<RefType>(*iterator);
        auto *info = candidate ? candidate->getRuntimeInfo() : nullptr;
        if (!info || !candidate->isPolymorphic() ||
            std::find(info->mro.begin(), info->mro.end(), type) == info->mro.end())
          continue;
        auto offset = getObjectOwnerOffset(candidate, owner);
        offsets.emplace_back(info->id, offset);
      }
      FieldOffsetResolver resolver{false, 0, nullptr};
      if (!offsets.empty()) {
        resolver.offset = offsets.front().second;
        resolver.constant =
            std::all_of(offsets.begin(), offsets.end(), [&](const auto &entry) {
              return entry.second == resolver.offset;
            });
        if (!resolver.constant) {
          // E.g. BaseID -> 8, DerivedID -> 24. One pure resolver serves every field
          // of this owner, allowing LLVM to common/hoist the offset computation
          // instead of expanding an MRO search for each individual load and store.
          resolver.function = llvm::Function::Create(
              llvm::FunctionType::get(B->getInt64Ty(), {B->getInt64Ty()}, false),
              llvm::GlobalValue::PrivateLinkage,
              fmt::format(".codon.field.offset.{}.{}", key.first, key.second), M.get());
          resolver.function->setMemoryEffects(llvm::MemoryEffects::none());
          resolver.function->addFnAttr(llvm::Attribute::NoUnwind);
          llvm::IRBuilder<> builder(
              llvm::BasicBlock::Create(*context, "entry", resolver.function));
          auto *missing =
              llvm::BasicBlock::Create(*context, "missing", resolver.function);
          auto *selection = builder.CreateSwitch(resolver.function->getArg(0), missing);
          std::map<uint64_t, llvm::BasicBlock *> destinations;
          for (auto [id, offset] : offsets) {
            auto &destination = destinations[offset];
            if (!destination) {
              destination =
                  llvm::BasicBlock::Create(*context, "found", resolver.function);
              builder.SetInsertPoint(destination);
              builder.CreateRet(builder.getInt64(offset));
            }
            selection->addCase(builder.getInt64(id), destination);
          }
          builder.SetInsertPoint(missing);
          builder.CreateCall(
              llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
          builder.CreateUnreachable();
        }
      }
      cached = fieldOffsetResolvers.emplace(key, resolver).first;
    }
    const auto &resolver = cached->second;
    if (resolver.constant)
      return B->CreateGEP(B->getInt8Ty(), object,
                          B->getInt64(resolver.offset + localOffset));
    if (resolver.function) {
      // Payload stores cannot change the initialized header or the AOT type ID.
      // Mark only these loads invariant, not payload loads or JIT method-table
      // fields, which may be republished by later cells.
      auto *header = B->CreateLoad(B->getPtrTy(), object);
      header->setMetadata(llvm::LLVMContext::MD_invariant_load,
                          llvm::MDNode::get(*context, {}));
      auto *id = llvm::cast<llvm::LoadInst>(loadRuntimeField(header, runtime::TYPE_ID));
      id->setMetadata(llvm::LLVMContext::MD_invariant_load,
                      llvm::MDNode::get(*context, {}));
      auto *offset = B->CreateCall(resolver.function, {id});
      return B->CreateGEP(B->getInt8Ty(), object,
                          B->CreateAdd(offset, B->getInt64(localOffset)));
    }
  }
  // Keep the open-world lookup in one non-inlined resolver, rather than adding
  // a probe loop to the caller for every field load/store. Its only reads are
  // from immutable layout arrays; the method table is deliberately not involved.
  auto *resolver = M->getFunction(".codon.field.offset.dynamic");
  if (!resolver) {
    resolver = llvm::Function::Create(
        llvm::FunctionType::get(
            B->getInt64Ty(), {B->getInt64Ty(), B->getPtrTy(), B->getInt64Ty()}, false),
        llvm::GlobalValue::PrivateLinkage, ".codon.field.offset.dynamic", M.get());
    // Every caller passes private constant globals emitted by getRuntimeTypeInfo,
    // never payload storage or mutable descriptor fields. Reads of this immutable
    // memory have no observable memory effects, so identical calls remain commonable
    // across payload stores. This contract would not hold for arbitrary arrays.
    resolver->setMemoryEffects(llvm::MemoryEffects::none());
    resolver->addFnAttr(llvm::Attribute::NoInline);
    resolver->addFnAttr(llvm::Attribute::NoUnwind);
    resolver->addFnAttr(llvm::Attribute::WillReturn);
    resolver->addParamAttr(1, llvm::Attribute::NoCapture);
    auto *entry = llvm::BasicBlock::Create(*context, "entry", resolver);
    auto *loop = llvm::BasicBlock::Create(*context, "field.probe", resolver);
    auto *check = llvm::BasicBlock::Create(*context, "field.check", resolver);
    auto *next = llvm::BasicBlock::Create(*context, "field.next", resolver);
    auto *found = llvm::BasicBlock::Create(*context, "field.found", resolver);
    auto *missing = llvm::BasicBlock::Create(*context, "field.missing", resolver);
    llvm::IRBuilder<> builder(entry);
    auto *maskAddress = builder.CreateGEP(builder.getInt64Ty(), resolver->getArg(1),
                                          resolver->getArg(0));
    auto *mask = builder.CreateLoad(builder.getInt64Ty(), maskAddress);
    auto *slots =
        builder.CreateGEP(builder.getInt64Ty(), maskAddress, builder.getInt64(1));
    auto *mixed = builder.CreateMul(resolver->getArg(2),
                                    builder.getInt64(runtime::METHOD_HASH_MULTIPLIER));
    auto *hashed =
        builder.CreateXor(mixed, builder.CreateLShr(mixed, runtime::METHOD_HASH_SHIFT));
    auto *start = builder.CreateAnd(hashed, mask);
    builder.CreateBr(loop);
    builder.SetInsertPoint(loop);
    auto *position = builder.CreatePHI(builder.getInt64Ty(), 2);
    position->addIncoming(start, entry);
    auto *slot = builder.CreateGEP(builder.getInt64Ty(), slots,
                                   builder.CreateMul(position, builder.getInt64(2)));
    auto *offset = builder.CreateLoad(
        builder.getInt64Ty(),
        builder.CreateGEP(builder.getInt64Ty(), slot, builder.getInt64(1)));
    builder.CreateCondBr(builder.CreateICmpEQ(offset, builder.getInt64(0)), missing,
                         check);
    builder.SetInsertPoint(check);
    auto *id = builder.CreateLoad(builder.getInt64Ty(), slot);
    builder.CreateCondBr(builder.CreateICmpEQ(id, resolver->getArg(2)), found, next);
    builder.SetInsertPoint(next);
    auto *nextPosition =
        builder.CreateAnd(builder.CreateAdd(position, builder.getInt64(1)), mask);
    position->addIncoming(nextPosition, next);
    builder.CreateCondBr(builder.CreateICmpEQ(nextPosition, start), missing, loop);
    builder.SetInsertPoint(missing);
    builder.CreateCall(llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
    builder.CreateUnreachable();
    builder.SetInsertPoint(found);
    for (auto *field : {mask, id, offset})
      field->setMetadata(llvm::LLVMContext::MD_invariant_load,
                         llvm::MDNode::get(*context, {}));
    builder.CreateRet(offset);
  }

  // An old Base-typed helper may receive a future subclass with a different
  // segment offset. Resolve using that object's immutable layout, never the
  // set of types known when the helper was compiled. Payload and method-table
  // loads are not invariant: user code and later cells can still change them.
  auto *info = B->CreateLoad(B->getPtrTy(), object);
  info->setMetadata(llvm::LLVMContext::MD_invariant_load,
                    llvm::MDNode::get(*context, {}));
  auto *count = loadRuntimeField(info, runtime::MRO_COUNT);
  auto *offsets = loadRuntimeField(info, runtime::MRO_OFFSETS);
  for (auto *field : {count, offsets})
    llvm::cast<llvm::LoadInst>(field)->setMetadata(llvm::LLVMContext::MD_invariant_load,
                                                   llvm::MDNode::get(*context, {}));
  auto *offset = B->CreateCall(
      resolver, {count, offsets, B->getInt64(owner->getRuntimeInfo()->id)});
  return B->CreateGEP(B->getInt8Ty(), object,
                      B->CreateAdd(offset, B->getInt64(localOffset)));
}

llvm::Constant *LLVMVisitor::codegenTypeQuery(const InternalFunc *function) {
  seqassertn(function->hasValidIntrinsicSignature(), "invalid type query signature");
  auto *type = function->getIntrinsicType();
  switch (function->getIntrinsic()) {
  case InternalFunc::Intrinsic::SIZEOF:
    return B->getInt64(M->getDataLayout().getTypeAllocSize(getLLVMType(type)));
  case InternalFunc::Intrinsic::IS_ATOMIC:
    return B->getInt8(type->isAtomic() ? 1 : 0);
  case InternalFunc::Intrinsic::IS_CONTENT_ATOMIC:
    return B->getInt8(type->isContentAtomic() ? 1 : 0);
  default:
    seqassertn(false, "intrinsic is not a type query");
    return nullptr;
  }
}

llvm::Value *LLVMVisitor::codegenIntrinsic(const InternalFunc *function,
                                           const std::vector<llvm::Value *> &args) {
  using Intrinsic = InternalFunc::Intrinsic;
  switch (function->getIntrinsic()) {
  case Intrinsic::SIZEOF:
  case Intrinsic::IS_ATOMIC:
  case Intrinsic::IS_CONTENT_ATOMIC:
    return codegenTypeQuery(function);
  case Intrinsic::RECORD_NEW: {
    auto *type = cast<RecordType>(function->getIntrinsicType());
    seqassertn(type && args.size() == std::distance(type->begin(), type->end()),
               "invalid record constructor");
    llvm::Value *result = llvm::UndefValue::get(getLLVMType(type));
    for (size_t index = 0; index < args.size(); ++index)
      result = B->CreateInsertValue(result, args[index], index);
    return result;
  }
  case Intrinsic::REPRESENTATION_CAST:
    if (args.size() != 1 ||
        args.front()->getType() != getLLVMType(function->getIntrinsicType()))
      compilationError("invalid representation-preserving cast");
    return args.front();
  case Intrinsic::GENERATOR_PROMISE: {
    auto *type = cast<GeneratorType>(function->getIntrinsicType());
    seqassertn(type && args.size() == 1, "invalid generator promise access");
    auto *baseType = getLLVMType(type->getBase());
    if (baseType->isVoidTy())
      return llvm::ConstantPointerNull::get(B->getPtrTy());
    auto promise =
        llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::coro_promise);
    auto *alignment =
        B->getInt32(M->getDataLayout().getPrefTypeAlign(baseType).value());
    return B->CreateCall(promise, {args[0], alignment, B->getFalse()});
  }
  case Intrinsic::ALLOCATION_SIZE: {
    auto *type = cast<RefType>(function->getIntrinsicType());
    seqassertn(type, "allocation size requires a reference type");
    return B->getInt64(M->getDataLayout().getTypeAllocSize(getObjectLayout(type)));
  }
  case Intrinsic::ALLOCATE: {
    auto *type = cast<RefType>(function->getIntrinsicType());
    seqassertn(type, "reference allocation requires a reference type");
    auto size = M->getDataLayout().getTypeAllocSize(getObjectLayout(type));
    auto *object = B->CreateCall(makeAllocFunc(type->isContentAtomic()),
                                 B->getInt64(std::max<uint64_t>(1, size)));
    if (type->isPolymorphic())
      B->CreateStore(getRuntimeTypeInfo(type), object);
    return object;
  }
  case Intrinsic::TYPEINFO:
    return getRuntimeTypeInfo(function->getIntrinsicType());
  case Intrinsic::TYPEINFO_LOOKUP: {
    if (options->jit) {
      // Reload the registry so code from an earlier cell can resolve newly added
      // IDs. A captured pointer to that cell's original table would miss them.
      auto *registry = getRuntimeTypeRegistry();
      auto *type = llvm::cast<llvm::StructType>(registry->getValueType());
      auto *count =
          B->CreateLoad(B->getInt64Ty(), B->CreateStructGEP(type, registry, 0));
      auto *valid = llvm::BasicBlock::Create(*context, "typeinfo.valid", func);
      auto *found = llvm::BasicBlock::Create(*context, "typeinfo.found", func);
      auto *missing = llvm::BasicBlock::Create(*context, "typeinfo.missing", func);
      B->CreateCondBr(B->CreateICmpULT(args.at(0), count), valid, missing);
      B->SetInsertPoint(valid);
      auto *table = B->CreateLoad(B->getPtrTy(), B->CreateStructGEP(type, registry, 1));
      auto *info =
          B->CreateLoad(B->getPtrTy(), B->CreateGEP(B->getPtrTy(), table, args.at(0)));
      B->CreateCondBr(B->CreateIsNotNull(info), found, missing);
      B->SetInsertPoint(missing);
      B->CreateCall(llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
      B->CreateUnreachable();
      B->SetInsertPoint(found);
      block = found;
      return info;
    }
    // AOT lookup body is emitted in finalizeAOTRuntimeTypeInfo() using a
    // constant pointer table once all reachable TypeInfo descriptors are known.
    seqassertn(false, "AOT TYPEINFO_LOOKUP should be deferred to finalizeAOTRuntimeTypeInfo");
    return nullptr;
  }
  case Intrinsic::VIRTUAL_LOOKUP:
  case Intrinsic::TYPEINFO_METHOD_LOOKUP: {
    // Probe the keyed table emitted by getRuntimeTypeInfo(), using the same hash
    // and wraparound rule. Semantic thunk IDs stay stable even when a JIT update
    // changes capacity and moves entries to different physical slots.
    auto *info = function->getIntrinsic() == Intrinsic::VIRTUAL_LOOKUP
                     ? B->CreateLoad(B->getPtrTy(), args.at(0))
                     : args.at(0);
    auto *count = loadRuntimeField(info, runtime::METHOD_COUNT);
    auto *valid = llvm::BasicBlock::Create(*context, "method.valid", func);
    auto *probe = llvm::BasicBlock::Create(*context, "method.probe", func);
    auto *next = llvm::BasicBlock::Create(*context, "method.next", func);
    auto *missing = llvm::BasicBlock::Create(*context, "method.missing", func);
    auto *found = llvm::BasicBlock::Create(*context, "method.found", func);
    auto *done = llvm::BasicBlock::Create(*context, "method.done", func);
    B->CreateCondBr(B->CreateICmpNE(count, B->getInt64(0)), valid, missing);
    B->SetInsertPoint(valid);
    auto *methods = loadRuntimeField(info, runtime::METHODS);
    auto *mask = B->CreateSub(count, B->getInt64(1));
    auto *mixed =
        B->CreateMul(args.at(1), B->getInt64(runtime::METHOD_HASH_MULTIPLIER));
    auto *hash = B->CreateXor(mixed, B->CreateLShr(mixed, runtime::METHOD_HASH_SHIFT));
    auto *start = B->CreateAnd(hash, mask);
    auto *slotType = llvm::StructType::get(*context, {B->getInt64Ty(), B->getPtrTy()});
    B->CreateBr(probe);
    B->SetInsertPoint(probe);
    auto *position = B->CreatePHI(B->getInt64Ty(), 2);
    position->addIncoming(start, valid);
    auto *slot = B->CreateGEP(slotType, methods, position);
    auto *id = B->CreateLoad(B->getInt64Ty(), B->CreateStructGEP(slotType, slot, 0));
    B->CreateCondBr(B->CreateICmpEQ(id, args.at(1)), found, next);
    B->SetInsertPoint(next);
    auto *following = B->CreateAnd(B->CreateAdd(position, B->getInt64(1)), mask);
    position->addIncoming(following, next);
    // ID zero ends an unsuccessful search. The full-cycle check additionally
    // bounds probing if no empty slot is encountered; a null matched target traps.
    B->CreateCondBr(B->CreateAnd(B->CreateICmpNE(id, B->getInt64(0)),
                                 B->CreateICmpNE(following, start)),
                    probe, missing);
    B->SetInsertPoint(found);
    auto *target = B->CreateLoad(B->getPtrTy(), B->CreateStructGEP(slotType, slot, 1));
    B->CreateCondBr(B->CreateIsNotNull(target), done, missing);
    B->SetInsertPoint(missing);
    B->CreateCall(llvm::Intrinsic::getDeclaration(M.get(), llvm::Intrinsic::trap));
    B->CreateUnreachable();
    B->SetInsertPoint(done);
    block = done;
    return target;
  }
  default:
    return nullptr;
  }
}

} // namespace ir
} // namespace codon

// Copyright (C) 2022-2026 Exaloop Inc. <https://exaloop.io>

#include "compile_profile.h"

#include <algorithm>
#include <fstream>
#include <iostream>

#include "codon/cir/llvm/llvm.h"

namespace codon {

CompileProfiler &CompileProfiler::get() {
  static CompileProfiler instance;
  return instance;
}

void CompileProfiler::start(const std::string &outputPath, const std::string &inputFile,
                            const std::string &modeName, const std::string &logFlags) {
  std::lock_guard<std::mutex> lock(mu);
  outPath = outputPath;
  input = inputFile;
  mode = modeName;
  logs = logFlags;
  stages.clear();
  counters.clear();
  tcStack.clear();
  tcFuncs.clear();
  tcTypes.clear();
  cirPasses.clear();
  translateFuncs.clear();
  irToLLVMFuncs.clear();
  llvmOptPasses.clear();
  llvmOptFuncs.clear();
  llvmCodeGenFuncs.clear();
  llvmCodeGenPassesReport.clear();
  curDIMs = 0.0;
  curDICalls = 0;
  curDINodes = 0;
  curRTTIMs = 0.0;
  curRTTICalls = 0;
  isEnabled = !outputPath.empty();
  totalStart = Clock::now();
}

void CompileProfiler::addStageMs(const std::string &stage, double ms) {
  if (!isEnabled)
    return;
  std::lock_guard<std::mutex> lock(mu);
  stages[stage] += ms;
}

void CompileProfiler::setStageMs(const std::string &stage, double ms) {
  if (!isEnabled)
    return;
  std::lock_guard<std::mutex> lock(mu);
  stages[stage] = ms;
}

void CompileProfiler::setCounter(const std::string &key, uint64_t val) {
  if (!isEnabled)
    return;
  std::lock_guard<std::mutex> lock(mu);
  counters[key] = val;
}

void CompileProfiler::addCounter(const std::string &key, uint64_t delta) {
  if (!isEnabled)
    return;
  std::lock_guard<std::mutex> lock(mu);
  counters[key] += delta;
}

void CompileProfiler::pushTCFrame() {
  if (!isEnabled)
    return;
  tcStack.push_back({Clock::now(), 0.0});
}

void CompileProfiler::popTCFunc(const std::string &name, const std::string &tmpl,
                                bool succeeded) {
  if (!isEnabled || tcStack.empty())
    return;
  auto end = Clock::now();
  auto frame = tcStack.back();
  tcStack.pop_back();
  double inc = std::chrono::duration<double, std::milli>(end - frame.start).count();
  double self = std::max(0.0, inc - frame.childMs);
  if (!tcStack.empty())
    tcStack.back().childMs += inc;

  auto &entry = tcFuncs[name];
  if (entry.name.empty()) {
    entry.name = name;
    entry.tmpl = tmpl;
  }
  entry.calls += 1;
  entry.succeeded = entry.succeeded || succeeded;
  entry.inclusiveMs += inc;
  entry.selfMs += self;
  counters["tc_func_realize_calls"] += 1;
}

void CompileProfiler::popTCType(const std::string &name, const std::string &tmpl) {
  if (!isEnabled || tcStack.empty())
    return;
  auto end = Clock::now();
  auto frame = tcStack.back();
  tcStack.pop_back();
  double inc = std::chrono::duration<double, std::milli>(end - frame.start).count();
  double self = std::max(0.0, inc - frame.childMs);
  if (!tcStack.empty())
    tcStack.back().childMs += inc;

  auto &entry = tcTypes[name];
  if (entry.name.empty()) {
    entry.name = name;
    entry.tmpl = tmpl;
  }
  entry.calls += 1;
  entry.succeeded = true;
  entry.inclusiveMs += inc;
  entry.selfMs += self;
  counters["tc_type_realize_calls"] += 1;
}

void CompileProfiler::recordCIRPass(const std::string &name, const std::string &kind,
                                    double ms) {
  if (!isEnabled)
    return;
  std::lock_guard<std::mutex> lock(mu);
  auto key = kind + ":" + name;
  auto &entry = cirPasses[key];
  if (entry.name.empty()) {
    entry.name = name;
    entry.kind = kind;
  }
  entry.runs += 1;
  entry.ms += ms;
}

void CompileProfiler::recordTranslateFunc(const std::string &name,
                                          const std::string &tmpl, double ms) {
  if (!isEnabled)
    return;
  translateFuncs.push_back({name, tmpl, ms});
}

void CompileProfiler::recordDICall(double ms) {
  if (!isEnabled)
    return;
  curDIMs += ms;
  curDICalls += 1;
}

void CompileProfiler::recordDINodeCreated(const char *kind) {
  if (!isEnabled)
    return;
  curDINodes += 1;
  if (kind)
    counters[std::string("di_node_") + kind] += 1;
}

void CompileProfiler::recordRTTICall(double ms) {
  if (!isEnabled)
    return;
  curRTTIMs += ms;
  curRTTICalls += 1;
}

CompileProfiler::IRToLLVMFuncSnapshot CompileProfiler::snapshotIRToLLVM() const {
  return {curDIMs, curDICalls, curDINodes, curRTTIMs, curRTTICalls};
}

void CompileProfiler::recordIRToLLVMFunc(const IRToLLVMFuncEntry &entry) {
  if (!isEnabled)
    return;
  irToLLVMFuncs.push_back(entry);
}

void CompileProfiler::recordLLVMOptPass(const std::string &name, double ms,
                                        double selfMs) {
  if (!isEnabled)
    return;
  auto &entry = llvmOptPasses[name];
  if (entry.name.empty()) {
    entry.name = name;
    entry.kind = "llvm_opt";
  }
  entry.runs += 1;
  entry.ms += ms;
  entry.selfMs += selfMs;
}

void CompileProfiler::recordLLVMOptFunc(const std::string &llvmName, double ms,
                                        double selfMs) {
  if (!isEnabled)
    return;
  auto &entry = llvmOptFuncs[llvmName];
  if (entry.llvmName.empty())
    entry.llvmName = llvmName;
  entry.runs += 1;
  entry.ms += ms;
  entry.selfMs += selfMs;
}

void CompileProfiler::recordLLVMCodeGenFunc(const std::string &llvmName, double ms,
                                            uint64_t bbs, uint64_t insts) {
  if (!isEnabled)
    return;
  auto &entry = llvmCodeGenFuncs[llvmName];
  if (entry.llvmName.empty())
    entry.llvmName = llvmName;
  entry.ms += ms;
  if (bbs > entry.bbs)
    entry.bbs = bbs;
  if (insts > entry.insts)
    entry.insts = insts;
}

void CompileProfiler::setLLVMCodeGenPassesReport(std::string report) {
  if (!isEnabled)
    return;
  llvmCodeGenPassesReport = std::move(report);
}

void CompileProfiler::finishAndWrite() {
  if (!isEnabled)
    return;
  isEnabled = false;

  auto totalEnd = Clock::now();
  stages["total"] =
      std::chrono::duration<double, std::milli>(totalEnd - totalStart).count();
  stages["llvisitor_getDIType"] = curDIMs;
  stages["llvisitor_rtti"] = curRTTIMs;
  counters["di_calls"] = curDICalls;
  counters["di_nodes_created"] = curDINodes;
  counters["rtti_calls"] = curRTTICalls;
  counters["tc_func_realizations_unique"] = tcFuncs.size();
  counters["tc_type_realizations_unique"] = tcTypes.size();

  double cgFuncSum = 0.0;
  for (const auto &[_, e] : llvmCodeGenFuncs)
    cgFuncSum += e.ms;
  stages["llvm_codegen_funcs_sum"] = cgFuncSum;
  if (stages.count("llvm_codegen_emit"))
    stages["llvm_codegen_finalize"] =
        std::max(0.0, stages["llvm_codegen_emit"] - cgFuncSum);

  llvm::json::Object root;
  llvm::json::Object metaObj;
  metaObj["input"] = input;
  metaObj["mode"] = mode;
  metaObj["logs"] = logs;
  root["meta"] = std::move(metaObj);

  llvm::json::Object stagesObj;
  for (const auto &[k, v] : stages)
    stagesObj[k] = v;
  root["stages"] = std::move(stagesObj);

  llvm::json::Object countersObj;
  for (const auto &[k, v] : counters)
    countersObj[k] = static_cast<int64_t>(v);
  root["counters"] = std::move(countersObj);

  llvm::json::Array cirArr;
  for (const auto &[_, e] : cirPasses) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["kind"] = e.kind;
    o["runs"] = static_cast<int64_t>(e.runs);
    o["ms"] = e.ms;
    cirArr.push_back(std::move(o));
  }
  root["cir_passes"] = std::move(cirArr);

  llvm::json::Array tcFuncArr;
  for (const auto &[_, e] : tcFuncs) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["tmpl"] = e.tmpl;
    o["calls"] = static_cast<int64_t>(e.calls);
    o["succeeded"] = e.succeeded;
    o["inclusive_ms"] = e.inclusiveMs;
    o["self_ms"] = e.selfMs;
    tcFuncArr.push_back(std::move(o));
  }
  root["tc_functions"] = std::move(tcFuncArr);

  llvm::json::Array tcTypeArr;
  for (const auto &[_, e] : tcTypes) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["tmpl"] = e.tmpl;
    o["calls"] = static_cast<int64_t>(e.calls);
    o["inclusive_ms"] = e.inclusiveMs;
    o["self_ms"] = e.selfMs;
    tcTypeArr.push_back(std::move(o));
  }
  root["tc_types"] = std::move(tcTypeArr);

  llvm::json::Array trArr;
  for (const auto &e : translateFuncs) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["tmpl"] = e.tmpl;
    o["ms"] = e.ms;
    trArr.push_back(std::move(o));
  }
  root["translate_functions"] = std::move(trArr);

  llvm::json::Array irArr;
  for (const auto &e : irToLLVMFuncs) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["llvm_name"] = e.llvmName;
    o["tmpl"] = e.tmpl;
    o["ms"] = e.ms;
    o["di_ms"] = e.diMs;
    o["di_calls"] = static_cast<int64_t>(e.diCalls);
    o["di_nodes"] = static_cast<int64_t>(e.diNodes);
    o["rtti_ms"] = e.rttiMs;
    o["rtti_calls"] = static_cast<int64_t>(e.rttiCalls);
    o["args"] = static_cast<int64_t>(e.args);
    o["locals"] = static_cast<int64_t>(e.locals);
    o["bbs"] = static_cast<int64_t>(e.bbs);
    o["insts"] = static_cast<int64_t>(e.insts);
    o["allocas"] = static_cast<int64_t>(e.allocas);
    o["dbg_insts"] = static_cast<int64_t>(e.dbgInsts);
    o["is_generator"] = e.isGenerator;
    irArr.push_back(std::move(o));
  }
  root["ir_to_llvm_functions"] = std::move(irArr);

  llvm::json::Array optPassArr;
  for (const auto &[_, e] : llvmOptPasses) {
    llvm::json::Object o;
    o["name"] = e.name;
    o["runs"] = static_cast<int64_t>(e.runs);
    o["ms"] = e.ms;
    o["self_ms"] = e.selfMs;
    optPassArr.push_back(std::move(o));
  }
  root["llvm_opt_passes"] = std::move(optPassArr);

  llvm::json::Array optFuncArr;
  for (const auto &[_, e] : llvmOptFuncs) {
    llvm::json::Object o;
    o["llvm_name"] = e.llvmName;
    o["runs"] = static_cast<int64_t>(e.runs);
    o["ms"] = e.ms;
    o["self_ms"] = e.selfMs;
    optFuncArr.push_back(std::move(o));
  }
  root["llvm_opt_functions"] = std::move(optFuncArr);

  llvm::json::Array cgFuncArr;
  for (const auto &[_, e] : llvmCodeGenFuncs) {
    llvm::json::Object o;
    o["llvm_name"] = e.llvmName;
    o["ms"] = e.ms;
    o["bbs"] = static_cast<int64_t>(e.bbs);
    o["insts"] = static_cast<int64_t>(e.insts);
    cgFuncArr.push_back(std::move(o));
  }
  root["llvm_codegen_functions"] = std::move(cgFuncArr);

  root["llvm_codegen_passes_text"] = llvmCodeGenPassesReport;

  std::error_code ec;
  llvm::raw_fd_ostream out(outPath, ec, llvm::sys::fs::OF_Text);
  if (ec) {
    std::cerr << "error: could not write compile profile '" << outPath
              << "': " << ec.message() << "\n";
    return;
  }
  out << llvm::json::Value(std::move(root)) << "\n";
  out.close();
  std::cerr << "[compile-profile] wrote " << outPath << "\n";
}

} // namespace codon
